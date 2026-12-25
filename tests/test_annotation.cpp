#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <d2d1.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "snappin/annotation_api.h"
#include "snappin/common.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL [line %d]: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

uint8_t PixelA(const snappin::BgraImage& img, int32_t x, int32_t y) {
    return img.ConstRowPtr(y)[x * 4 + 3];
}

snappin::ColorRgba PixelBgra(const snappin::BgraImage& img, int32_t x, int32_t y) {
    const uint8_t* p = img.ConstRowPtr(y) + x * 4;
    return snappin::ColorRgba{p[2], p[1], p[0], p[3]};
}

snappin::BgraImage MakeCheckerboard(int32_t w, int32_t h, int32_t cell = 2) {
    snappin::BgraImage img;
    img.Allocate(w, h);
    for (int32_t y = 0; y < h; ++y) {
        uint8_t* row = img.RowPtr(y);
        for (int32_t x = 0; x < w; ++x) {
            const bool dark = (((x / cell) + (y / cell)) % 2) == 0;
            const uint8_t v = dark ? 30 : 225;
            row[x * 4 + 0] = v;
            row[x * 4 + 1] = v;
            row[x * 4 + 2] = v;
            row[x * 4 + 3] = 255;
        }
    }
    return img;
}

snappin::BgraImage MakeSolidImage(int32_t w, int32_t h, uint8_t b, uint8_t g, uint8_t r, uint8_t a = 255) {
    snappin::BgraImage img;
    img.Allocate(w, h);
    img.Fill(b, g, r, a);
    return img;
}

double MeanAbsDiffInRect(const snappin::BgraImage& a, const snappin::BgraImage& b, const snappin::RectI& rect) {
    double sum = 0.0;
    uint64_t count = 0;
    for (int32_t y = rect.top; y < rect.bottom; ++y) {
        const uint8_t* ra = a.ConstRowPtr(y);
        const uint8_t* rb = b.ConstRowPtr(y);
        for (int32_t x = rect.left; x < rect.right; ++x) {
            sum += std::abs(static_cast<int>(ra[x * 4 + 0]) - static_cast<int>(rb[x * 4 + 0]));
            sum += std::abs(static_cast<int>(ra[x * 4 + 1]) - static_cast<int>(rb[x * 4 + 1]));
            sum += std::abs(static_cast<int>(ra[x * 4 + 2]) - static_cast<int>(rb[x * 4 + 2]));
            count += 3;
        }
    }
    return count > 0 ? (sum / static_cast<double>(count)) : 0.0;
}

double MeanAdjacentDiffInRect(const snappin::BgraImage& img, const snappin::RectI& rect) {
    double sum = 0.0;
    uint64_t count = 0;
    for (int32_t y = rect.top; y < rect.bottom; ++y) {
        const uint8_t* row = img.ConstRowPtr(y);
        for (int32_t x = rect.left; x + 1 < rect.right; ++x) {
            sum += std::abs(static_cast<int>(row[x * 4 + 2]) - static_cast<int>(row[(x + 1) * 4 + 2]));
            ++count;
        }
    }
    return count > 0 ? (sum / static_cast<double>(count)) : 0.0;
}

