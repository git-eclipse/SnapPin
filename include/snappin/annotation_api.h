#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "snappin/types.h"

struct ID2D1RenderTarget;

namespace snappin {

// 12 built-in annotation tools.
enum class AnnotationTool {
    Select = 0,
    Rect,
    Ellipse,
    Arrow,
    Line,
    Pen,
    Highlighter,
    Number,
    Text,
    Mosaic,
    Blur,
    Eraser
};

struct AnnotationObject {
    uint64_t id = 0;
    AnnotationTool tool = AnnotationTool::Rect;
    ColorRgba color{239, 68, 68, 255};
    float stroke_width = 3.0f;
    bool filled = false;
    // Interpretation:
    // - Rect/Ellipse/Arrow/Line/Mosaic/Blur: 2 points (start, end) or stroke polyline
    // - Pen/Highlighter/Eraser: polyline (>= 1 point)
    // - Number/Text: 1 anchor point
    std::vector<PointF> points;
    std::wstring text;
    float font_size = 18.0f;
    int32_t number_value = 0;
    int32_t effect_strength = 10; // block size for Mosaic, radius for Blur
    float opacity = 1.0f;
    bool selected = false;
};

class AnnotationDocument {
public:
    uint64_t AddObject(AnnotationObject obj);
    bool UpdateObject(uint64_t id, const AnnotationObject& updated, bool record_undo = false);
    bool RemoveObject(uint64_t id);
    void Clear();

    void PushUndoSnapshot();
    bool Undo();
    bool Redo();
    bool CanUndo() const;
    bool CanRedo() const;

    size_t Count() const;
    const std::vector<AnnotationObject>& Objects() const;
    std::vector<AnnotationObject>& MutableObjects();
    AnnotationObject* FindById(uint64_t id);
    const AnnotationObject* FindById(uint64_t id) const;

    int64_t HitTest(PointF pt, float tolerance = 6.0f) const;
    void Select(uint64_t id);
    void ClearSelection();
    uint64_t SelectedId() const;
    bool MoveObject(uint64_t id, float dx, float dy, bool record_undo = false);
    bool DeleteSelected();

    int32_t NextNumber() const;
    void ResetNumberCounter(int32_t start = 1);

private:
    struct Snapshot {
        std::vector<AnnotationObject> objects;
        int32_t next_number = 1;
        uint64_t selected_id = 0;
    };

    Snapshot CaptureSnapshot() const;
    void RestoreSnapshot(const Snapshot& snap);

    std::vector<AnnotationObject> objects_;
    std::vector<Snapshot> undo_stack_;
    std::vector<Snapshot> redo_stack_;
    uint64_t next_id_ = 1;
    int32_t next_number_ = 1;
    uint64_t selected_id_ = 0;
};

// Renders base image + annotations via Direct2D/WIC (GUID_WICPixelFormat32bppPBGRA).
class D2DAnnotationRenderer {
public:
    D2DAnnotationRenderer();
    ~D2DAnnotationRenderer();

    D2DAnnotationRenderer(const D2DAnnotationRenderer&) = delete;
    D2DAnnotationRenderer& operator=(const D2DAnnotationRenderer&) = delete;

    // Offscreen render into a 32bpp PBGRA BgraImage.
    // Optional freeform polygon clip or rounded-corner clip uses PushLayer + PER_PRIMITIVE AA.
    bool RenderToImage(
        const BgraImage& base_image,
        const AnnotationDocument& doc,
        BgraImage& out_image,
        const std::vector<PointF>* freeform_clip = nullptr,
        float corner_radius = 0.0f) const;

    // Live render into an existing Direct2D render target (overlay / pin editor).
    bool RenderToTarget(
        ID2D1RenderTarget* target,
        const AnnotationDocument& doc,
        float offset_x = 0.0f,
        float offset_y = 0.0f,
        float scale = 1.0f,
        const BgraImage* base_image = nullptr) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// CRITICAL: Rounded-corner transparent PNG clipping MUST use
// ID2D1RoundedRectangleGeometry + PushLayer with D2D1_ANTIALIAS_MODE_PER_PRIMITIVE
// targeting GUID_WICPixelFormat32bppPBGRA. Card beautify uses CLSID_D2D1Shadow.
class ImageBeautifier {
public:
    static bool ApplyRoundedCorners(const BgraImage& src, float radius, BgraImage& out_img);
    static bool ApplyFreeformClip(const BgraImage& src, const std::vector<PointF>& polygon, BgraImage& out_img);
    static bool ApplyBeautify(const BgraImage& src, const BeautifyOptions& options, BgraImage& out_img);
};

} // namespace snappin
