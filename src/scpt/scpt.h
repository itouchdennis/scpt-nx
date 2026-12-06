#pragma once
#include "core/input.h"
#include "cpu/x86_context.h"
// Pandora Tomorrow's game patches, game thread

namespace scpt {

// input::SetAiming from the player controller's state (aiming.cpp), once a frame
void UpdateAiming();
// host console commands (console.cpp: SCPT_CONSOLE=<file> on Linux), once a frame
void ConsoleTick(X86Context& ctx);
// the scripted pad over port 0 (console.cpp), on each pad read
void ScriptPad(input::Pad& pad);

}  // namespace scpt
