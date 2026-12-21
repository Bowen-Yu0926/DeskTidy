// Theme derivation (audit #35): six-preset table completeness, accent /
// ink contrast floors, plate state hierarchy (resting < hover < selected),
// and chameleon light/dark material borrowing.
//
// Links the real src/fence_style.cpp and includes the header-only
// theme_surface.h derivation layer, so on Windows this runs headless in
// CI like the other native/tests. Chameleon sampling reads the runner's
// wallpaper there, so the chameleon checks assert branch coherence
// (whichever of light/cloud or dark/obsidian was sampled, every borrowed
// field must agree) rather than a fixed branch. On Linux the same sources
// build against small Windows.h/gdiplus.h shims whose solid-desktop colour
// is env-controlled, which forces each branch in turn; only the wallpaper
// sampler's platform calls are shimmed, the derivation is the real code.
//
// Coverage boundary: the plate hierarchy constants live at the paint sites
// (layout_editor.cpp DrawMistBtn: resting plate floor 70, hover +42,
// active = solid ButtonFill; fence_window.cpp icon cells: hover accent
// a64 < selected a110). Those translation units are not linkable here, so
// this test locks the derived quantities they compose from (plate alpha,
// PlateArgb floor, solid selected fill) and the ordering arithmetic, not
// the paint-site literals themselves.
#include "fence_style.h"
#include "theme_surface.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>

namespace {

int g_fails = 0;
int g_checks = 0;

void Expect(bool ok, const char* msg) {
  ++g_checks;
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_fails;
  }
}

void ExpectNear(double got, double want, double eps, const char* msg) {
  ++g_checks;
  if (std::fabs(got - want) > eps) {
    std::fprintf(stderr, "FAIL: %s got=%.4f want=%.4f\n", msg, got, want);
    ++g_fails;
  }
}

using theme_surface::AlphaOf;
using theme_surface::Contrast;
using theme_surface::Derive;
using theme_surface::Luminance;

// Neutral mid wallpaper the DESIGN contrast accounting composites over.
const COLORREF kWallpaper = RGB(122, 110, 140);
const COLORREF kWhite = RGB(255, 255, 255);
const COLORREF kDarkInk = RGB(31, 46, 61);

const char* kSixIds[] = {"cloud", "obsidian", "celadon",
                         "sunset", "navy",    "liquid_glass"};

void TestPresetTableCompleteness() {
  std::set<std::string> ids;
  std::set<std::string> ornament_ids;
  int light_count = 0;
  char msg[128];
  for (const char* id : kSixIds) {
    const FenceStylePreset* p = FenceStyleById(id);
    std::snprintf(msg, sizeof(msg), "%s resolves to itself", id);
    Expect(p && std::string(p->id) == id, msg);
    if (!p) continue;
    ids.insert(p->id);
    ornament_ids.insert(p->ornament_id);
    if (p->light) ++light_count;

    std::snprintf(msg, sizeof(msg), "%s name/ornament stem present", id);
    Expect(p->name && p->name[0] != L'\0' && p->ornament_id &&
               p->ornament_id[0] != '\0',
           msg);
    // Representative alpha is the middle stop by contract.
    std::snprintf(msg, sizeof(msg), "%s alpha == alpha_mid", id);
    Expect(p->alpha == p->alpha_mid, msg);
    std::snprintf(msg, sizeof(msg), "%s panel alphas in (0,255]", id);
    Expect(p->alpha_top > 0 && p->alpha_mid > 0 && p->alpha_bottom > 0,
           msg);
    // Linked surfaces are more opaque than the panel (readability), and
    // bubble is the most opaque of the three.
    std::snprintf(msg, sizeof(msg), "%s surface alphas above panel", id);
    Expect(p->island_alpha > p->alpha_top && p->dock_alpha >= p->alpha_top &&
               p->bubble_alpha >= p->island_alpha &&
               p->bubble_alpha >= p->dock_alpha,
           msg);
    std::snprintf(msg, sizeof(msg), "%s geometry sane", id);
    Expect(p->mid_pos >= 5 && p->mid_pos <= 95 && p->radius > 0 &&
               p->tab_radius > 0 && p->plate_radius > 0 &&
               p->ornament_size == 30 && p->shadow_blur > 0 &&
               p->specular >= 100,
           msg);
    // Material language fully specified: no preset silently falls back to
    // a none/flat field, and every ARGB strength byte is non-zero.
    std::snprintf(msg, sizeof(msg), "%s material fields specified", id);
    Expect(p->sheen != FenceSheen::kNone && p->edge != FenceEdge::kFlat &&
               p->decor != FenceDecor::kNone &&
               p->ornament != FenceOrnament::kNone &&
               AlphaOf(p->sheen_color) > 0 && AlphaOf(p->edge_color) > 0 &&
               AlphaOf(p->decor_color) > 0 && AlphaOf(p->plate) > 0 &&
               AlphaOf(p->plate_edge) > 0 && AlphaOf(p->shadow) > 0 &&
               AlphaOf(p->ornament_color) == 255,
           msg);
    std::snprintf(msg, sizeof(msg), "%s texture alpha coherent", id);
    Expect((p->texture == FenceTexture::kNone) == (p->texture_alpha == 0),
           msg);
    // Light presets carry dark ink, dark presets light ink.
    std::snprintf(msg, sizeof(msg), "%s light flag matches ink/bg", id);
    Expect(p->light == (Luminance(p->bg_mid) > Luminance(p->title)) &&
               p->light == (Luminance(p->title) < 0.18),
           msg);
  }
  Expect(ids.size() == 6, "six distinct preset ids");
  Expect(ornament_ids.size() == 6, "six distinct ornament stems");
  Expect(light_count == 3, "three light + three dark presets");
  // liquid_glass keeps its id but its asset stem is "glass".
  Expect(std::string(FenceStyleById("liquid_glass")->ornament_id) == "glass",
         "liquid_glass ornament stem is glass");
  Expect(std::string(DefaultFenceStyle().id) == "obsidian",
         "default preset is obsidian");
}

