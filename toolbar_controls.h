#ifndef CROFFICE_TOOLBAR_CONTROLS_H_
#define CROFFICE_TOOLBAR_CONTROLS_H_

#include <optional>

#include "ui/views/controls/button/image_button.h"
#include "ui/views/controls/button/menu_button.h"

namespace croffice {

inline constexpr int kToolbarButtonSize = 26;

inline constexpr int kOfficeIconSize = 24;
gfx::ImageSkia OfficeToolImage(int label);
views::ImageButton* AddOfficeAction(views::View* row, int label, views::Button::PressedCallback callback);

views::MenuButton* AddToolbarPalette(views::View* row, int label, int clear_label,
    base::RepeatingCallback<void(std::optional<uint32_t>)> pick, bool full_icon = false);
views::View* AddToolbarDivider(views::View* row);

}  // namespace croffice
#endif  // CROFFICE_TOOLBAR_CONTROLS_H_
