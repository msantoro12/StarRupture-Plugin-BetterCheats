#pragma once

#include "plugin_interface.h"
#include "json.hpp"

#include <cstdint>
#include <string>

namespace BetterCheats::SessionConfig
{
	// Resolves the plugin's config folder (<Plugins>\<pluginName>\, created if
	// missing) — call once during PluginInit.
	void Initialize(IPluginSelf* self);
	void Shutdown();

	// Switches to a config with no save file behind it: world state reads as its
	// default and is never written to disk. The choices are the shared ones in
	// Every game (loaded and written as usual) and defaults held in memory only
	// in Per save. Force-commits the outgoing session first.
	void StartUnsaved();

	// A world ended and the next has not loaded: like StartUnsaved, but every
	// key reads as its default, shared choices included, until Reload().
	void BetweenWorlds();

	// "Cheat settings": true = Every game (one set of choices for every world),
	// false = Per save (each save keeps its own). Commits what is staged, then
	// switches the store the choices live in and reloads it if a world is loaded.
	// Game thread only; the caller re-applies the choices afterwards. Returns
	// whether the mode changed.
	bool SetEveryGame(bool everyGame);

	// The mode in effect: true = Every game, false = Per save.
	bool IsEveryGame();

	// True while the choices are read from and written to the shared store.
	bool ChoicesShared();

	// Asks for a mode change from any thread (the menu, the loader's config page).
	// Nothing happens until ApplyEveryGameRequest() runs on the game tick.
	void RequestEveryGame(bool everyGame);

	// Applies a pending request through SetEveryGame. Game thread only (tick).
	// Returns true when the mode changed, so the caller re-applies the choices.
	bool ApplyEveryGameRequest();

	// Resolves the active save's session name from UCrSaveSubsystem and loads
	// its JSON config from <Plugins>\<pluginName>\<SessionName>.json, plus the
	// shared choices in Every game. Must run
	// on the game thread (e.g. from OnExperienceLoadComplete). Force-commits
	// whatever the PREVIOUS session left dirty before switching, so a session
	// change never silently drops an edit that hadn't been written yet.
	// With no session name, it runs unsaved (see StartUnsaved).
	void Reload();

	// True once Reload() has resolved a session and loaded (or created) its config.
	bool IsLoaded();

	// Bumped by every successful Reload(); 0 while no session is loaded. Lets a
	// per-tick caller do a one-off config read once per loaded session instead
	// of every frame.
	uint32_t Generation();

	std::string GetSessionName();

	// Reads the value at a dot-separated path (e.g. "playerAttributes.maxHealth").
	// Returns defaultValue if no session is loaded or the path doesn't exist.
	// Get/Set/Remove are for the player's CHOICES: they use the shared store in
	// Every game and the save's own in Per save.
	nlohmann::json Get(const std::string& path, const nlohmann::json& defaultValue);

	// Same as Get/Set, but for what the game or a save did rather than what the
	// player chose (compose records, the movement baseline, the wave pause
	// record): always the save's own store, in both modes.
	nlohmann::json GetSaved(const std::string& path, const nlohmann::json& defaultValue);
	void SetSaved(const std::string& path, const nlohmann::json& value);

	// Writes the value at a dot-separated path, in memory only. No-op if the
	// value already matches what's stored (nothing to commit), or if no
	// session is currently loaded. Touches no disk -- call Commit() (from the
	// engine tick) to actually persist. Safe from any thread; guarded by the
	// same lock Commit() uses.
	void Set(const std::string& path, const nlohmann::json& value);

	// Drops the value at a dot-separated path, in memory only, the same way
	// Set() stages a write -- for a key a newer build no longer reads. No-op
	// if the path doesn't exist or no session is loaded.
	void Remove(const std::string& path);

	// Persists the in-memory config to disk if something staged by Set() is
	// still pending, atomically (temp file, then replace). Debounced so a
	// slider held down for a second doesn't turn into a write per frame --
	// call it every engine tick; it no-ops almost all of those calls (nothing
	// dirty, or the debounce window hasn't elapsed). Pass force=true to flush
	// right now regardless of the debounce -- used on shutdown and before a
	// session switch, where a delayed write would just be lost. Plain file
	// I/O only, no UObject access, so it's safe to call from the render
	// thread (PluginShutdown's RELOAD path runs there).
	void Commit(bool force = false);
}