void TestUndoRedoAndNumbers() {
    snappin::AnnotationDocument doc;
    CHECK(doc.Count() == 0);
    CHECK(!doc.CanUndo());
    CHECK(!doc.CanRedo());
    CHECK(doc.NextNumber() == 1);

    snappin::AnnotationObject n1;
    n1.tool = snappin::AnnotationTool::Number;
    n1.points = {{40.0f, 40.0f}};
    const uint64_t id1 = doc.AddObject(n1);
    CHECK(id1 != 0);
    CHECK(doc.FindById(id1) != nullptr);
    CHECK(doc.FindById(id1)->number_value == 1);
    CHECK(doc.NextNumber() == 2);
    CHECK(doc.CanUndo());

    snappin::AnnotationObject n2;
    n2.tool = snappin::AnnotationTool::Number;
    n2.points = {{90.0f, 40.0f}};
    const uint64_t id2 = doc.AddObject(n2);
    CHECK(doc.FindById(id2)->number_value == 2);
    CHECK(doc.NextNumber() == 3);
    CHECK(doc.Count() == 2);

    CHECK(doc.Undo());
    CHECK(doc.Count() == 1);
    CHECK(doc.NextNumber() == 2);
    CHECK(doc.CanRedo());

    CHECK(doc.Redo());
    CHECK(doc.Count() == 2);
    CHECK(doc.NextNumber() == 3);
    CHECK(!doc.CanRedo());

    // Undo and add a new number -> should reuse 2 and clear redo stack.
    CHECK(doc.Undo());
    snappin::AnnotationObject n3;
    n3.tool = snappin::AnnotationTool::Number;
    n3.points = {{120.0f, 40.0f}};
    const uint64_t id3 = doc.AddObject(n3);
    CHECK(doc.FindById(id3)->number_value == 2);
    CHECK(doc.NextNumber() == 3);
    CHECK(!doc.CanRedo());

    // Explicit ResetNumberCounter.
    doc.ResetNumberCounter(10);
    CHECK(doc.NextNumber() == 10);

    // MoveObject with undo.
    CHECK(doc.MoveObject(id3, 15.0f, -10.0f, true));
    CHECK(std::abs(doc.FindById(id3)->points[0].x - 135.0f) < 0.01f);
    CHECK(std::abs(doc.FindById(id3)->points[0].y - 30.0f) < 0.01f);
    CHECK(doc.Undo());
    CHECK(std::abs(doc.FindById(id3)->points[0].x - 120.0f) < 0.01f);

    // Clear resets document cleanly.
    doc.Clear();
    CHECK(doc.Count() == 0);
    CHECK(!doc.CanUndo());
    CHECK(!doc.CanRedo());
    CHECK(doc.NextNumber() == 1);
    CHECK(doc.SelectedId() == 0);
}

void TestDuplicateInputIdReassignment() {
    snappin::AnnotationDocument preview_doc;
    snappin::AnnotationDocument doc;

    // Simulate drawing ellipse #1 via preview_doc -> committed with id==1.
    preview_doc.Clear();
    snappin::AnnotationObject e_preview;
    e_preview.tool = snappin::AnnotationTool::Ellipse;
    e_preview.stroke_width = 4.0f;
    e_preview.points = {{30.0f, 30.0f}, {130.0f, 110.0f}};
    const uint64_t ep_id = preview_doc.AddObject(e_preview);
    CHECK(ep_id == 1);
    const snappin::AnnotationObject ell_copy = *preview_doc.FindById(ep_id);
    const uint64_t id1 = doc.AddObject(ell_copy);

    // Simulate clearing preview_doc and drawing arrow #2 -> also has id==1.
    preview_doc.Clear();
    snappin::AnnotationObject a_preview;
    a_preview.tool = snappin::AnnotationTool::Arrow;
    a_preview.stroke_width = 4.0f;
    a_preview.points = {{180.0f, 50.0f}, {280.0f, 100.0f}};
    const uint64_t ap_id = preview_doc.AddObject(a_preview);
    CHECK(ap_id == 1);
    const snappin::AnnotationObject arr_copy = *preview_doc.FindById(ap_id);
    const uint64_t id2 = doc.AddObject(arr_copy);

    // Both objects must receive distinct IDs.
    CHECK(id1 != id2);
    CHECK(doc.HitTest({230.0f, 75.0f}, 8.0f) == static_cast<int64_t>(id2));

    doc.Select(id2);
    CHECK(doc.SelectedId() == id2);
    CHECK(!doc.FindById(id1)->selected);
    CHECK(doc.FindById(id2)->selected);

    // Moving id2 must move ONLY the arrow, leaving the ellipse untouched.
    CHECK(doc.MoveObject(id2, 40.0f, 30.0f, true));
    CHECK(std::abs(doc.FindById(id1)->points[0].x - 30.0f) < 0.01f);
    CHECK(std::abs(doc.FindById(id1)->points[0].y - 30.0f) < 0.01f);
    CHECK(std::abs(doc.FindById(id2)->points[0].x - 220.0f) < 0.01f);
    CHECK(std::abs(doc.FindById(id2)->points[0].y - 80.0f) < 0.01f);
}

