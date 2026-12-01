#pragma once

// Where cheat choices are kept. Plain C++ with no game types, so tests/session_store_test.cpp
// can check it without the game.

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace BetterCheats::SessionStore
{
	// The .ini value for the "Cheat settings" option.
	constexpr const char* kEveryGame = "EveryGame";
	constexpr const char* kPerSave   = "PerSave";

	// Anything but PerSave (an empty or unknown value included) means EveryGame, the default.
	// Matched ignoring case, the way the loader's config page matches a Choice.
	inline bool IsEveryGame(const std::string& value)
	{
		std::string lower = value;
		std::transform(lower.begin(), lower.end(), lower.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return lower != "persave";
	}

	// A save's file is always "<sanitised name>.json", so a name with any other
	// extension can never be one of them.
	constexpr const char* kSharedFileName = "EveryGame.shared";

	inline bool IsSaveFileName(const std::string& fileName)
	{
		constexpr std::string_view kExt = ".json";
		return fileName.size() > kExt.size() && fileName.compare(fileName.size() - kExt.size(), kExt.size(), kExt) == 0;
	}

	struct SeedCandidate
	{
		std::string                           fileName;
		std::filesystem::file_time_type written;
	};

	// The candidates to try for seeding the shared file, best first: the save
	// files only, newest write first, and on equal times the name that sorts first.
	inline std::vector<SeedCandidate> SeedOrder(std::vector<SeedCandidate> files)
	{
		files.erase(std::remove_if(files.begin(), files.end(),
			[](const SeedCandidate& f) { return !IsSaveFileName(f.fileName); }), files.end());
		std::sort(files.begin(), files.end(), [](const SeedCandidate& a, const SeedCandidate& b)
		{
			return a.written != b.written ? a.written > b.written : a.fileName < b.fileName;
		});
		return files;
	}
}
