#pragma once

#include <Windows.h>

#include <string>
#include <vector>

struct FenceStylePreset {
  const char* id;
  const wchar_t* name;
  COLORREF background;  // gradient bottom stop (the panel's resting colour)
  COLORREF bg_top;      // gradient top stop — explicit since the 2026-12
                        // material upgrade (mockup2): the renderer used to
                        // guess it by lightening `background`, which flattened
                        // the deep presets. Top is lighter / airier, bottom
                        // deeper; alpha also ramps +14 → −10 across the pair.
  COLORREF accent;
  COLORREF title;   // title + caption ink
  BYTE alpha;       // panel fill alpha 0-255 (wallpaper shows through)
  int radius;       // corner radius (px @ 96 DPI)
  int specular;     // specular highlight strength, percent (100 = neutral).
                    // Baked into the preset: the former global glass-tuning
                    // sliders were retired, presets are the only truth.
  DWORD plate;      // icon-cell backing plate, ARGB (alpha = plate strength).
                    // Light presets: translucent white (order/readability);
                    // dark presets: a whisper of tinted white. Painted under
                    // every icon cell in both grid and list densities.
  DWORD shadow;     // drop-shadow colour, ARGB (alpha = peak shadow alpha).
                    // Carries the preset's colour temperature — e.g. 暮金
                    // casts a warm-brown shadow, a black one would dirty it.
  bool light;       // light panel → dark ink / darker border
};

const FenceStylePreset* FenceStyleById(const std::string& id);
const FenceStylePreset& DefaultFenceStyle();
std::vector<const FenceStylePreset*> AllFenceStyles();
std::string NormalizeFenceStyleId(const std::string& id);

// ---------------------------------------------------------------------------
// Chameleon: derive a fence palette from the current desktop wallpaper.
//
// Fences 6 blends fences into the wallpaper's palette. The presets above are
// static, so chameleon is resolved at paint time: sample the wallpaper, pick
// its dominant hue, and synthesise a panel colour + accent that sit naturally
// on it. `FenceStyleById("chameleon")` returns a process-cached result, so
// callers need no special casing.
//
// Returns a dark panel with a light accent when the wallpaper is dark, and a
// light panel with a saturated accent when it is light — the same contrast
// contract the hand-picked presets follow.
// ---------------------------------------------------------------------------
constexpr char kChameleonStyleId[] = "chameleon";
constexpr char kLiquidGlassStyleId[] = "liquid_glass";

// Recompute the cached chameleon palette from the current wallpaper. Call
// after a wallpaper change so the next paint picks up the new colours.
void RefreshChameleonPalette();
// True when the chameleon palette has been resolved at least once.
bool ChameleonPaletteReady();