void TestNormalizeAndLookup() {
  Expect(NormalizeFenceStyleId("cloud") == "cloud", "normalize current id");
  Expect(NormalizeFenceStyleId("chameleon") == "chameleon",
         "normalize chameleon");
  Expect(NormalizeFenceStyleId("mica") == "cloud", "mica -> cloud");
  Expect(NormalizeFenceStyleId("cream") == "cloud", "cream -> cloud");
  Expect(NormalizeFenceStyleId("slate") == "obsidian", "slate -> obsidian");
  Expect(NormalizeFenceStyleId("glass") == "liquid_glass",
         "glass -> liquid_glass");
  Expect(NormalizeFenceStyleId("cyberpunk") == "navy", "cyberpunk -> navy");
  Expect(NormalizeFenceStyleId("aurora") == "celadon", "aurora -> celadon");
  Expect(NormalizeFenceStyleId("rose") == "sunset", "rose -> sunset");
  Expect(NormalizeFenceStyleId("no-such-theme") == "obsidian",
         "unknown -> obsidian");
  Expect(NormalizeFenceStyleId("") == "obsidian", "empty -> obsidian");
  Expect(std::string(FenceStyleById("mica")->id) == "cloud",
         "lookup retired id resolves");
  Expect(std::string(FenceStyleById("bogus")->id) == "obsidian",
         "lookup unknown falls back to default");
}