void TestSelectHitTestMoveDelete() {
    snappin::AnnotationDocument doc;

    snappin::AnnotationObject rect;
    rect.tool = snappin::AnnotationTool::Rect;
    rect.stroke_width = 4.0f;
    rect.filled = false;
    rect.points = {{20.0f, 20.0f}, {120.0f, 100.0f}};
    const uint64_t rect_id = doc.AddObject(rect);

    // Unfilled rect: interior misses, edge hits.
    CHECK(doc.HitTest({70.0f, 60.0f}, 6.0f) == -1);
    CHECK(doc.HitTest({20.0f, 60.0f}, 6.0f) == static_cast<int64_t>(rect_id));
    CHECK(doc.HitTest({70.0f, 20.0f}, 6.0f) == static_cast<int64_t>(rect_id));

    snappin::AnnotationObject ell;
    ell.tool = snappin::AnnotationTool::Ellipse;
    ell.filled = true;
    ell.points = {{60.0f, 50.0f}, {160.0f, 130.0f}};
    const uint64_t ell_id = doc.AddObject(ell);

    snappin::AnnotationObject num;
    num.tool = snappin::AnnotationTool::Number;
    num.points = {{110.0f, 90.0f}};
    const uint64_t num_id = doc.AddObject(num);

    // Z-order: topmost object (Number) wins over filled Ellipse.
    CHECK(doc.HitTest({110.0f, 90.0f}, 6.0f) == static_cast<int64_t>(num_id));
    CHECK(doc.HitTest({75.0f, 90.0f}, 6.0f) == static_cast<int64_t>(ell_id));

    snappin::AnnotationObject txt;
    txt.tool = snappin::AnnotationTool::Text;
    txt.text = L"中文测试 Hello";
    txt.font_size = 20.0f;
    txt.points = {{200.0f, 30.0f}};
    const uint64_t txt_id = doc.AddObject(txt);
    CHECK(doc.HitTest({220.0f, 40.0f}, 4.0f) == static_cast<int64_t>(txt_id));

    // Select & move.
    doc.Select(rect_id);
    CHECK(doc.SelectedId() == rect_id);
    CHECK(doc.FindById(rect_id)->selected);
    CHECK(!doc.FindById(ell_id)->selected);

    CHECK(doc.MoveObject(rect_id, 50.0f, 100.0f, true));
    CHECK(doc.HitTest({20.0f, 60.0f}, 6.0f) == -1);
    CHECK(doc.HitTest({70.0f, 160.0f}, 6.0f) == static_cast<int64_t>(rect_id));

    // DeleteSelected & Undo.
    CHECK(doc.DeleteSelected());
    CHECK(doc.SelectedId() == 0);
    CHECK(doc.FindById(rect_id) == nullptr);
    CHECK(doc.Undo());
    CHECK(doc.FindById(rect_id) != nullptr);
    CHECK(doc.SelectedId() == rect_id);
    doc.ClearSelection();
    CHECK(doc.SelectedId() == 0);
}

