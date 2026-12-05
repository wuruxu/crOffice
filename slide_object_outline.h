#ifndef CROFFICE_SLIDE_OBJECT_OUTLINE_H_
#define CROFFICE_SLIDE_OBJECT_OUTLINE_H_

#include <array>

#include "base/memory/weak_ptr.h"
#include "base/scoped_observation.h"
#include "crOffice/office_document.h"
#include "ui/base/cursor/cursor.h"
#include "ui/views/masked_targeter_delegate.h"
#include "ui/views/view_tracker.h"
#include "ui/views/view.h"
#include "ui/views/view_observer.h"

namespace croffice {

// Hover passes through to the artwork. The selection overlay only targets handles.
class SlideObjectOutline : public views::View, public views::ViewObserver, public views::MaskedTargeterDelegate {
  METADATA_HEADER(SlideObjectOutline, views::View)
 public:
  enum class Mode { kHover, kSelected, kDrag };
  explicit SlideObjectOutline(double zoom);
  ~SlideObjectOutline() override;
  base::WeakPtr<SlideObjectOutline> GetWeakPtr() { return weak_.GetWeakPtr(); }
  void Show(views::View* target, int padding, Mode mode);
  void ShowPreview(gfx::RectF box, const gfx::Transform& transform);
  void HideFor(views::View* target);
  void SetZoom(double zoom);
  using Commit = base::RepeatingCallback<void(SlideTransformEdit)>;
  void ConfigureHandles(int shape, const SlideTransformPermissions& permissions, views::View* text, Commit commit);
  bool CancelTransform();
  bool CancelActiveDrag() { return !submitted_ && CancelTransform(); }
  bool CanResize(const views::View* view) const {
    return target_.GetSource() == view && shape_ >= 0 && permissions_.resize;
  }

 private:
  void UpdateBounds();
  void FitCorners();
  bool GetHitTestMask(SkPath* mask) const override;
  ui::Cursor GetCursor(const ui::MouseEvent& event) override;
  bool OnMousePressed(const ui::MouseEvent& event) override;
  bool OnMouseDragged(const ui::MouseEvent& event) override;
  void OnMouseReleased(const ui::MouseEvent& event) override;
  void OnMouseCaptureLost() override;
  int HandleAt(gfx::PointF local) const;
  bool HandleVisible(int handle) const;
  gfx::PointF HandlePoint(int handle) const;
  void Preview(const ui::MouseEvent& event);
  void DrawHandles(gfx::Canvas* canvas);
  struct Gesture {
    int handle;
    gfx::Point press_root;
    bool dragging = false;
    gfx::PointF press, center;
    gfx::Vector2dF axis_x, axis_y;
    gfx::SizeF size, slide_size;
    gfx::Transform inverse_parent, artwork, text;
    SlideTransformEdit edit;
  };
  bool submitted_ = false;
  int shape_ = -1;
  SlideTransformPermissions permissions_;
  views::ViewTracker text_;
  Commit commit_;
  std::optional<Gesture> gesture_;
  std::optional<ui::Cursor> rotation_cursor_;
  void OnThemeChanged() override;
  void OnPaint(gfx::Canvas* canvas) override;
  void OnViewBoundsChanged(views::View*) override;
  void OnViewLayerTransformed(views::View*) override;
  void OnViewIsDeleting(views::View* target) override;

  base::ScopedObservation<views::View, views::ViewObserver> target_{this};
  std::array<gfx::PointF, 4> corners_;
  double zoom_;
  int padding_ = 0;
  Mode mode_ = Mode::kHover;
  base::WeakPtrFactory<SlideObjectOutline> weak_{this};
};

class SlideObjectView : public views::View {
  METADATA_HEADER(SlideObjectView, views::View)
 public:
  SlideObjectView();
  ~SlideObjectView() override;
  void SetSlideOutlines(SlideObjectOutline& hover, SlideObjectOutline& selection, int padding);

 protected:
  bool HasSlideResizeHandles() const;
  bool OnKeyPressed(const ui::KeyEvent& event) override;
  void ShowSlideSelection(bool selected);
  void ShowSlideDrag(bool dragging);

 private:
  void OnMouseEntered(const ui::MouseEvent& event) override;
  void OnMouseExited(const ui::MouseEvent& event) override;
  void UpdateSlideHover();
  base::WeakPtr<SlideObjectOutline> hover_, selection_;
  int outline_padding_ = 0;
  bool hovered_ = false, outline_selected_ = false;
};

}  // namespace croffice
#endif  // CROFFICE_SLIDE_OBJECT_OUTLINE_H_
