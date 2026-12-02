#ifndef CROFFICE_OFFICE_FRAME_H_
#define CROFFICE_OFFICE_FRAME_H_

#include <memory>

#include "base/functional/callback.h"
#include "ui/base/models/image_model.h"
#include "ui/menus/simple_menu_model.h"

namespace views {
class FrameView;
class Widget;
}

namespace croffice {
inline constexpr int kOfficeWindowCornerRadius = 8;

// Match the native image button's ink-drop highlight on both tab strips.
inline constexpr float kAddButtonHoverOpacity = 0.128f;

class OfficeTabModel : public ui::SimpleMenuModel::Delegate {
 public:
  virtual size_t TabCount() const = 0;
  virtual size_t ActiveTab() const = 0;
  virtual std::u16string TabTitle(size_t index) const = 0;
  virtual const ui::ImageModel& TabIcon(size_t index) const = 0;
  virtual void SelectTab(size_t index) = 0;
  virtual void CloseTab(size_t index) = 0;
};

std::unique_ptr<views::FrameView> CreateOfficeFrame(
    views::Widget* widget, OfficeTabModel* tabs, base::RepeatingClosure& refresh);
}
#endif
