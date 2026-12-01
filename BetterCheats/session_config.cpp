#include "session_config.h"
#include "plugin_helpers.h"
#include "aob_patterns.h"
#include "session_store.h"

#include "Chimera_classes.hpp"
#include "Engine_classes.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include "plugin_map.h"
#include "map_fields.h"

namespace BetterCheats::SessionConfig
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		// Coalesces a burst of Set() calls (a dragged slider firing every
		// render frame, or every stackable item re-composing the same tick)
		// into one disk write per window instead of one per call -- see the
		// per-tick file I/O this replaced, audited in player_weapons.cpp/
		// player_inventory.cpp. Long enough to matter, short enough that a
		// crash right after an edit loses at most this much.
		constexpr std::chrono::milliseconds kCommitDebounce{ 1000 };

		// One JSON document and whether it holds edits not yet on disk. Set() only
		// ever marks `dirty`; Commit() is the only thing that clears it, and the
		// only thing that touches disk. Guarded by g_mutex -- the UI/render thread
		// stages edits, the game-thread tick (and Shutdown/Reload, whichever
		// thread they land on) flush them, and both sides must see one
		// consistent view.
		struct Store
		{
			nlohmann::json    data = nlohmann::json::object();
			bool              dirty = false;
			Clock::time_point lastCommit{};
		};

		std::mutex     g_mutex;
		std::string    g_configDir;
		std::string    g_sessionName;
		// The save's own file: world state always, and the choices too in Per save.
		Store          g_save;
		// Every game: the one set of choices shared by every world.
		Store          g_shared;
		bool           g_sharedLoaded = false;
		bool           g_everyGame = true;
		// -1 none, else the mode asked for; set off the game thread, taken on the tick.
		std::atomic<int> g_everyGameRequest{ -1 };
		// A world ended and the next has not loaded: every key reads as its default.
		bool           g_betweenWorlds = false;
		bool           g_loaded = false;
		uint32_t       g_generation = 0;

		// The plugin DLL's own directory — used as the base for the per-plugin
		// config folder. Resolved via the address of this function rather than
		// a stored DllMain HMODULE.
		std::string GetModuleDirectory()
		{
			HMODULE module = nullptr;
			GetModuleHandleExA(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCSTR>(&GetModuleDirectory), &module);

			char path[MAX_PATH] = {};
			GetModuleFileNameA(module, path, MAX_PATH);

			return std::filesystem::path(path).parent_path().string();
		}

		// Replaces filesystem-unsafe characters so a session name can be used
		// directly as a file name.
		std::string SanitizeFileName(const std::string& name)
		{
			std::string result = name;
			for (char& c : result)
			{
				switch (c)
				{
					case '<': case '>': case ':': case '"':
					case '/': case '\\': case '|': case '?': case '*':
						c = '_';
						break;
					default:
						break;
				}
			}
			return result.empty() ? "Default" : result;
		}

		std::string GetConfigPath()
		{
			return g_configDir + "\\" + SanitizeFileName(g_sessionName) + ".json";
		}

		std::string GetSharedPath()
		{
			return g_configDir + "\\" + SessionStore::kSharedFileName;
		}

		enum class ReadResult { Missing, Parsed, Unreadable };

		ReadResult ReadJsonFile(const std::string& path, nlohmann::json& out)
		{
			std::ifstream file(path);
			if (!file.is_open())
				return ReadResult::Missing;
			try
			{
				file >> out;
				return ReadResult::Parsed;
			}
			catch (...)
			{
				return ReadResult::Unreadable;
			}
		}

		// Temp file, then a replace that is atomic on the same volume (tempPath
		// and path share a directory), so a crash never leaves neither file.
		bool WriteJsonFile(const std::string& path, const nlohmann::json& data)
		{
			const std::string tempPath = path + ".tmp";

			std::ofstream file(tempPath, std::ios::trunc);
			if (!file.is_open())
			{
				LOG_WARN("SessionConfig: Commit — failed to open temp file '%s'.", tempPath.c_str());
				return false;
			}

			file << data.dump(2);
			file.close();
			if (file.fail())
			{
				LOG_WARN("SessionConfig: Commit — failed writing temp file '%s'.", tempPath.c_str());
				return false;
			}

			std::error_code ec;
			std::filesystem::rename(tempPath, path, ec);
			if (ec)
			{
				LOG_WARN("SessionConfig: Commit — replacing '%s' failed: %s", path.c_str(), ec.message().c_str());
				return false;
			}
			return true;
		}

		// Writes the store if it has staged edits; a failed write leaves it
		// dirty so the next call tries again.
		void CommitStore(Store& store, const std::string& path, bool force)
		{
			if (!store.dirty)
				return;

			if (!force)
			{
				const Clock::time_point now = Clock::now();
				if (store.lastCommit != Clock::time_point{} && now - store.lastCommit < kCommitDebounce)
					return;   // still dirty -- the next tick (or a forced flush) will catch it
			}

			if (!WriteJsonFile(path, store.data))
				return;

			store.dirty      = false;
			store.lastCommit = Clock::now();
			LOG_DEBUG("SessionConfig: committed '%s'.", path.c_str());
		}

		// Where a choice lives: the shared store while Every game is on and it is
		// loaded, otherwise the save's own.
		Store& ChoiceStore()
		{
			return (g_everyGame && g_sharedLoaded) ? g_shared : g_save;
		}

		// Must run on the game thread — touches UWorld/UObject state.
		std::string ResolveSessionName()
		{
			try
			{
				LOG_DEBUG("Attempting to resolve current session name");

				SDK::UWorld* world = PluginSdkRuntime::GetWorld();
				if (!world)
				{
					LOG_DEBUG("SessionConfig: ResolveSessionName - no world loaded.");
					return "";
				}

				SDK::UCrGameInstance* gameInstance = reinterpret_cast<SDK::UCrGameInstance*>(SDK::UGameplayStatics::GetGameInstance(world));
				if (!gameInstance)
				{
					LOG_DEBUG("SessionConfig: ResolveSessionName - no game instance.");
					return "";
				}

				// UCrGameInstance::ServerSessionName — not present in the generated SDK
				// (folded into the trailing padding bytes), but populated on load even
				// for single-player sessions. Read through its map field.
				const SDK::FString* serverSessionName = BetterCheats::Fields::CrGameInstance_ServerSessionName.In(gameInstance);
				if (!serverSessionName)
					return "";

				std::string sessionName = serverSessionName->ToString();
				LOG_DEBUG("SessionConfig: ResolveSessionName resolved '%s'.", sessionName.c_str());
				return sessionName;
			}
			catch (const std::exception& e)
			{
				LOG_WARN("SessionConfig: ResolveSessionName threw: %s", e.what());
				return "";
			}
			catch (...)
			{
				LOG_WARN("SessionConfig: ResolveSessionName threw an unknown exception.");
				return "";
			}
		}

		// Splits a dot-separated path into an RFC 6901 JSON pointer.
		nlohmann::json::json_pointer ToJsonPointer(const std::string& path)
		{
			std::string pointer;
			pointer.reserve(path.size() + 1);

			for (char c : path)
				pointer += (c == '.') ? '/' : c;

			return nlohmann::json::json_pointer("/" + pointer);
		}

		nlohmann::json GetFrom(const Store& store, const std::string& path, const nlohmann::json& defaultValue)
		{
			const auto pointer = ToJsonPointer(path);
			if (!store.data.contains(pointer))
			{
				LOG_DEBUG("SessionConfig: Get('%s') — not found, returning default.", path.c_str());
				return defaultValue;
			}

			LOG_DEBUG("SessionConfig: Get('%s') — found.", path.c_str());
			return store.data.at(pointer);
		}

		void SetIn(Store& store, const std::string& path, const nlohmann::json& value)
		{
			const auto pointer = ToJsonPointer(path);
			if (store.data.contains(pointer) && store.data.at(pointer) == value)
			{
				// Same value already staged/committed -- nothing changed, so
				// nothing to write. A caller re-asserting a value it didn't
				// actually change (e.g. a per-tick compose row re-confirming its
				// own last write) must never mark the config dirty on its own.
				return;
			}

			store.data[pointer] = value;
			store.dirty = true;

			LOG_DEBUG("SessionConfig: staged '%s' = %s for the next commit.", path.c_str(), value.dump().c_str());
		}

		// First run of Every game: starts the shared choices from the save file
		// written most recently, so choices made before this setting existed carry
		// over. The save files are only read. One that will not parse is skipped
		// for the next newest; with none usable the choices start at their defaults.
		void SeedShared()
		{
			std::vector<SessionStore::SeedCandidate> files;
			std::error_code ec;
			for (std::filesystem::directory_iterator it(g_configDir, ec), end; !ec && it != end; it.increment(ec))
			{
				std::error_code entryEc;
				if (!it->is_regular_file(entryEc) || entryEc)
					continue;
				const auto written = it->last_write_time(entryEc);
				if (!entryEc)
					files.push_back({ it->path().filename().string(), written });
			}

			for (const SessionStore::SeedCandidate& file : SessionStore::SeedOrder(std::move(files)))
			{
				nlohmann::json data;
				if (ReadJsonFile(g_configDir + "\\" + file.fileName, data) != ReadResult::Parsed || !data.is_object())
					continue;

				g_shared.data  = std::move(data);
				g_shared.dirty = true;
				CommitStore(g_shared, GetSharedPath(), true);
				LOG_INFO("SessionConfig: Every game choices started from '%s'.", file.fileName.c_str());
				return;
			}
		}

		// Reads the shared choices into memory, seeding the file first if there is none.
		void LoadShared()
		{
			g_shared = Store{};

			const std::string path = GetSharedPath();
			std::error_code staleEc;
			std::filesystem::remove(path + ".tmp", staleEc);

			switch (ReadJsonFile(path, g_shared.data))
			{
				case ReadResult::Missing:
					SeedShared();
					break;
				case ReadResult::Unreadable:
					LOG_WARN("SessionConfig: failed to parse '%s' — starting with an empty config.", SessionStore::kSharedFileName);
					g_shared.data = nlohmann::json::object();
					break;
				case ReadResult::Parsed:
					break;
			}
			if (!g_shared.data.is_object())
				g_shared.data = nlohmann::json::object();
			g_sharedLoaded = true;
		}
	}

	void Initialize(IPluginSelf* self)
	{
		const std::string pluginName = (self && self->name) ? self->name : "BetterCheats";
		const std::string moduleDir = GetModuleDirectory();
		g_configDir = moduleDir + "\\" + pluginName;

		LOG_DEBUG("SessionConfig: module directory '%s'.", moduleDir.c_str());
		LOG_DEBUG("SessionConfig: config directory '%s'.", g_configDir.c_str());

		std::error_code ec;
		std::filesystem::create_directories(g_configDir, ec);
		if (ec)
			LOG_WARN("SessionConfig: failed to create config directory '%s': %s", g_configDir.c_str(), ec.message().c_str());
		else
			LOG_DEBUG("SessionConfig: config directory ready '%s'.", g_configDir.c_str());
	}

	void Shutdown()
	{
		// Force -- this is the last chance to write anything staged since the
		// last debounced commit. Plain file I/O + the in-memory stores below,
		// no UObject access, so it's fine even when PluginShutdown is running
		// off the game thread (the loader's RELOAD path).
		Commit(true);

		std::lock_guard<std::mutex> lock(g_mutex);
		LOG_DEBUG("SessionConfig: shutting down — discarding session '%s'.", g_sessionName.c_str());
		g_save = Store{};
		g_shared = Store{};
		g_sessionName.clear();
		g_loaded  = false;
		g_sharedLoaded = false;
		g_betweenWorlds = false;
	}

	bool SetEveryGame(bool everyGame)
	{
		Commit(true);

		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_everyGame == everyGame)
			return false;

		g_everyGame = everyGame;
		g_shared = Store{};
		g_sharedLoaded = false;
		// With no world to read them for, the choices load with the next one.
		if (g_everyGame && g_loaded && !g_betweenWorlds)
			LoadShared();
		++g_generation;
		LOG_INFO("SessionConfig: cheat settings are now %s.", g_everyGame ? "every game" : "per save");
		return true;
	}

	void RequestEveryGame(bool everyGame)
	{
		g_everyGameRequest = everyGame ? 1 : 0;
	}

	bool ApplyEveryGameRequest()
	{
		const int request = g_everyGameRequest.exchange(-1);
		return request >= 0 && SetEveryGame(request == 1);
	}

	bool IsEveryGame()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		return g_everyGame;
	}

	bool ChoicesShared()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		return g_everyGame && g_sharedLoaded;
	}

	void StartUnsaved()
	{
		Commit(true);

		std::lock_guard<std::mutex> lock(g_mutex);
		g_sessionName.clear();
		g_save   = Store{};
		g_loaded = true;
		g_betweenWorlds = false;
		g_sharedLoaded = false;
		if (g_everyGame)
			LoadShared();
		++g_generation;
	}

	void BetweenWorlds()
	{
		Commit(true);

		std::lock_guard<std::mutex> lock(g_mutex);
		g_sessionName.clear();
		g_save   = Store{};
		g_shared = Store{};
		g_sharedLoaded = false;
		g_loaded = true;
		g_betweenWorlds = true;
		++g_generation;
	}

	void Reload()
	{
		// Flush whatever the OUTGOING session left dirty before switching --
		// otherwise the reset below silently drops an edit that was
		// still waiting out the debounce window.
		Commit(true);

		std::string sessionName = ResolveSessionName();
		if (sessionName.empty())
		{
			LOG_INFO("SessionConfig: no session name — settings are not saved per save until a named session loads.");
			// An unsaved config that is already running keeps what was staged in it.
			bool unsaved = false;
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				unsaved = g_loaded && g_sessionName.empty() && !g_betweenWorlds;
			}
			if (!unsaved)
				StartUnsaved();
			return;
		}

		std::lock_guard<std::mutex> lock(g_mutex);

		g_sessionName = std::move(sessionName);
		g_save = Store{};

		const std::string configPath = GetConfigPath();
		LOG_DEBUG("SessionConfig: resolved session name '%s'.", g_sessionName.c_str());
		LOG_DEBUG("SessionConfig: reading config file '%s'.", configPath.c_str());

		// A leftover temp file from a Commit() that wrote but never got to
		// rename (killed mid-write) never affects this read -- it lives at a
		// different path -- but clear it out anyway so it doesn't sit there
		// forever; a failed remove here is harmless, the next Commit() just
		// overwrites it.
		std::error_code staleEc;
		std::filesystem::remove(configPath + ".tmp", staleEc);

		switch (ReadJsonFile(configPath, g_save.data))
		{
			case ReadResult::Parsed:
				LOG_DEBUG("SessionConfig: parsed config file '%s'.", configPath.c_str());
				break;
			case ReadResult::Unreadable:
				LOG_WARN("SessionConfig: failed to parse '%s' — starting with an empty config.", configPath.c_str());
				g_save.data = nlohmann::json::object();
				break;
			case ReadResult::Missing:
				LOG_DEBUG("SessionConfig: no existing config file at '%s' — starting with an empty config.", configPath.c_str());
				break;
		}

		g_betweenWorlds = false;
		g_sharedLoaded = false;
		if (g_everyGame)
			LoadShared();

		g_loaded = true;
		++g_generation;
		LOG_INFO("SessionConfig: loaded session '%s' (%s).", g_sessionName.c_str(), configPath.c_str());
	}

	bool IsLoaded()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		return g_loaded;
	}

	uint32_t Generation()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		return g_loaded ? g_generation : 0;
	}

	std::string GetSessionName()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		return g_sessionName;
	}

	nlohmann::json Get(const std::string& path, const nlohmann::json& defaultValue)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_loaded)
		{
			LOG_DEBUG("SessionConfig: Get('%s') — no session loaded, returning default.", path.c_str());
			return defaultValue;
		}
		return GetFrom(ChoiceStore(), path, defaultValue);
	}

	nlohmann::json GetSaved(const std::string& path, const nlohmann::json& defaultValue)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_loaded)
			return defaultValue;
		return GetFrom(g_save, path, defaultValue);
	}

	void Set(const std::string& path, const nlohmann::json& value)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_loaded)
		{
			LOG_DEBUG("SessionConfig: Set('%s') — no session loaded, ignoring.", path.c_str());
			return;
		}
		SetIn(ChoiceStore(), path, value);
	}

	void SetSaved(const std::string& path, const nlohmann::json& value)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_loaded)
			return;
		SetIn(g_save, path, value);
	}

	void Remove(const std::string& path)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_loaded)
			return;

		Store& store = ChoiceStore();
		const auto pointer = ToJsonPointer(path);
		if (!store.data.contains(pointer))
			return;

		store.data[pointer.parent_pointer()].erase(pointer.back());
		store.dirty = true;

		LOG_DEBUG("SessionConfig: staged removal of '%s' for the next commit.", path.c_str());
	}

	void Commit(bool force)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_loaded)
			return;

		// An unnamed session has no file of its own, so its save store never
		// writes; the shared choices are not a save's file and always do.
		if (!g_sessionName.empty())
			CommitStore(g_save, GetConfigPath(), force);
		if (g_sharedLoaded)
			CommitStore(g_shared, GetSharedPath(), force);
	}
}