void TestRenderAllTools() {
    const int32_t w = 480;
    const int32_t h = 360;
    snappin::BgraImage base = MakeSolidImage(w, h, 240, 240, 240, 255);
    snappin::D2DAnnotationRenderer renderer;
    snappin::AnnotationDocument doc;

    // Rect (unfilled)
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Rect;
        o.color = {239, 68, 68, 255};
        o.stroke_width = 4.0f;
        o.points = {{20.0f, 20.0f}, {120.0f, 80.0f}};
        doc.AddObject(o);
    }
    // Ellipse (filled)
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Ellipse;
        o.color = {34, 197, 94, 255};
        o.filled = true;
        o.stroke_width = 2.0f;
        o.points = {{140.0f, 20.0f}, {220.0f, 80.0f}};
        doc.AddObject(o);
    }
    // Arrow
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Arrow;
        o.color = {59, 130, 246, 255};
        o.stroke_width = 4.0f;
        o.points = {{240.0f, 25.0f}, {360.0f, 85.0f}};
        doc.AddObject(o);
    }
    // Line
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Line;
        o.color = {168, 85, 247, 255};
        o.stroke_width = 3.0f;
        o.points = {{20.0f, 110.0f}, {160.0f, 140.0f}};
        doc.AddObject(o);
    }
    // Pen (Bezier)
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Pen;
        o.color = {20, 20, 20, 255};
        o.stroke_width = 3.0f;
        o.points = {{180.0f, 110.0f}, {210.0f, 140.0f}, {245.0f, 105.0f}, {290.0f, 135.0f}};
        doc.AddObject(o);
    }
    // Highlighter
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Highlighter;
        o.color = {250, 204, 21, 255};
        o.stroke_width = 5.0f;
        o.points = {{20.0f, 175.0f}, {160.0f, 175.0f}, {260.0f, 175.0f}};
        doc.AddObject(o);
    }
    // Number
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Number;
        o.color = {239, 68, 68, 255};
        o.stroke_width = 3.0f;
        o.points = {{390.0f, 130.0f}};
        doc.AddObject(o);
    }
    // Text (Chinese + ASCII)
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Text;
        o.color = {17, 24, 39, 255};
        o.font_size = 24.0f;
        o.text = L"SnapPin 标注测试 123";
        o.points = {{20.0f, 220.0f}};
        doc.AddObject(o);
    }

    snappin::BgraImage out;
    CHECK(renderer.RenderToImage(base, doc, out));
    CHECK(out.width == w && out.height == h);
    CHECK(MeanAbsDiffInRect(base, out, {0, 0, w, h}) > 2.0);
    // Verify Chinese text area has dark pixels painted.
    CHECK(MeanAbsDiffInRect(base, out, {20, 220, 280, 260}) > 5.0);
    // Verify Number badge center is painted red-ish.
    const auto badge_px = PixelBgra(out, 390, 130);
    CHECK(badge_px.a == 255);
    CHECK(badge_px.r > 180);

    // Test Mosaic & Blur on a high-frequency checkerboard.
    snappin::BgraImage checker = MakeCheckerboard(320, 200, 2);
    snappin::AnnotationDocument fx_doc;
    {
        snappin::AnnotationObject m;
        m.tool = snappin::AnnotationTool::Mosaic;
        m.effect_strength = 12;
        m.points = {{20.0f, 20.0f}, {140.0f, 120.0f}};
        fx_doc.AddObject(m);
    }
    {
        snappin::AnnotationObject b;
        b.tool = snappin::AnnotationTool::Blur;
        b.effect_strength = 6;
        b.points = {{180.0f, 20.0f}, {300.0f, 120.0f}};
        fx_doc.AddObject(b);
    }
    // Brush-mode Mosaic polyline.
    {
        snappin::AnnotationObject mb;
        mb.tool = snappin::AnnotationTool::Mosaic;
        mb.effect_strength = 10;
        mb.stroke_width = 6.0f;
        mb.points = {{40.0f, 160.0f}, {90.0f, 160.0f}, {140.0f, 165.0f}};
        fx_doc.AddObject(mb);
    }

    snappin::BgraImage fx_out;
    CHECK(renderer.RenderToImage(checker, fx_doc, fx_out));
    const double orig_grad = MeanAdjacentDiffInRect(checker, {190, 30, 290, 110});
    const double blur_grad = MeanAdjacentDiffInRect(fx_out, {190, 30, 290, 110});
    const double mosaic_grad = MeanAdjacentDiffInRect(fx_out, {30, 30, 130, 110});
    CHECK(orig_grad > 50.0);
    CHECK(blur_grad < orig_grad * 0.25);
    CHECK(mosaic_grad < orig_grad * 0.25);
    // Untouched corner outside effect regions remains identical.
    CHECK(MeanAbsDiffInRect(checker, fx_out, {0, 0, 15, 15}) < 0.5);

    // Test Eraser restores original base image pixels over a filled rect.
    snappin::AnnotationDocument erase_doc;
    {
        snappin::AnnotationObject r;
        r.tool = snappin::AnnotationTool::Rect;
        r.color = {255, 0, 0, 255};
        r.filled = true;
        r.stroke_width = 0.0f;
        r.points = {{20.0f, 20.0f}, {120.0f, 120.0f}};
        erase_doc.AddObject(r);
    }
    {
        snappin::AnnotationObject e;
        e.tool = snappin::AnnotationTool::Eraser;
        e.stroke_width = 12.0f;
        e.points = {{70.0f, 30.0f}, {70.0f, 110.0f}};
        erase_doc.AddObject(e);
    }
    snappin::BgraImage erase_out;
    CHECK(renderer.RenderToImage(base, erase_doc, erase_out));
    const auto restored = PixelBgra(erase_out, 70, 70);
    const auto untouched_red = PixelBgra(erase_out, 30, 30);
    CHECK(restored.r > 230 && restored.g > 230 && restored.b > 230);
    CHECK(untouched_red.r > 230 && untouched_red.g < 20 && untouched_red.b < 20);
}

