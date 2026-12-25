#include "snappin/annotation_api.h"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "annotation_internal.h"

namespace snappin {

namespace {

constexpr size_t kMaxUndoSnapshots = 128;

bool HitTestRectOutlineOrFill(
    const D2D1_RECT_F& r,
    PointF pt,
    bool filled,
    float tol) noexcept {
    if (filled) {
        return pt.x >= r.left - tol && pt.x <= r.right + tol &&
               pt.y >= r.top - tol && pt.y <= r.bottom + tol;
    }
    const PointF tl{r.left, r.top};
    const PointF tr{r.right, r.top};
    const PointF br{r.right, r.bottom};
    const PointF bl{r.left, r.bottom};
    return annot_internal::DistanceToSegment(pt, tl, tr) <= tol ||
           annot_internal::DistanceToSegment(pt, tr, br) <= tol ||
           annot_internal::DistanceToSegment(pt, br, bl) <= tol ||
           annot_internal::DistanceToSegment(pt, bl, tl) <= tol;
}

bool HitTestEllipse(
    const D2D1_RECT_F& r,
    PointF pt,
    bool filled,
    float tol) noexcept {
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const float rx = (r.right - r.left) * 0.5f;
    const float ry = (r.bottom - r.top) * 0.5f;
    if (rx <= 1e-3f && ry <= 1e-3f) {
        return annot_internal::DistanceToPoint(pt, PointF{cx, cy}) <= tol;
    }
    if (rx <= 1e-3f) {
        return annot_internal::DistanceToSegment(pt, PointF{cx, r.top}, PointF{cx, r.bottom}) <= tol;
    }
    if (ry <= 1e-3f) {
        return annot_internal::DistanceToSegment(pt, PointF{r.left, cy}, PointF{r.right, cy}) <= tol;
    }

    if (filled) {
        const float nx = (pt.x - cx) / rx;
        const float ny = (pt.y - cy) / ry;
        if (nx * nx + ny * ny <= 1.0f) {
            return true;
        }
    }

    // Sampled polyline check handles extreme aspect ratios accurately.
    constexpr int kSegments = 64;
    constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;
    PointF prev{cx + rx, cy};
    for (int i = 1; i <= kSegments; ++i) {
        const float angle = kTwoPi * (static_cast<float>(i) / static_cast<float>(kSegments));
        const PointF cur{cx + rx * std::cos(angle), cy + ry * std::sin(angle)};
        if (annot_internal::DistanceToSegment(pt, prev, cur) <= tol) {
            return true;
        }
        prev = cur;
    }
    return false;
}

bool HitTestPolyline(const std::vector<PointF>& pts, PointF pt, float tol) noexcept {
    if (pts.empty()) {
        return false;
    }
    if (pts.size() == 1) {
        return annot_internal::DistanceToPoint(pt, pts[0]) <= tol;
    }
    for (size_t i = 1; i < pts.size(); ++i) {
        if (annot_internal::DistanceToSegment(pt, pts[i - 1], pts[i]) <= tol) {
            return true;
        }
    }
    return false;
}

bool HitTestObject(const AnnotationObject& obj, PointF pt, float tolerance) noexcept {
    if (obj.points.empty() || obj.tool == AnnotationTool::Select) {
        return false;
    }

    const float half_stroke = std::max(0.0f, obj.stroke_width) * 0.5f;
    const float tol = std::max(1.0f, tolerance) + half_stroke;

    switch (obj.tool) {
    case AnnotationTool::Rect: {
        const D2D1_RECT_F r = annot_internal::ComputeBoundsF(obj.points);
        return HitTestRectOutlineOrFill(r, pt, obj.filled, tol);
    }
    case AnnotationTool::Ellipse: {
        const D2D1_RECT_F r = annot_internal::ComputeBoundsF(obj.points);
        return HitTestEllipse(r, pt, obj.filled, tol);
    }
    case AnnotationTool::Arrow: {
        const float head_tol = std::max(tol, std::min(16.0f, obj.stroke_width * 2.2f) + tolerance * 0.5f);
        if (HitTestPolyline(obj.points, pt, tol)) {
            return true;
        }
        // Check arrowhead tip area.
        return annot_internal::DistanceToPoint(pt, obj.points.back()) <= head_tol;
    }
    case AnnotationTool::Line:
    case AnnotationTool::Pen:
        return HitTestPolyline(obj.points, pt, tol);
    case AnnotationTool::Highlighter: {
        const float hl_tol = std::max(1.0f, tolerance) + std::max(obj.stroke_width * 1.5f, 6.0f);
        return HitTestPolyline(obj.points, pt, hl_tol);
    }
    case AnnotationTool::Eraser: {
        const float er_tol = std::max(1.0f, tolerance) + std::max(obj.stroke_width * 1.5f, 6.0f);
        return HitTestPolyline(obj.points, pt, er_tol);
    }
    case AnnotationTool::Number: {
        const float radius = annot_internal::ComputeNumberBadgeRadius(obj);
        return annot_internal::DistanceToPoint(pt, obj.points[0]) <= (radius + std::max(1.0f, tolerance));
    }
    case AnnotationTool::Text: {
        const D2D1_RECT_F r = annot_internal::EstimateTextBounds(obj);
        return pt.x >= r.left - tolerance && pt.x <= r.right + tolerance &&
               pt.y >= r.top - tolerance && pt.y <= r.bottom + tolerance;
    }
    case AnnotationTool::Mosaic:
    case AnnotationTool::Blur: {
        if (obj.points.size() <= 2) {
            const D2D1_RECT_F r = annot_internal::ComputeBoundsF(obj.points);
            return HitTestRectOutlineOrFill(r, pt, true, std::max(1.0f, tolerance));
        }
        const float brush_tol = std::max(1.0f, tolerance) +
                                std::max(static_cast<float>(obj.effect_strength), obj.stroke_width * 2.0f);
        return HitTestPolyline(obj.points, pt, brush_tol);
    }
    case AnnotationTool::Select:
        return false;
    }
    return false;
}

} // namespace

uint64_t AnnotationDocument::AddObject(AnnotationObject obj) {
    PushUndoSnapshot();

    if (obj.id == 0 || FindById(obj.id) != nullptr) {
        obj.id = next_id_++;
    } else if (obj.id >= next_id_) {
        next_id_ = obj.id + 1;
    }

    if (obj.tool == AnnotationTool::Number) {
        if (obj.number_value <= 0) {
            obj.number_value = next_number_++;
        } else if (obj.number_value >= next_number_) {
            next_number_ = obj.number_value + 1;
        }
    }

    obj.selected = (obj.id == selected_id_);
    const uint64_t id = obj.id;
    objects_.push_back(std::move(obj));
    return id;
}

bool AnnotationDocument::UpdateObject(uint64_t id, const AnnotationObject& updated, bool record_undo) {
    AnnotationObject* existing = FindById(id);
    if (!existing) {
        return false;
    }
    if (record_undo) {
        PushUndoSnapshot();
        existing = FindById(id);
        if (!existing) {
            return false;
        }
    }

    const bool keep_selected = (id == selected_id_);
    *existing = updated;
    existing->id = id;
    existing->selected = keep_selected;
    if (existing->tool == AnnotationTool::Number && existing->number_value >= next_number_) {
        next_number_ = existing->number_value + 1;
    }
    return true;
}

bool AnnotationDocument::RemoveObject(uint64_t id) {
    const auto it = std::find_if(
        objects_.begin(), objects_.end(),
        [id](const AnnotationObject& obj) { return obj.id == id; });
    if (it == objects_.end()) {
        return false;
    }

    PushUndoSnapshot();
    const auto erase_it = std::find_if(
        objects_.begin(), objects_.end(),
        [id](const AnnotationObject& obj) { return obj.id == id; });
    if (erase_it != objects_.end()) {
        objects_.erase(erase_it);
    }
    if (selected_id_ == id) {
        selected_id_ = 0;
    }
    return true;
}

void AnnotationDocument::Clear() {
    objects_.clear();
    undo_stack_.clear();
    redo_stack_.clear();
    next_id_ = 1;
    next_number_ = 1;
    selected_id_ = 0;
}

void AnnotationDocument::PushUndoSnapshot() {
    if (undo_stack_.size() >= kMaxUndoSnapshots) {
        undo_stack_.erase(undo_stack_.begin());
    }
    undo_stack_.push_back(CaptureSnapshot());
    redo_stack_.clear();
}

bool AnnotationDocument::Undo() {
    if (undo_stack_.empty()) {
        return false;
    }
    redo_stack_.push_back(CaptureSnapshot());
    Snapshot snap = std::move(undo_stack_.back());
    undo_stack_.pop_back();
    RestoreSnapshot(snap);
    return true;
}

bool AnnotationDocument::Redo() {
    if (redo_stack_.empty()) {
        return false;
    }
    undo_stack_.push_back(CaptureSnapshot());
    Snapshot snap = std::move(redo_stack_.back());
    redo_stack_.pop_back();
    RestoreSnapshot(snap);
    return true;
}

bool AnnotationDocument::CanUndo() const {
    return !undo_stack_.empty();
}

bool AnnotationDocument::CanRedo() const {
    return !redo_stack_.empty();
}

size_t AnnotationDocument::Count() const {
    return objects_.size();
}

const std::vector<AnnotationObject>& AnnotationDocument::Objects() const {
    return objects_;
}

std::vector<AnnotationObject>& AnnotationDocument::MutableObjects() {
    return objects_;
}

AnnotationObject* AnnotationDocument::FindById(uint64_t id) {
    for (auto& obj : objects_) {
        if (obj.id == id) {
            return &obj;
        }
    }
    return nullptr;
}

const AnnotationObject* AnnotationDocument::FindById(uint64_t id) const {
    for (const auto& obj : objects_) {
        if (obj.id == id) {
            return &obj;
        }
    }
    return nullptr;
}

int64_t AnnotationDocument::HitTest(PointF pt, float tolerance) const {
    for (auto it = objects_.rbegin(); it != objects_.rend(); ++it) {
        if (HitTestObject(*it, pt, tolerance)) {
            return static_cast<int64_t>(it->id);
        }
    }
    return -1;
}

void AnnotationDocument::Select(uint64_t id) {
    selected_id_ = 0;
    for (auto& obj : objects_) {
        if (id != 0 && obj.id == id) {
            obj.selected = true;
            selected_id_ = id;
        } else {
            obj.selected = false;
        }
    }
}

void AnnotationDocument::ClearSelection() {
    Select(0);
}

uint64_t AnnotationDocument::SelectedId() const {
    return selected_id_;
}

bool AnnotationDocument::MoveObject(uint64_t id, float dx, float dy, bool record_undo) {
    AnnotationObject* obj = FindById(id);
    if (!obj) {
        return false;
    }
    if (record_undo) {
        PushUndoSnapshot();
        obj = FindById(id);
        if (!obj) {
            return false;
        }
    }
    for (auto& pt : obj->points) {
        pt.x += dx;
        pt.y += dy;
    }
    return true;
}

bool AnnotationDocument::DeleteSelected() {
    if (selected_id_ == 0) {
        return false;
    }
    return RemoveObject(selected_id_);
}

int32_t AnnotationDocument::NextNumber() const {
    return next_number_;
}

void AnnotationDocument::ResetNumberCounter(int32_t start) {
    next_number_ = std::max(1, start);
}

AnnotationDocument::Snapshot AnnotationDocument::CaptureSnapshot() const {
    return Snapshot{objects_, next_number_, selected_id_};
}

void AnnotationDocument::RestoreSnapshot(const Snapshot& snap) {
    objects_ = snap.objects;
    next_number_ = std::max(1, snap.next_number);
    selected_id_ = 0;
    for (auto& obj : objects_) {
        if (snap.selected_id != 0 && obj.id == snap.selected_id) {
            obj.selected = true;
            selected_id_ = snap.selected_id;
        } else {
            obj.selected = false;
        }
        if (obj.id >= next_id_) {
            next_id_ = obj.id + 1;
        }
    }
}

} // namespace snappin
