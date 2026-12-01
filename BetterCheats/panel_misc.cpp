#include "panel_misc.h"
#include "plugin_config.h"
#include "session_config.h"
#include "map_fields.h"
#include "world_wind.h"

namespace BetterCheats::Panels
{
	namespace
	{
		void ChooseCheatSettings(bool everyGame)
		{
			BetterCheatsConfig::Config::SetCheatSettings(everyGame);
			SessionConfig::RequestEveryGame(everyGame);
		}
	}

	void RenderMisc(IModLoaderImGui* imgui)
	{
		// The wind option is our own setting, so it draws the same either way.
		Features::Section(imgui, Features::WindMute, [&](bool /*greyed*/)
		{
			imgui->SeparatorText("Audio");
			Wind::RenderImGui(imgui);
		});

		// Our own setting, drawn whether or not a server has other rows greyed.
		imgui->SeparatorText("Saving");
		const bool everyGame = SessionConfig::IsEveryGame();
		if (imgui->BeginCombo("Cheat settings", everyGame ? "Every game" : "Per save"))
		{
			if (imgui->Selectable("Every game", everyGame) && !everyGame)
				ChooseCheatSettings(true);
			imgui->SetItemTooltip("One set of cheat choices for every world, save and server.");
			if (imgui->Selectable("Per save", !everyGame) && everyGame)
				ChooseCheatSettings(false);
			imgui->SetItemTooltip("Each save keeps its own cheat choices. A new save starts with every cheat off.");
			imgui->EndCombo();
		}
	}
}
