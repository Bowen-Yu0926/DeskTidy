#pragma once

#include "layout.h"

#include <Windows.h>

// Modal canvas: drag fences, rename, set portal. Returns true when applied.
bool ShowLayoutEditor(HWND owner, AppState* state);
// Theme linkage: repaint the editor if it is open (palette is read in Paint
// from theme_surface; a theme switch while open needs the invalidate).
void RefreshLayoutEditorTheme();
