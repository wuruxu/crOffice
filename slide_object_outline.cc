#include "crOffice/slide_object_outline.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

#include "base/i18n/number_formatting.h"
#include "ui/base/cursor/cursor_factory.h"
#include "ui/gfx/image/image_skia.h"
#include "components/vector_icons/vector_icons.h"
#include "ui/gfx/paint_vector_icon.h"
#include "ui/gfx/scoped_canvas.h"
#include "ui/views/view_targeter.h"

#include "cc/paint/paint_flags.h"
#include "cc/paint/path_effect.h"
#include "third_party/skia/include/core/SkPathBuilder.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/color/color_id.h"
#include "ui/color/color_provider.h"
#include "ui/compositor/layer.h"
#include "ui/compositor/layer_animator.h"
#include "ui/gfx/animation/animation.h"
#include "ui/gfx/canvas.h"
#include "ui/gfx/color_utils.h"
#include "ui/gfx/font_list.h"
#include "ui/gfx/geometry/rect_conversions.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/animation/animation_builder.h"

namespace croffice {

SlideObjectOutline::SlideObjectOutline(double zoom) : zoom_(zoom) {
  SetCanProcessEventsWithinSubtree(false);
  SetVisible(false);
  GetViewAccessibility().SetIsIgnored(true);
  SetPaintToLayer();
  layer()->SetFillsBoundsOpaquely(false);
}

SlideObjectOutline::~SlideObjectOutline() = default;

void SlideObjectOutline::Show(views::View* target, int padding, Mode mode) {
  const bool changed = !target_.IsObservingSource(target);
  if (!changed && mode_ == mode) return;
  if (changed) {
    CancelTransform();
    shape_ = -1;
    SetCanProcessEventsWithinSubtree(false);
    target_.Reset();
    target_.Observe(target);
  }
  mode_ = mode;
  padding_ = padding;
  UpdateBounds();
  layer()->GetAnimator()->AbortAllAnimations();
  SetVisible(true);
  if (changed && mode == Mode::kSelected && !gfx::Animation::PrefersReducedMotion()) {
    layer()->SetOpacity(0.f);
    views::AnimationBuilder().Once().SetDuration(base::Milliseconds(120)).SetOpacity(layer(), 1.f);
  } else {
    layer()->SetOpacity(1.f);
  }
}

void SlideObjectOutline::HideFor(views::View* target) {
  if (!target_.IsObservingSource(target)) return;
  CancelTransform();
  shape_ = -1;
  SetCanProcessEventsWithinSubtree(false);
  target_.Reset();
  text_.SetView(nullptr);
  SetVisible(false);
}

void SlideObjectOutline::SetZoom(double zoom) {
  if (zoom == zoom_) return;
  zoom_ = zoom;
  if (target_.IsObserving()) UpdateBounds();
  else if (GetVisible()) FitCorners();
}

void SlideObjectOutline::OnViewBoundsChanged(views::View*) { UpdateBounds(); }
void SlideObjectOutline::OnViewLayerTransformed(views::View*) { UpdateBounds(); }
void SlideObjectOutline::OnViewIsDeleting(views::View* target) {
  if (gesture_ && text_ && text_.view() != target) text_.view()->SetTransform(gesture_->text);
  gesture_.reset();
  submitted_ = false;
  HideFor(target);
}

void SlideObjectOutline::OnThemeChanged() {
  views::View::OnThemeChanged();
  SchedulePaint();
}

void SlideObjectOutline::UpdateBounds() {
  // The target and overlay are siblings. Transform the corners before stroking
  // so rotation, flips and nonuniform object scaling preserve the pen width.
  auto* target = target_.GetSource();
  auto box = gfx::RectF(target->GetLocalBounds());
  box.Inset(padding_);
  corners_ = {box.origin(), box.top_right(), box.bottom_right(), box.bottom_left()};
  for (auto& point : corners_)
    point = target->GetTransform().MapPoint(point) + target->bounds().OffsetFromOrigin();
  FitCorners();
}

void SlideObjectOutline::ShowPreview(gfx::RectF box, const gfx::Transform& transform) {
  corners_ = {box.origin(), box.top_right(), box.bottom_right(), box.bottom_left()};
  for (auto& point : corners_) point = transform.MapPoint(point);
  FitCorners();
  SetVisible(true);
}

void SlideObjectOutline::FitCorners() {
  auto hull = gfx::BoundingRect(corners_[0], corners_[1]);
  hull.UnionEvenIfEmpty(gfx::BoundingRect(corners_[2], corners_[3]));
  if (shape_ >= 0 && permissions_.rotate) {
    // The rotation handle can move inside when scrolling clips the outer edge.
    hull.Outset((gesture_ && gesture_->handle == 8 ? 60.f : 23.f) / zoom_);
  }
  hull.Outset((shape_ >= 0 ? 8.f : 3.f) / zoom_);
  SetBoundsRect(gfx::ToEnclosingRect(hull));
  SchedulePaint();
}

void SlideObjectOutline::OnPaint(gfx::Canvas* canvas) {
  const float dip = 1.f / zoom_;
  auto points = corners_;
  for (auto& point : points) point.Offset(-x(), -y());
  SkPathBuilder builder;
  for (size_t i = 0; i < points.size(); ++i) {
    const auto& start = points[i];
    const auto& end = points[(i + 1) % points.size()];
    const auto edge = end - start;
    const float length = edge.Length();
    if (!length) continue;
    builder.moveTo(start.x(), start.y());
    if (mode_ == Mode::kSelected && !gesture_) {
      const float fraction = std::min(.32f, 10.f * dip / length);
      builder.lineTo(start.x() + edge.x() * fraction, start.y() + edge.y() * fraction);
      builder.moveTo(end.x() - edge.x() * fraction, end.y() - edge.y() * fraction);
    }
    builder.lineTo(end.x(), end.y());
  }
  const auto path = builder.detach();
  const SkColor accent = GetColorProvider()->GetColor(ui::kColorSysPrimary);
  cc::PaintFlags pen;
  pen.setStyle(cc::PaintFlags::kStroke_Style);
  pen.setAntiAlias(true);
  pen.setStrokeCap(cc::PaintFlags::kRound_Cap);
  const bool hover = mode_ == Mode::kHover;
  if (hover) {
    const float dash[] = {4 * dip, 4 * dip};
    pen.setPathEffect(cc::PathEffect::MakeDash(dash, 2, 0));
  }
  pen.setStrokeWidth((hover ? 2.5f : 4.f) * dip);
  pen.setColor(SkColorSetA(color_utils::GetColorWithMaxContrast(accent), hover ? 150 : 210));
  canvas->DrawPath(path, pen);
  pen.setStrokeWidth((hover ? 1.f : 2.f) * dip);
  pen.setColor(accent);
  canvas->DrawPath(path, pen);
  if (shape_ >= 0 && mode_ == Mode::kSelected) DrawHandles(canvas);
}

void SlideObjectOutline::ConfigureHandles(int shape, const SlideTransformPermissions& permissions,
                                          views::View* text, Commit commit) {
  if (!target_.IsObserving() || shape_ == shape) return;
  shape_ = shape;
  permissions_ = permissions;
  text_.SetView(text);
  commit_ = std::move(commit);
  SetEventTargeter(std::make_unique<views::ViewTargeter>(this));
  SetCanProcessEventsWithinSubtree(true);
  UpdateBounds();
}

bool SlideObjectOutline::HandleVisible(int handle) const {
  return shape_ >= 0 && GetEnabled() && mode_ == Mode::kSelected &&
      (handle == 8 ? permissions_.rotate : permissions_.resize);
}

gfx::PointF SlideObjectOutline::HandlePoint(int handle) const {
  if (handle < 4) return corners_[handle];
  const int edge = handle == 8 ? 0 : handle - 4;
  auto midpoint = corners_[edge] + gfx::ScaleVector2d(corners_[(edge + 1) % 4] - corners_[edge], .5f);
  if (handle != 8) return midpoint;
  auto along = corners_[1] - corners_[0];
  gfx::Vector2dF normal(along.y(), -along.x());
  if (normal.LengthSquared() == 0) return midpoint;
  normal.Normalize();
  if (gfx::DotProduct(normal, corners_[3] - corners_[0]) > 0) normal = -normal;
  normal.Scale(23.f / zoom_);
  const auto outside = midpoint + normal;
  if (parent()) {
    gfx::RectF visible(parent()->GetVisibleBounds());
    visible.Inset(7.f / zoom_);
    if (!visible.IsEmpty() && !visible.Contains(outside)) return midpoint - normal;
  }
  return outside;
}

int SlideObjectOutline::HandleAt(gfx::PointF local) const {
  auto point = local + bounds().OffsetFromOrigin();
  int match = -1;
  float best = 7.f / zoom_;
  for (int i = 0; i < 9; ++i) {
    if (!HandleVisible(i)) continue;
    const float distance = (point - HandlePoint(i)).Length();
    if (distance <= best) { best = distance; match = i; }
  }
  return match;
}

bool SlideObjectOutline::GetHitTestMask(SkPath* mask) const {
  SkPathBuilder path;
  for (int i = 0; i < 9; ++i) {
    if (!HandleVisible(i)) continue;
    const auto p = HandlePoint(i) - bounds().OffsetFromOrigin();
    path.addCircle(p.x(), p.y(), 7.f / zoom_);
  }
  *mask = path.detach();
  return true;
}

ui::Cursor SlideObjectOutline::GetCursor(const ui::MouseEvent& event) {
  const int handle = gesture_ ? gesture_->handle : HandleAt(event.location_f());
  if (handle == 8) {
    if (!rotation_cursor_) {
      gfx::Canvas image(gfx::Size(24, 24), 1.f, false);
      image.DrawImageInt(gfx::CreateVectorIcon(vector_icons::kRefreshIcon, 24, SK_ColorWHITE), 0, 0);
      image.DrawImageInt(gfx::CreateVectorIcon(vector_icons::kRefreshIcon, 20, SK_ColorBLACK), 2, 2);
      auto cursor = ui::Cursor::NewCustom(image.GetBitmap(), {12, 12});
      // Desktop Aura expects custom cursors to already have a platform handle.
      auto platform = ui::CursorFactory::GetInstance()->CreateImageCursor(
          cursor.type(), cursor.custom_bitmap(), cursor.custom_hotspot(), cursor.image_scale_factor());
      if (platform) {
        cursor.SetPlatformCursor(std::move(platform));
        rotation_cursor_ = cursor;
      } else {
        rotation_cursor_.emplace(ui::mojom::CursorType::kCross);
      }
    }
    return *rotation_cursor_;
  }
  if (handle < 0) return views::View::GetCursor(event);
  auto axis = HandlePoint(handle) - (corners_[0] + gfx::ScaleVector2d(corners_[2] - corners_[0], .5f));
  if (handle < 4) {
    auto side = corners_[handle] - corners_[(handle + 1) % 4];
    auto other = corners_[handle] - corners_[(handle + 3) % 4];
    if (!side.IsZero() && !other.IsZero()) {
      side.Normalize();
      other.Normalize();
      axis = side + other;
    }
  }
  using Type = ui::mojom::CursorType;
  constexpr std::array cursors = {Type::kEastWestResize, Type::kNorthWestSouthEastResize, Type::kNorthSouthResize, Type::kNorthEastSouthWestResize};
  return cursors[(static_cast<int>(std::round(std::atan2(axis.y(), axis.x()) * 4 / std::numbers::pi)) + 4) % 4];
}

void SlideObjectOutline::DrawHandles(gfx::Canvas* canvas) {
  gfx::ScopedCanvas saved(canvas);
  canvas->Scale(1.f / zoom_, 1.f / zoom_);
  auto local = [&](gfx::PointF point) {
    point.Offset(-x(), -y());
    point.Scale(zoom_);
    return point;
  };
  const auto accent = GetColorProvider()->GetColor(ui::kColorSysPrimary);
  const auto ink = GetColorProvider()->GetColor(ui::kColorSysOnPrimary);
  cc::PaintFlags pen;
  pen.setAntiAlias(true);
  for (int i = 0; i < 9; ++i) {
    if (!HandleVisible(i)) continue;
    auto p = local(HandlePoint(i));
    if (i == 8) {
      pen.setColor(accent);
      pen.setStrokeWidth(1.5f);
      canvas->DrawLine(local(HandlePoint(4)), p, pen);
    }
    float radius = i == 8 ? 5.f : 3.5f;
    pen.setColor(ink);
    canvas->DrawCircle(p, radius + 1, pen);
    pen.setColor(accent);
    canvas->DrawCircle(p, radius, pen);
    if (i != 8) {
      pen.setColor(ink);
      canvas->DrawCircle(p, radius - 1.5f, pen);
    } else if (gesture_ && gesture_->handle == 8 && gesture_->dragging) {
      const double angle = gesture_->edit.rotation.value_or(base::ClampRound(permissions_.angle * 60000)) / 60000.;
      gfx::Rect label(base::ClampRound(p.x()) - 27, base::ClampRound(p.y()) + 8, 54, 19);
      canvas->DrawRoundRect(label, 6, pen);
      canvas->DrawStringRectWithFlags(base::FormatDouble(angle, 0, 1) + u"°", gfx::FontList(), ink, label, gfx::Canvas::TEXT_ALIGN_CENTER);
    }
  }
}

bool SlideObjectOutline::OnMousePressed(const ui::MouseEvent& event) {
  const int handle = HandleAt(event.location_f());
  if (!event.IsOnlyLeftMouseButton() || handle < 0 || !commit_ || gesture_) return false;
  auto* target = target_.GetSource();
  target->RequestFocus();
  Gesture gesture{};
  if (target != target_.GetSource() || !permissions_.parent.GetInverse(&gesture.inverse_parent)) return false;
  gesture.handle = handle;
  gesture.press_root = event.root_location();
  gesture.press = gesture.inverse_parent.MapPoint(event.location_f() + bounds().OffsetFromOrigin());
  const auto first = gesture.inverse_parent.MapPoint(corners_[0]);
  gesture.axis_x = gesture.inverse_parent.MapPoint(corners_[1]) - first;
  gesture.axis_y = gesture.inverse_parent.MapPoint(corners_[3]) - first;
  gesture.size = {gesture.axis_x.Length(), gesture.axis_y.Length()};
  gesture.slide_size = {(corners_[1] - corners_[0]).Length(), (corners_[3] - corners_[0]).Length()};
  if (gesture.size.IsEmpty() || gesture.slide_size.IsEmpty()) return false;
  gesture.center = first + gfx::ScaleVector2d(gesture.axis_x + gesture.axis_y, .5f);
  gesture.axis_x.Normalize();
  gesture.axis_y.Normalize();
  gesture.artwork = target->GetTransform();
  if (text_) gesture.text = text_.view()->GetTransform();
  gesture.edit.shape = shape_;
  gesture_ = gesture;
  UpdateBounds();
  return true;
}

void SlideObjectOutline::Preview(const ui::MouseEvent& event) {
  auto& drag = *gesture_;
  drag.dragging |= ExceededDragThreshold(event.root_location() - drag.press_root);
  if (!drag.dragging) return;
  auto point = drag.inverse_parent.MapPoint(event.location_f() + bounds().OffsetFromOrigin());
  gfx::Transform transform;
  auto center = drag.center;
  transform.Translate(center.x(), center.y());
  if (drag.handle == 8) {
    auto from = drag.press - center, to = point - center;
    if (from.LengthSquared() == 0 || to.LengthSquared() == 0) return;
    const double change = std::atan2(gfx::CrossProduct(from, to), gfx::DotProduct(from, to)) * 180 / std::numbers::pi;
    double angle = permissions_.angle + change;
    if (event.IsShiftDown()) angle = std::round(angle / 15.) * 15.;
    const int units = (base::ClampRound(std::fmod(angle, 360.) * 60000) + 21600000) % 21600000;
    drag.edit.rotation = units;
    transform.Rotate(units / 60000. - permissions_.angle);
  } else {
    // Corners 0..3 run clockwise from local top-left, followed by the four edge midpoints.
    constexpr std::array horizontal = {-1, 1, 1, -1, 0, 1, 0, -1};
    constexpr std::array vertical = {-1, -1, 1, 1, -1, 0, 1, 0};
    const int hx = horizontal[drag.handle], hy = vertical[drag.handle];
    const auto motion = point - drag.press;
    const float w = drag.size.width(), h = drag.size.height();
    float sx = 1 + hx * gfx::DotProduct(motion, drag.axis_x) / w;
    float sy = 1 + hy * gfx::DotProduct(motion, drag.axis_y) / h;
    const float min_x = std::min(1., 1. / (zoom_ * drag.slide_size.width()));
    const float min_y = std::min(1., 1. / (zoom_ * drag.slide_size.height()));
    if (permissions_.lock_aspect || event.IsShiftDown()) {
      const float scale = !hx ? sy : !hy ? sx : (sx * w * w + sy * h * h) / (w * w + h * h);
      sx = sy = std::max(std::max(min_x, min_y), scale);
    } else {
      sx = std::max(min_x, sx);
      sy = std::max(min_y, sy);
    }
    if (!std::isfinite(sx) || !std::isfinite(sy) ||
        drag.slide_size.width() * sx > 100000 || drag.slide_size.height() * sy > 100000) return;
    const float dw = w * (sx - 1), dh = h * (sy - 1);
    auto shift = gfx::Vector2dF(dw / 2, dh / 2);
    if (permissions_.move) shift = gfx::ScaleVector2d(drag.axis_x, hx * dw / 2) + gfx::ScaleVector2d(drag.axis_y, hy * dh / 2);
    drag.edit.offset_delta = shift - gfx::Vector2dF(dw / 2, dh / 2);
    drag.edit.size = gfx::SizeF(w * sx, h * sy);
    transform.PostTranslate(shift.x(), shift.y());
    transform.Rotate(permissions_.angle);
    transform.Scale(sx, sy);
    transform.Rotate(-permissions_.angle);
  }
  transform.Translate(-center.x(), -center.y());
  transform = permissions_.parent * transform * drag.inverse_parent;
  // Views keep their layout origin outside GetTransform().
  auto preview = [&](views::View* view, const gfx::Transform& initial) {
    gfx::Transform local;
    local.Translate(-view->x(), -view->y());
    local.PreConcat(transform);
    local.Translate(view->x(), view->y());
    view->SetTransform(local * initial);
  };
  preview(target_.GetSource(), drag.artwork);
  if (text_) preview(text_.view(), drag.text);
  SchedulePaint();
}

bool SlideObjectOutline::OnMouseDragged(const ui::MouseEvent& event) {
  if (!gesture_ || submitted_) return false;
  Preview(event);
  return true;
}

bool SlideObjectOutline::CancelTransform() {
  if (!gesture_) return false;
  submitted_ = false;
  auto drag = std::exchange(gesture_, std::nullopt);
  target_.GetSource()->SetTransform(drag->artwork);
  if (text_) text_.view()->SetTransform(drag->text);
  UpdateBounds();
  return true;
}

void SlideObjectOutline::OnMouseCaptureLost() { if (!submitted_) CancelTransform(); }

void SlideObjectOutline::OnMouseReleased(const ui::MouseEvent& event) {
  if (!gesture_ || submitted_) return;
  Preview(event);
  auto edit = gesture_->edit;
  const bool changed = (edit.size && (std::abs(edit.size->width() - gesture_->size.width()) > .001 ||
                                      std::abs(edit.size->height() - gesture_->size.height()) > .001)) ||
      (edit.rotation && *edit.rotation != (base::ClampRound(std::fmod(permissions_.angle, 360.) * 60000) + 21600000) % 21600000);
  if (!changed) { CancelTransform(); return; }
  submitted_ = true;
  commit_.Run(std::move(edit));
}

BEGIN_METADATA(SlideObjectOutline)
END_METADATA

SlideObjectView::SlideObjectView() = default;
SlideObjectView::~SlideObjectView() = default;

void SlideObjectView::SetSlideOutlines(SlideObjectOutline& hover, SlideObjectOutline& selection, int padding) {
  hover_ = hover.GetWeakPtr();
  selection_ = selection.GetWeakPtr();
  outline_padding_ = padding;
}

void SlideObjectView::ShowSlideSelection(bool selected) {
  if (!selection_ || outline_selected_ == selected) return;
  outline_selected_ = selected;
  if (selected) selection_->Show(this, outline_padding_, SlideObjectOutline::Mode::kSelected);
  else selection_->HideFor(this);
  UpdateSlideHover();
}

void SlideObjectView::ShowSlideDrag(bool dragging) {
  if (selection_ && outline_selected_) selection_->Show(this, outline_padding_,
      dragging ? SlideObjectOutline::Mode::kDrag : SlideObjectOutline::Mode::kSelected);
}

bool SlideObjectView::HasSlideResizeHandles() const {
  return selection_ && selection_->CanResize(this);
}

bool SlideObjectView::OnKeyPressed(const ui::KeyEvent& event) {
  if (event.key_code() == ui::VKEY_ESCAPE && selection_ && selection_->CancelActiveDrag()) return true;
  return views::View::OnKeyPressed(event);
}

void SlideObjectView::OnMouseEntered(const ui::MouseEvent& event) {
  views::View::OnMouseEntered(event);
  hovered_ = true;
  UpdateSlideHover();
}

void SlideObjectView::OnMouseExited(const ui::MouseEvent& event) {
  views::View::OnMouseExited(event);
  hovered_ = false;
  UpdateSlideHover();
}

void SlideObjectView::UpdateSlideHover() {
  if (!hover_) return;
  if (hovered_ && !outline_selected_) hover_->Show(this, outline_padding_, SlideObjectOutline::Mode::kHover);
  else hover_->HideFor(this);
}

BEGIN_METADATA(SlideObjectView)
END_METADATA

}  // namespace croffice
