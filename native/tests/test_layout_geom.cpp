// Verifies fence geometry survives load-heal (market: Fences keeps user sizes)
// and display-adaptivity helpers behave across work-area sizes.
#include "display_geom.h"
#include "layout.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

int g_fails = 0;

void Expect(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_fails;
  } else {
    std::printf("OK: %s\n", msg);
  }
}

std::vector<FenceLayout> UserResizedSystemRow() {
  std::vector<FenceLayout> fences;
  FenceLayout common;
  common.id = "system_common";
  common.title = L"常用";
  common.page = 0;
  common.x = 14;
  common.y = 0;
  common.w = 1631;
  common.h = 573;
  FencePageGeometry cg;
  cg.x = 14;
  cg.y = 0;
  cg.w = 1631;
  cg.h = 573;
  common.page_geometries[0] = cg;
  fences.push_back(common);

  FenceLayout side;
  side.id = "system_software_side";
  side.title = L"其他";
  side.page = 0;
  side.x = 1645;
  side.y = 0;
  side.w = 275;
  side.h = 573;
  FencePageGeometry sg;
  sg.x = 1645;
  sg.y = 0;
  sg.w = 275;
  sg.h = 573;
  side.page_geometries[0] = sg;
  fences.push_back(side);
  return fences;
}

}  // namespace

