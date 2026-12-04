#ifndef CROFFICE_TOOLBAR_CONTROLS_H_
#define CROFFICE_TOOLBAR_CONTROLS_H_

#include <optional>

#include "ui/color/color_id.h"
#include "ui/views/controls/button/image_button.h"
#include "ui/views/controls/button/menu_button.h"

namespace croffice {

inline constexpr int kToolbarButtonSize = 26;

inline constexpr int kOfficeIconSize = 24;
ui::ColorId OfficeToolbarBackgroundColor(const views::View& view);
void SetOfficeToolbarBackground(views::View* row);
void ConfigureOfficeToolbarButton(views::Button* button, bool circular = true);
ui::ImageModel OfficeToolImage(int label, ui::ColorId ink = ui::kColorIcon);
views::ImageButton* AddOfficeAction(views::View* row, int label, views::Button::PressedCallback callback);

void SetToolbarMenuArrowImages(views::MenuButton* button, int size = 12);
views::MenuButton* AddToolbarMenuArrow(views::View* row, int label, views::Button::PressedCallback callback);
views::MenuButton* AddSlideAlignmentMenu(views::View* row, base::RepeatingCallback<void(int)> align);
views::MenuButton* AddToolbarPalette(views::View* row, int label, int clear_label,
    base::RepeatingCallback<void(std::optional<uint32_t>)> pick, bool full_icon = false);
views::View* AddToolbarDivider(views::View* row);

}  // namespace croffice
#endif  // CROFFICE_TOOLBAR_CONTROLS_H_
