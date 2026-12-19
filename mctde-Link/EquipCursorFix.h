/*
    EquipCursorFix  -  mctde-Link (built into d3d9.dll)

    Fixes a vanilla PTDE bug in the equipment menu: opening the item list for an EMPTY slot is
    supposed to put the cursor back on the row you last picked from for that slot, but when
    that row is on the last page of the list the game drops the cursor on the bottom row
    instead. Items you drop and pick back up are re-added at the end of the list, so a
    hand-arranged set of weapons lives exactly on that last page.

    Mechanism (see EquipCursorFix.cpp for the full write-up): the list-open routine of
    FrpgMenuDlgEquipList clamps the remembered scroll position with an off-by-one
    (`scrollTop + rows >= N` instead of `>`) and then forces `cursorRow = rows - 1`. We
    replace that 39-byte clamp with one that leaves a still-valid position alone and, when
    the list really did get shorter, keeps the same item highlighted. Reversible, located by
    a unique AoB so it survives relocation.
*/
#pragma once

// Gate from Direct3DCreate9 on the game's main thread (idempotent). Reads the
// [EquipCursorFix] ini section; on by default (it only corrects a vanilla bug).
void EquipCursorFix_Start();

// Revert the patch on teardown (idempotent).
void EquipCursorFix_Restore();