void TestRoundedCornersAndFreeformClip() {
    const int32_t w = 200;
    const int32_t h = 160;
    snappin::BgraImage src = MakeSolidImage(w, h, 200, 100, 50, 255);

    snappin::BgraImage rounded;
    CHECK(snappin::ImageBeautifier::ApplyRoundedCorners(src, 24.0f, rounded));
    CHECK(rounded.width == w && rounded.height == h);
    CHECK(PixelA(rounded, 0, 0) == 0);
    CHECK(PixelA(rounded, w - 1, 0) == 0);
    CHECK(PixelA(rounded, 0, h - 1) == 0);
    CHECK(PixelA(rounded, w - 1, h - 1) == 0);
    CHECK(PixelA(rounded, w / 2, h / 2) == 255);
    CHECK(rounded.HasTransparency());

    // Confirm PER_PRIMITIVE anti-aliasing produces intermediate alpha pixels along the rounded arc.
    int aa_pixels = 0;
    for (int32_t y = 0; y < 28; ++y) {
        for (int32_t x = 0; x < 28; ++x) {
            const uint8_t a = PixelA(rounded, x, y);
            if (a > 0 && a < 255) {
                ++aa_pixels;
            }
        }
    }
    CHECK(aa_pixels > 0);

    // Freeform polygon clip (diamond).
    const std::vector<snappin::PointF> diamond = {
        {100.0f, 10.0f},
        {190.0f, 80.0f},
        {100.0f, 150.0f},
        {10.0f, 80.0f}
    };
    snappin::BgraImage clipped;
    CHECK(snappin::ImageBeautifier::ApplyFreeformClip(src, diamond, clipped));
    CHECK(PixelA(clipped, 0, 0) == 0);
    CHECK(PixelA(clipped, w - 1, 0) == 0);
    CHECK(PixelA(clipped, 0, h - 1) == 0);
    CHECK(PixelA(clipped, w - 1, h - 1) == 0);
    CHECK(PixelA(clipped, w / 2, h / 2) == 255);

    // Renderer corner_radius clipping.
    snappin::D2DAnnotationRenderer renderer;
    snappin::AnnotationDocument doc;
    snappin::BgraImage render_rounded;
    CHECK(renderer.RenderToImage(src, doc, render_rounded, nullptr, 20.0f));
    CHECK(PixelA(render_rounded, 0, 0) == 0);
    CHECK(PixelA(render_rounded, w - 1, 0) == 0);
    CHECK(PixelA(render_rounded, 0, h - 1) == 0);
    CHECK(PixelA(render_rounded, w - 1, h - 1) == 0);
    CHECK(PixelA(render_rounded, w / 2, h / 2) == 255);
}