void TestContrastFloors() {
  char msg[128];
  for (const char* id : kSixIds) {
    const FenceStylePreset& p = *FenceStyleById(id);
    const theme_surface::Palette pal = Derive(p);
    // Title ink vs every gradient stop (worst measured: sunset top 7.25).
    std::snprintf(msg, sizeof(msg), "%s title contrast vs stops >= 7", id);
    Expect(Contrast(p.title, p.bg_top) >= 7.0 &&
               Contrast(p.title, p.bg_mid) >= 7.0 &&
               Contrast(p.title, p.background) >= 7.0,
           msg);
    // Raw accent is a graphic accent: >= 3:1 on the mid stop (cloud 3.97
    // is the floor case). As text it must go through AccentForBase.
    std::snprintf(msg, sizeof(msg), "%s accent vs bg_mid >= 3", id);
    Expect(Contrast(p.accent, p.bg_mid) >= 3.0, msg);
    std::snprintf(msg, sizeof(msg), "%s AccentForBase reaches 4.5", id);
    Expect(Contrast(theme_surface::AccentForBase(p.accent, p.bg_mid),
                    p.bg_mid) >= 4.5 &&
               Contrast(theme_surface::AccentForBase(p.accent, kWhite),
                        kWhite) >= 4.5 &&
               Contrast(theme_surface::AccentForBase(p.accent, kDarkInk),
                        kDarkInk) >= 4.5,
           msg);
    // Muted (title weakened 20% toward bg_mid) still readable: >= 4.
    std::snprintf(msg, sizeof(msg), "%s muted vs bg_mid >= 4", id);
    Expect(Contrast(pal.muted, p.bg_mid) >= 4.0, msg);
    // On-accent ink picks the better of white/dark, and the button fill
    // pairing (ButtonFill + OnAccentInk) always reaches 4.5.
    std::snprintf(msg, sizeof(msg), "%s on-accent ink is the better ink", id);
    Expect(pal.on_accent == theme_surface::OnAccentInk(p.accent) &&
               Contrast(pal.on_accent, p.accent) >=
                   Contrast(pal.on_accent == kWhite ? kDarkInk : kWhite,
                            p.accent),
           msg);
    std::snprintf(msg, sizeof(msg), "%s button fill + ink >= 4.5", id);
    Expect(Contrast(pal.on_accent, theme_surface::ButtonFill(p.accent)) >=
               4.5,
           msg);
    std::snprintf(msg, sizeof(msg), "%s PrimaryAccent white text >= 4.5", id);
    Expect(Contrast(kWhite, theme_surface::PrimaryAccent(p.accent)) >= 4.5,
           msg);
    // Island/bubble surfaces composited over a neutral wallpaper keep
    // title contrast >= 9.3 (DESIGN accounting claim).
    std::snprintf(msg, sizeof(msg), "%s island/bubble ink >= 9.3 on wall",
                  id);
    Expect(Contrast(p.title, theme_surface::CompositeOver(
                                 p.bg_mid, p.island_alpha, kWallpaper)) >=
                   9.3 &&
               Contrast(p.title, theme_surface::CompositeOver(
                                     p.bg_mid, p.bubble_alpha, kWallpaper)) >=
                   9.3,
           msg);
    // Extreme wallpapers (AUDIT5 A7): island muted (the permanent date
    // line) must hold 4.5 over pure black AND pure white. Before the
    // fix the light trio measured 2.60-3.48 over black.
    std::snprintf(msg, sizeof(msg), "%s island muted >= 4.5 on extremes",
                  id);
    Expect(Contrast(pal.muted, theme_surface::CompositeOver(
                                   p.bg_mid, p.island_alpha,
                                   RGB(0, 0, 0))) >= 4.5 &&
               Contrast(pal.muted, theme_surface::CompositeOver(
                                       p.bg_mid, p.island_alpha, kWhite)) >=
                   4.5,
           msg);
    // Fence title over extreme wallpapers: panel-only >= 4.5 for five
    // themes; liquid_glass keeps its settled extreme transparency and
    // relies on the white halo ring (alpha 128 neighbourhood >= 4.5).
    if (std::string(id) == "liquid_glass") {
      std::snprintf(msg, sizeof(msg), "%s halo neighbourhood >= 4.5", id);
      auto halo_over = [&](COLORREF wp) {
        return theme_surface::CompositeOver(
            kWhite, 128,
            theme_surface::CompositeOver(p.bg_mid, p.alpha_mid, wp));
      };
      Expect(Contrast(p.title, halo_over(RGB(0, 0, 0))) >= 4.5 &&
                 Contrast(p.title, halo_over(kWhite)) >= 4.5,
             msg);
    } else {
      std::snprintf(msg, sizeof(msg), "%s fence title >= 4.5 on extremes",
                    id);
      Expect(Contrast(p.title, theme_surface::CompositeOver(
                                   p.bg_mid, p.alpha_mid, RGB(0, 0, 0))) >=
                     4.5 &&
                 Contrast(p.title, theme_surface::CompositeOver(
                                       p.bg_mid, p.alpha_mid, kWhite)) >=
                     4.5,
             msg);
    }
  }
  // Derivation primitives.
  ExpectNear(Contrast(kWhite, RGB(0, 0, 0)), 21.0, 0.01,
             "contrast white/black is 21");
  ExpectNear(Luminance(kWhite), 1.0, 1e-9, "luminance white is 1");
  ExpectNear(Luminance(RGB(0, 0, 0)), 0.0, 1e-9, "luminance black is 0");
  Expect(theme_surface::Blend(RGB(0, 0, 0), kWhite, 0.f) == RGB(0, 0, 0) &&
             theme_surface::Blend(RGB(0, 0, 0), kWhite, 1.f) == kWhite &&
             theme_surface::Blend(RGB(0, 0, 0), kWhite, 2.f) == kWhite,
         "blend endpoints clamp");
  Expect(theme_surface::CompositeOver(kWhite, 0, RGB(0, 0, 0)) ==
                 RGB(0, 0, 0) &&
             theme_surface::CompositeOver(kWhite, 255, RGB(0, 0, 0)) ==
                 kWhite,
         "composite alpha endpoints");
  Expect(theme_surface::Hex(RGB(0x4A, 0x7C, 0xC2)) == "#4A7CC2", "hex format");
  Expect(theme_surface::Rgba(RGB(1, 2, 3), 255) == "rgba(1, 2, 3, 1.000)",
         "rgba format");
  // AccentForBase is a no-op when the accent already passes.
  const COLORREF celadon = FenceStyleById("celadon")->accent;
  Expect(theme_surface::AccentForBase(
             celadon, FenceStyleById("celadon")->bg_mid) == celadon,
         "AccentForBase identity when already readable");
}