int main() {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  // 1) Automatic heal must NOT reset intentional narrow/wide user sizes.
  {
    const RECT work = PrimaryWorkArea();
    const int ww = (std::max)(1, static_cast<int>(work.right - work.left));
    const int wh = (std::max)(1, static_cast<int>(work.bottom - work.top));
    auto fences = UserResizedSystemRow();
    // 适配无头 CI runner（如 1024x768）：在窄屏上按工作区比例缩放自定义宽高，
    // 避免触发正常的 ClampRectToWorkArea 越界裁切而误判。
    int exp_cw = 1631;
    int exp_sw = 275;
    int exp_h = 573;
    if (ww < 1920 || wh < 600) {
      exp_h = (std::max)(kFenceMinH, (std::min)(exp_h, wh * 60 / 100));
      exp_sw = (std::max)(kFenceMinW, ww * 20 / 100);
      exp_cw = (std::max)(kFenceMinW, ww - exp_sw - 32);
      fences[0].x = work.left + 8;
      fences[0].y = work.top;
      fences[0].w = exp_cw;
      fences[0].h = exp_h;
      fences[0].page_geometries[0] = {fences[0].x, fences[0].y, exp_cw, exp_h};
      fences[1].x = fences[0].x + exp_cw + 8;
      fences[1].y = work.top;
      fences[1].w = exp_sw;
      fences[1].h = exp_h;
      fences[1].page_geometries[0] = {fences[1].x, fences[1].y, exp_sw, exp_h};
    }
    HealFenceLayouts(&fences);
    Expect(fences[0].w == exp_cw && fences[0].h == exp_h,
           "heal keeps custom common size");
    Expect(fences[1].w == exp_sw && fences[1].h == exp_h,
           "heal keeps custom side size");
  }

  // 2) Divergent page_geometries (user intent) promote over stale top-level.
  {
    auto fences = UserResizedSystemRow();
    fences[0].x = 0;
    fences[0].w = 1280;
    fences[1].x = 1284;
    fences[1].w = 636;
    PromoteHomePageGeometries(&fences);
    Expect(fences[0].w == 1631 && fences[0].x == 14,
           "promote restores common from page_geometries");
    Expect(fences[1].w == 275 && fences[1].x == 1645,
           "promote restores side from page_geometries");
  }

  // 3) Explicit proportion restore still available for "修复布局".
  {
    auto fences = UserResizedSystemRow();
    // Far from ~6:1 (常用 swallowed the row) — must trigger restore.
    fences[0].w = 1800;
    fences[0].page_geometries[0].w = 1800;
    fences[1].w = 80;
    fences[1].x = 1820;
    fences[1].page_geometries[0].w = 80;
    fences[1].page_geometries[0].x = 1820;
    const int n = RestoreSystemFenceProportions(&fences);
    Expect(n > 0, "explicit restore detects skewed row");
    Expect(fences[0].w != 1800 || fences[1].w != 80,
           "explicit restore changes skewed sizes");
  }

  // 4) Cross-display absolute page_geometries must not stomp donor top-level.
  {
    auto fences = UserResizedSystemRow();
    fences[0].x = 40;
    fences[0].y = 40;
    fences[0].w = 400;
    fences[0].h = 300;
    fences[0].page_geometries[0].w = 8000;  // larger than any work area
    fences[0].page_geometries[0].h = 5000;
    PromoteHomePageGeometries(&fences);
    Expect(fences[0].w == 400 && fences[0].h == 300,
           "promote skips oversized page_geometries");
  }

  // 5) Runaway / taller-than-work height is healed automatically.
  {
    auto fences = UserResizedSystemRow();
    fences[0].h = 9000;
    fences[0].page_geometries[0].h = 9000;
    fences[1].h = 9000;
    fences[1].page_geometries[0].h = 9000;
    HealFenceLayouts(&fences);
    Expect(fences[0].h < 2000 && fences[1].h < 2000,
           "heal shrinks runaway fullscreen heights");
  }

  // 6) Intentional tall fence (~80% work) must NOT be auto-shrunk.
  {
    const RECT work = PrimaryWorkArea();
    const int wh = (std::max)(1, static_cast<int>(work.bottom - work.top));
    auto fences = UserResizedSystemRow();
    const int tall = wh * 80 / 100;
    fences[0].h = tall;
    fences[0].page_geometries[0].h = tall;
    fences[0].w = (std::min)(fences[0].w,
                              static_cast<int>(work.right - work.left) - 40);
    fences[0].page_geometries[0].w = fences[0].w;
    HealFenceLayouts(&fences);
    Expect(fences[0].h >= tall - 8 && fences[0].h <= tall + 8,
           "heal keeps intentional ~80% height");
  }

  // 7) DefaultLayouts: work row ~6:1 + content_min; docs fills work area.
  {
    const auto defaults = DefaultLayouts();
    Expect(defaults.size() >= 3, "DefaultLayouts has work+docs fences");
    const RECT work = PrimaryWorkArea();
    const int ww = (std::max)(1, static_cast<int>(work.right - work.left));
    const int wh = (std::max)(1, static_cast<int>(work.bottom - work.top));
    const int content_min = MinFenceHeightForIconRows(2);
    const FenceLayout* common = nullptr;
    const FenceLayout* side = nullptr;
    const FenceLayout* docs = nullptr;
    for (const auto& f : defaults) {
      if (f.id == "system_common") {
        common = &f;
      } else if (f.id == "system_software_side") {
        side = &f;
      } else if (f.id == "system_docs") {
        docs = &f;
      }
    }
    Expect(common && side && docs, "system fences present");
    if (common && side) {
      Expect(common->h >= content_min || common->h >= wh / 2,
             "common height meets content_min or half-work");
      Expect(common->h <= wh / 2 + 2, "work fences capped at half work");
      Expect(side->h <= wh / 2 + 2, "side fence capped at half work");
      // Balanced width (common >= side, both fitting work row).
      Expect(common->w >= side->w, "work row common >= side");
      Expect(common->w + side->w <= ww + 8, "work row fits work width");
    }
    if (docs) {
      Expect(docs->w * 100 >= ww * 95, "docs fills work width");
      Expect(docs->h * 100 >= wh * 95, "docs fills work height");
    }
  }

  // 8) FingerprintIsTransient: portrait / 1280-wide must NOT kill profiles.
  {
    Expect(!FingerprintIsTransient("0,0,1080x1920@150x260mm@1"),
           "portrait secondary is not transient");
    Expect(!FingerprintIsTransient("0,0,1280x800@277x156mm@1"),
           "1280-wide laptop is not transient");
    Expect(FingerprintIsTransient("0,0,800x800@100x100mm@1"),
           "tiny square panel is transient");
    Expect(FingerprintIsTransient("0,0,1920x200@520x50mm@1"),
           "hotplug stub short height is transient");
  }

  // 9) Dialog scaling grows with DPI and clamps to work.
  {
    const RECT work = PrimaryWorkArea();
    POINT mid{(work.left + work.right) / 2, (work.top + work.bottom) / 2};
    int w = 440;
    int h = 260;
    ScaleDialogSizeForPoint(mid, &w, &h);
    Expect(w >= 200 && h >= 120, "scaled dialog has sane mins");
    Expect(w <= (work.right - work.left) && h <= (work.bottom - work.top),
           "scaled dialog fits work area");
    Expect(ScalePxForDpi(100, 96) == 100, "ScalePxForDpi identity @96");
    Expect(ScalePxForDpi(100, 144) == 150, "ScalePxForDpi 150%");
  }

  // 10) Shared fence min constants are coherent.
  {
    Expect(kFenceMinW == 160 && kFenceMinH == 120, "fence min constants");
    Expect(kFenceExpandedFloor >= kFenceMinH, "expanded floor >= min h");
    Expect(kFenceDefaultW >= kFenceMinW && kFenceDefaultH >= kFenceMinH,
           "defaults above mins");
  }

  // 11) FitContainBottomCenter: aspect preserved, centred, bottom-aligned.
  {
    auto rect_eq = [](const RECT& r, int l, int t, int rr, int b) {
      return r.left == l && r.top == t && r.right == rr && r.bottom == b;
    };
    // Wide source into a narrow box: width-limited, letterbox top/bottom.
    Expect(rect_eq(FitContainBottomCenter(400, 200, 100, 200), 0, 150, 100, 200),
           "fit wide->narrow keeps aspect, bottom-aligned");
    // Narrow source into a wide box: height-limited, centred horizontally.
    Expect(rect_eq(FitContainBottomCenter(100, 400, 400, 100), 187, 0, 212, 100),
           "fit narrow->wide keeps aspect, centred");
    // Same aspect: fills the box exactly (up or down).
    Expect(rect_eq(FitContainBottomCenter(200, 100, 100, 50), 0, 0, 100, 50),
           "fit equal aspect fills box");
    Expect(rect_eq(FitContainBottomCenter(200, 100, 400, 200), 0, 0, 400, 200),
           "fit equal aspect upscales to fill");
    // Odd remainder: lround on the free dimension, still bottom-aligned.
    Expect(rect_eq(FitContainBottomCenter(223, 401, 100, 220), 0, 40, 100, 220),
           "fit hoodie-wait canvas 223x401 into 100x220");
    // 1px extremes clamp to 1, never 0 or past the box.
    Expect(rect_eq(FitContainBottomCenter(1, 1000, 10, 10), 4, 0, 5, 10),
           "fit 1px-wide source");
    Expect(rect_eq(FitContainBottomCenter(1000, 1, 10, 10), 0, 9, 10, 10),
           "fit 1px-tall source");
    Expect(rect_eq(FitContainBottomCenter(400, 200, 1, 1), 0, 0, 1, 1),
           "fit into 1x1 box");
    // allow_upscale=false: a fitting source keeps its own size...
    Expect(rect_eq(FitContainBottomCenter(100, 110, 200, 220, false), 50, 110,
                   150, 220),
           "fit no-upscale keeps own size, letterboxed");
    // ...but an overflowing one still shrinks to fit, aspect intact.
    Expect(rect_eq(FitContainBottomCenter(400, 200, 100, 200, false), 0, 150,
                   100, 200),
           "fit no-upscale still shrinks overflow");
    // Degenerate inputs yield an empty rect.
    Expect(rect_eq(FitContainBottomCenter(0, 100, 100, 100), 0, 0, 0, 0),
           "fit zero source is empty");
    Expect(rect_eq(FitContainBottomCenter(100, 100, 0, 100), 0, 0, 0, 0),
           "fit zero box is empty");
  }

  // 12) AUDIT4 display batch: A3 fingerprint, A1 rescue clamp + no
  // write-back, A2 per-DPI grid scaling.
  {
    const std::string fp = DisplayFingerprint();
    Expect(fp.find('~') != std::string::npos,
           "A3 fingerprint carries work area");
    Expect(fp.find('P') != std::string::npos,
           "A3 fingerprint marks primary");
    Expect(!FingerprintIsTransient(fp), "A3 fingerprint not transient");

    // Far off any existing monitor: rescue-clamped into a work area.
    bool changed = false;
    const RECT seat = ClampRectToExistingWorkAreas(
        RECT{100000, 100000, 100800, 100600}, &changed);
    const RECT work = PrimaryWorkArea();
    Expect(changed && seat.left >= work.left - 4000 &&
               seat.right <= work.right + 4000 &&
               seat.bottom - seat.top == 600,
           "A1 off-topology rect rescue-clamped, size kept");

    // Sync must not overwrite a stored seat on a removed monitor with the
    // clamped top-level rect (original returns with the monitor).
    FenceLayout f;
    f.x = work.left + 40;
    f.y = work.top + 40;
    f.w = 400;
    f.h = 300;
    FencePageGeometry off;
    off.x = 100000;
    off.y = 100000;
    off.w = 800;
    off.h = 600;
    f.page_geometries[1] = off;
    SyncPageGeometryFromTopLevel(&f, 1);
    Expect(f.page_geometries[1].x == 100000 &&
               f.page_geometries[1].h == 600,
           "A1 sync preserves unplugged page seat");
    // On-screen stored seat still syncs normally.
    FencePageGeometry on;
    on.x = work.left + 10;
    on.y = work.top + 10;
    on.w = 320;
    on.h = 240;
    f.page_geometries[2] = on;
    SyncPageGeometryFromTopLevel(&f, 2);
    Expect(f.page_geometries[2].x == f.x && f.page_geometries[2].w == f.w,
           "A1 sync still updates on-screen page seat");

    // Heal must not cap a tall seat belonging to an unplugged monitor.
    auto fences = UserResizedSystemRow();
    fences[0].page_geometries[1] = off;
    fences[0].page_geometries[1].h = 5000;
    HealFenceLayouts(&fences);
    Expect(fences[0].page_geometries[1].h == 5000,
           "A1 heal preserves unplugged page height");

    // A2: metrics measured at 96 DPI double at 192, identity at source.
    IconGridMetrics m;
    m.cell_w = 116;
    m.cell_h = 120;
    m.icon_size = 48;
    m.source_dpi = 96;
    const IconGridMetrics scaled = ScaleIconGridMetricsForDpi(m, 192);
    Expect(scaled.cell_w == 232 && scaled.icon_size == 96 &&
               scaled.source_dpi == 192,
           "A2 grid metrics scale to fence DPI");
    Expect(ScaleIconGridMetricsForDpi(m, 96).cell_w == 116,
           "A2 grid metrics identity at source DPI");
    const IconGridMetrics queried = QueryIconGridMetrics();
    Expect(queried.source_dpi > 0, "A2 queried metrics carry source DPI");
  }

  if (g_fails) {
    std::fprintf(stderr, "%d assertion(s) failed\n", g_fails);
    return 1;
  }
  std::printf("all layout geom tests passed\n");
  return 0;
}