void TestCardBeautify() {
    const int32_t w = 160;
    const int32_t h = 120;
    const int32_t pad = 32;
    snappin::BgraImage src = MakeSolidImage(w, h, 245, 245, 245, 255);

    // 1. Solid background.
    {
        snappin::BeautifyOptions opts;
        opts.enabled = true;
        opts.padding = pad;
        opts.transparent_background = false;
        opts.use_gradient = false;
        opts.bg_color_start = {20, 80, 180, 255};
        opts.rounded_corners = true;
        opts.corner_radius = 16.0f;
        opts.shadow_enabled = true;
        opts.shadow_blur = 16.0f;

        snappin::BgraImage out;
        CHECK(snappin::ImageBeautifier::ApplyBeautify(src, opts, out));
        CHECK(out.width == w + pad * 2);
        CHECK(out.height == h + pad * 2);
        const auto c = PixelBgra(out, 0, 0);
        CHECK(c.a == 255);
        CHECK(std::abs(static_cast<int>(c.r) - 20) <= 2);
        CHECK(std::abs(static_cast<int>(c.g) - 80) <= 2);
        CHECK(std::abs(static_cast<int>(c.b) - 180) <= 2);
        CHECK(PixelA(out, out.width / 2, out.height / 2) == 255);
    }

    // 2. Gradient background.
    {
        snappin::BeautifyOptions opts;
        opts.enabled = true;
        opts.padding = pad;
        opts.transparent_background = false;
        opts.use_gradient = true;
        opts.bg_color_start = {255, 0, 0, 255};
        opts.bg_color_end = {0, 0, 255, 255};
        opts.gradient_angle_deg = 0.0f;
        opts.shadow_enabled = false;

        snappin::BgraImage out;
        CHECK(snappin::ImageBeautifier::ApplyBeautify(src, opts, out));
        CHECK(out.width == w + pad * 2);
        CHECK(out.height == h + pad * 2);
        const auto left = PixelBgra(out, 2, out.height / 2);
        const auto right = PixelBgra(out, out.width - 3, out.height / 2);
        CHECK(left.a == 255 && right.a == 255);
        CHECK(left.r > right.r + 100);
        CHECK(right.b > left.b + 100);
    }

    // 3. Transparent background + rounded inner image + soft shadow alpha transition.
    {
        snappin::BeautifyOptions opts;
        opts.enabled = true;
        opts.padding = pad;
        opts.transparent_background = true;
        opts.rounded_corners = true;
        opts.corner_radius = 18.0f;
        opts.shadow_enabled = true;
        opts.shadow_blur = 16.0f;
        opts.shadow_offset_x = 0.0f;
        opts.shadow_offset_y = 6.0f;
        opts.shadow_color = {0, 0, 0, 140};

        snappin::BgraImage out;
        CHECK(snappin::ImageBeautifier::ApplyBeautify(src, opts, out));
        CHECK(out.width == w + pad * 2);
        CHECK(out.height == h + pad * 2);
        CHECK(PixelA(out, 0, 0) == 0);
        CHECK(PixelA(out, out.width / 2, out.height / 2) == 255);
        // Inner image corner pixel (pad, pad) should be transparent due to rounded clip + soft shadow.
        CHECK(PixelA(out, pad, pad) < 120);
        // Shadow transition directly below inner image bottom edge.
        const int32_t cx = out.width / 2;
        const int32_t below_near = pad + h + 2;
        const int32_t below_mid = pad + h + 12;
        const int32_t below_far = out.height - 1;
        const uint8_t a_near = PixelA(out, cx, below_near);
        const uint8_t a_mid = PixelA(out, cx, below_mid);
        const uint8_t a_far = PixelA(out, cx, below_far);
        CHECK(a_near > 0 && a_near < 255);
        CHECK(a_near >= a_mid);
        CHECK(a_mid >= a_far);
    }
}