void TestPlateHierarchy() {
  char msg[128];
  for (const char* id : kSixIds) {
    const FenceStylePreset& p = *FenceStyleById(id);
    const theme_surface::Palette pal = Derive(p);
    const int resting = AlphaOf(pal.PlateArgb());  // floor 70
    const int hover = resting + 42;                // DrawMistBtn lift
    const int selected = 255;                      // solid ButtonFill
    std::snprintf(msg, sizeof(msg), "%s plate resting<hover<selected", id);
    Expect(resting >= 70 && resting < hover && hover < selected, msg);
    // Resting plate itself stays a wash, never near-solid (a resting cell
    // must not look selected): every preset plate alpha <= 80.
    std::snprintf(msg, sizeof(msg), "%s resting plate is a wash", id);
    Expect(AlphaOf(p.plate) <= 80, msg);
    // PlateArgb only raises alpha to the floor, never lowers a stronger
    // plate and never touches the RGB.
    std::snprintf(msg, sizeof(msg), "%s PlateArgb floor semantics", id);
    Expect(AlphaOf(pal.PlateArgb(36)) ==
                   (AlphaOf(p.plate) > 36 ? AlphaOf(p.plate) : 36) &&
               theme_surface::RgbOf(pal.PlateArgb()) ==
                   theme_surface::RgbOf(p.plate),
           msg);
    // Surface alpha derivation: top/mid at surface alpha, bottom -14.
    std::snprintf(msg, sizeof(msg), "%s surface alpha stops", id);
    Expect(pal.AlphaTop(p.island_alpha) == p.island_alpha &&
               pal.AlphaMid(p.island_alpha) == p.island_alpha &&
               pal.AlphaBottom(p.island_alpha) == p.island_alpha - 14 &&
               pal.AlphaBottom(10) == 0,
           msg);
    // Derive mirrors the preset fields it claims to mirror.
    std::snprintf(msg, sizeof(msg), "%s Derive mirrors preset", id);
    Expect(pal.bg_top == p.bg_top && pal.bg_mid == p.bg_mid &&
               pal.bg_bottom == p.background && pal.ink == p.title &&
               pal.accent == p.accent && pal.plate == p.plate &&
               pal.light == p.light && pal.island_alpha == p.island_alpha &&
               pal.dock_alpha == p.dock_alpha &&
               pal.bubble_alpha == p.bubble_alpha &&
               pal.radius == p.radius && pal.tab_radius == p.tab_radius,
           msg);
  }
  // Fingerprints: distinct per preset, and sensitive to a colour change
  // (chameleon refreshes in place, so the cache key must move with it).
  std::set<unsigned> prints;
  for (const char* id : kSixIds) {
    prints.insert(theme_surface::Fingerprint(*FenceStyleById(id)));
  }
  Expect(prints.size() == 6, "fingerprints distinct across presets");
  FenceStylePreset mutated = *FenceStyleById("cloud");
  const unsigned before = theme_surface::Fingerprint(mutated);
  mutated.accent = RGB(1, 2, 3);
  Expect(theme_surface::Fingerprint(mutated) != before,
         "fingerprint moves with accent");
  // Current-preset slot round-trip.
  theme_surface::SetCurrentPreset(FenceStyleById("navy"));
  theme_surface::Palette cur;
  Expect(theme_surface::CurrentPalette(&cur) && cur.accent ==
             FenceStyleById("navy")->accent,
         "current palette slot");
  theme_surface::SetCurrentPreset(nullptr);
  Expect(!theme_surface::CurrentPalette(&cur), "empty slot yields no palette");
}

