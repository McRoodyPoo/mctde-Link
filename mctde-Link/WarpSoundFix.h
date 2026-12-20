/*
    WarpSoundFix  -  mctde-Link (built into d3d9.dll)

    Lets the Traversal Trinket's sounds play through a cutscene warp. About half a second into
    PlayCutsceneAndWarpAllPlayers the game's sound manager stops every sound in the warp's
    group, which cut the trinket's sound off for everyone who heard it start.

    Mechanism (see WarpSoundFix.cpp for the full write-up): the loop that stops those sounds is
    44 bytes of sound-manager command case 33. We replace it with the same logic plus one test
    up front that skips a sound whose event name starts with "s1" -- the mod's own s1000900xx
    events. Reversible, located by a unique AoB so it survives relocation. An exe that already
    carries the same 44 bytes on disk is recognised and left alone.
*/
#pragma once

// Gate from Direct3DCreate9 on the game's main thread (idempotent). Reads the
// [WarpSoundFix] ini section; on by default.
void WarpSoundFix_Start();

// Revert the patch on teardown (idempotent).
void WarpSoundFix_Restore();
