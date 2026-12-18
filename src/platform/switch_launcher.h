#pragma once
#include <string>

#include "switch_config.h"

// ---------------------------------------------------------------------------
// Built-in game selector frontend, modelled after krkrsdl3's Switch launcher:
// a file browser inside the same NRO/binary that lets the player pick a game
// directory on the SD card (Switch) or local filesystem (desktop --launcher).
// ---------------------------------------------------------------------------
namespace advhd {

// Shows the browser until the user selects a game directory or exits.
// Returns true and writes the game directory to out_target_path when selected;
// returns false when cancelled.  cfg is updated (renderer / last_target) and
// persisted when the user changes selections.
bool RunLauncher(std::string &out_target_path, LauncherConfig &cfg);

} // namespace advhd