void TestRenderToForeignFactoryTarget() {
    using Microsoft::WRL::ComPtr;
    const int32_t w = 480;
    const int32_t h = 240;

    // Deliberately create an independent ID2D1Factory (different from D2DAnnotationRenderer's private factory)
    // to verify RenderToTarget never triggers D2DERR_WRONG_FACTORY.
    ComPtr<ID2D1Factory> foreign_factory;
    CHECK(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, foreign_factory.GetAddressOf())));
    ComPtr<IWICImagingFactory> wic;
    CHECK(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf()))));
    ComPtr<IWICBitmap> bmp;
    CHECK(SUCCEEDED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, bmp.GetAddressOf())));

    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1RenderTarget> rt;
    CHECK(SUCCEEDED(foreign_factory->CreateWicBitmapRenderTarget(bmp.Get(), props, rt.GetAddressOf())));

    snappin::AnnotationDocument doc;
    // Rect (selected, tests dashed stroke style on foreign factory too)
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Rect;
        o.color = {239, 68, 68, 255};
        o.stroke_width = 4.0f;
        o.points = {{20.0f, 20.0f}, {100.0f, 80.0f}};
        doc.Select(doc.AddObject(o));
    }
    // Ellipse
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Ellipse;
        o.color = {34, 197, 94, 255};
        o.stroke_width = 4.0f;
        o.points = {{120.0f, 20.0f}, {200.0f, 80.0f}};
        doc.AddObject(o);
    }
    // Arrow
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Arrow;
        o.color = {59, 130, 246, 255};
        o.stroke_width = 5.0f;
        o.points = {{220.0f, 70.0f}, {320.0f, 30.0f}};
        doc.AddObject(o);
    }
    // Line
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Line;
        o.color = {168, 85, 247, 255};
        o.stroke_width = 4.0f;
        o.points = {{340.0f, 25.0f}, {440.0f, 75.0f}};
        doc.AddObject(o);
    }
    // Pen
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Pen;
        o.color = {255, 128, 0, 255};
        o.stroke_width = 4.0f;
        o.points = {{20.0f, 130.0f}, {60.0f, 160.0f}, {100.0f, 120.0f}};
        doc.AddObject(o);
    }
    // Highlighter
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Highlighter;
        o.color = {250, 204, 21, 255};
        o.stroke_width = 5.0f;
        o.points = {{130.0f, 140.0f}, {220.0f, 140.0f}};
        doc.AddObject(o);
    }
    // Number
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Number;
        o.color = {239, 68, 68, 255};
        o.stroke_width = 3.0f;
        o.points = {{270.0f, 140.0f}};
        doc.AddObject(o);
    }
    // Text
    {
        snappin::AnnotationObject o;
        o.tool = snappin::AnnotationTool::Text;
        o.color = {17, 24, 39, 255};
        o.font_size = 24.0f;
        o.text = L"跨工厂渲染测试";
        o.points = {{310.0f, 125.0f}};
        doc.AddObject(o);
    }

    snappin::BgraImage white_bg = MakeSolidImage(w, h, 255, 255, 255, 255);
    snappin::D2DAnnotationRenderer renderer;
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
    CHECK(renderer.RenderToTarget(rt.Get(), doc, 0.0f, 0.0f, 1.0f, &white_bg));
    const HRESULT end_hr = rt->EndDraw();
    CHECK(SUCCEEDED(end_hr));

    snappin::BgraImage out;
    out.Allocate(w, h);
    CHECK(SUCCEEDED(bmp->CopyPixels(nullptr, static_cast<UINT>(out.stride), static_cast<UINT>(out.pixels.size()), out.pixels.data())));

    CHECK(MeanAbsDiffInRect(white_bg, out, {15, 15, 105, 85}) > 3.0);   // Rect + selection
    CHECK(MeanAbsDiffInRect(white_bg, out, {115, 15, 205, 85}) > 3.0);  // Ellipse
    CHECK(MeanAbsDiffInRect(white_bg, out, {215, 20, 325, 80}) > 3.0);  // Arrow
    CHECK(MeanAbsDiffInRect(white_bg, out, {335, 20, 445, 80}) > 3.0);  // Line
    CHECK(MeanAbsDiffInRect(white_bg, out, {15, 115, 105, 165}) > 2.0); // Pen
    CHECK(MeanAbsDiffInRect(white_bg, out, {125, 125, 225, 155}) > 3.0);// Highlighter
    CHECK(MeanAbsDiffInRect(white_bg, out, {255, 125, 285, 155}) > 15.0);// Number
    CHECK(MeanAbsDiffInRect(white_bg, out, {305, 120, 475, 165}) > 3.0);// Text
}

} // namespace

int main() {
    snappin::ComInitGuard com_guard(COINIT_APARTMENTTHREADED);
    TestUndoRedoAndNumbers();
    TestDuplicateInputIdReassignment();
    TestSelectHitTestMoveDelete();
    TestRenderAllTools();
    TestRoundedCornersAndFreeformClip();
    TestCardBeautify();
    TestRenderToForeignFactoryTarget();

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED with %d error(s).\n", g_failures);
        return 1;
    }
    std::printf("PASS\n");
    return 0;
}