void TestChameleonBorrowing() {
  const FenceStylePreset* p = FenceStyleById(kChameleonStyleId);
  Expect(p && std::string(p->id) == "chameleon", "chameleon resolves");
  Expect(ChameleonPaletteReady(), "chameleon resolved after lookup");
  if (!p) return;
  const FenceStylePreset& cloud = *FenceStyleById("cloud");
  const FenceStylePreset& obsidian = *FenceStyleById("obsidian");
  if (p->light) {
    // Light wallpaper borrows cloud's material language wholesale; only
    // hues are sampled. Every borrowed field must match cloud exactly.
    Expect(p->alpha_top == cloud.alpha_top && p->alpha_mid == cloud.alpha_mid &&
               p->alpha_bottom == cloud.alpha_bottom &&
               p->radius == cloud.radius && p->texture == cloud.texture &&
               p->texture_alpha == cloud.texture_alpha &&
               p->sheen == cloud.sheen && p->edge == cloud.edge &&
               p->decor == cloud.decor && p->ornament == cloud.ornament &&
               std::string(p->ornament_id) == cloud.ornament_id &&
               p->island_alpha == cloud.island_alpha &&
               p->dock_alpha == cloud.dock_alpha &&
               p->bubble_alpha == cloud.bubble_alpha &&
               p->tab_radius == cloud.tab_radius &&
               p->plate == cloud.plate,
           "chameleon light borrows cloud language");
    Expect(Luminance(p->title) < Luminance(p->bg_mid),
           "chameleon light has dark ink");
  } else {
    Expect(p->alpha_top == obsidian.alpha_top &&
               p->alpha_mid == obsidian.alpha_mid &&
               p->alpha_bottom == obsidian.alpha_bottom &&
               p->radius == obsidian.radius &&
               p->texture == obsidian.texture &&
               p->sheen == obsidian.sheen && p->edge == obsidian.edge &&
               p->decor == obsidian.decor &&
               p->ornament == obsidian.ornament &&
               std::string(p->ornament_id) == obsidian.ornament_id &&
               p->island_alpha == obsidian.island_alpha &&
               p->dock_alpha == obsidian.dock_alpha &&
               p->bubble_alpha == obsidian.bubble_alpha &&
               p->tab_radius == obsidian.tab_radius,
           "chameleon dark borrows obsidian language");
    Expect(Luminance(p->title) > Luminance(p->bg_mid),
           "chameleon dark has light ink");
  }
  std::printf("chameleon branch: %s\n", p->light ? "light/cloud" : "dark/obsidian");
  // Sampled hues still keep title readable and accent fixable to 4.5.
  Expect(Contrast(p->title, p->bg_mid) >= 7.0,
         "chameleon title contrast >= 7");
  Expect(Contrast(theme_surface::AccentForBase(p->accent, p->bg_mid),
                  p->bg_mid) >= 4.5,
         "chameleon accent fixable to 4.5");
  Expect(p->alpha == p->alpha_mid, "chameleon alpha == alpha_mid");
  // AllFenceStyles: six presets in table order + chameleon last.
  const auto all = AllFenceStyles();
  Expect(all.size() == 7, "AllFenceStyles has 6 + chameleon");
  bool order = all.size() == 7;
  for (size_t i = 0; order && i < 6; ++i) {
    order = std::string(all[i]->id) == kSixIds[i];
  }
  Expect(order && std::string(all.back()->id) == "chameleon",
         "AllFenceStyles order, chameleon last");
}

}  // namespace

int main() {
  TestPresetTableCompleteness();
  TestNormalizeAndLookup();
  TestContrastFloors();
  TestPlateHierarchy();
  TestChameleonBorrowing();
  if (g_fails) {
    std::fprintf(stderr, "%d/%d theme checks FAILED\n", g_fails, g_checks);
    return 1;
  }
  std::printf("all %d theme derivation checks passed\n", g_checks);
  return 0;
}
