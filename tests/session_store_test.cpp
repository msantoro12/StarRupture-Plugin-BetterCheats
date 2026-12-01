// Checks BetterCheats/session_store.h without the game.
//   cl /nologo /std:c++20 /EHsc /W4 tests\session_store_test.cpp && session_store_test.exe

#include "../BetterCheats/session_store.h"

#include <chrono>
#include <cstdio>

using namespace BetterCheats::SessionStore;

static int g_failed = 0;
#define CHECK(x) ((x) ? void() : (++g_failed, void(std::printf("FAIL line %d: %s\n", __LINE__, #x))))

static std::filesystem::file_time_type At(int seconds)
{
	return std::filesystem::file_time_type{} + std::chrono::seconds(seconds);
}

static std::vector<std::string> Names(const std::vector<SeedCandidate>& files)
{
	std::vector<std::string> names;
	for (const SeedCandidate& f : files)
		names.push_back(f.fileName);
	return names;
}

int main()
{
	// The default, and anything that is not PerSave, is Every game.
	CHECK(IsEveryGame(kEveryGame));
	CHECK(!IsEveryGame(kPerSave));
	CHECK(!IsEveryGame("persave") && !IsEveryGame("PERSAVE"));
	for (const char* other : { "", "EveryGame", "everygame", "Every game", "true", "0" })
		CHECK(IsEveryGame(other));

	// The shared file is never a save's file, whatever the save is called.
	CHECK(!IsSaveFileName(kSharedFileName));
	CHECK(IsSaveFileName("My Base.json"));
	CHECK(IsSaveFileName("Default.json"));
	CHECK(!IsSaveFileName(".json"));
	CHECK(!IsSaveFileName("My Base.json.tmp"));
	CHECK(!IsSaveFileName(std::string(kSharedFileName) + ".tmp"));
	CHECK(!IsSaveFileName("presets.txt"));
	CHECK(!IsSaveFileName(""));

	// Seed order: newest write first, ties by name ascending, only save files.
	{
		const auto order = Names(SeedOrder({
			{ "old.json", At(10) },
			{ "new.json", At(30) },
			{ "mid.json", At(20) },
			{ std::string(kSharedFileName), At(99) },
			{ "new.json.tmp", At(99) },
			{ "notes.txt", At(99) },
		}));
		CHECK((order == std::vector<std::string>{ "new.json", "mid.json", "old.json" }));
	}
	{
		const auto order = Names(SeedOrder({
			{ "b.json", At(5) }, { "c.json", At(5) }, { "a.json", At(5) }, { "z.json", At(6) },
		}));
		CHECK((order == std::vector<std::string>{ "z.json", "a.json", "b.json", "c.json" }));
	}
	CHECK(SeedOrder({}).empty());
	CHECK(SeedOrder({ { std::string(kSharedFileName), At(1) } }).empty());

	std::printf(g_failed ? "%d check(s) failed\n" : "all checks passed\n", g_failed);
	return g_failed ? 1 : 0;
}
