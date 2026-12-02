#include "crOffice/toolbar_controls.h"

#include <map>

#include "base/containers/span.h"
#include "base/no_destructor.h"
#include "crOffice/grit/croffice_strings.h"
#include "libcr/svg_icon.h"
#include "ui/base/resource/resource_bundle.h"
#include "ui/gfx/image/image_skia_operations.h"
#include "ui/gfx/image/image_skia_rep.h"
#include "ui/strings/grit/ui_strings.h"
#include "base/functional/bind.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "components/vector_icons/vector_icons.h"
#include "crOffice/engine/word_format.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/menu_source_utils.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/menus/simple_menu_model.h"
#include "ui/views/controls/menu/menu_runner.h"
#include "ui/gfx/text_utils.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/border.h"
#include "ui/views/controls/button/image_button_factory.h"
#include "ui/views/controls/separator.h"

namespace croffice {

namespace {
int ToolbarIconResource(int label) {
  switch (label) {
    case IDS_CROFFICE_NEW: return IDR_CROFFICE_TOOL_NEW;
    case IDS_CROFFICE_OPEN: return IDR_CROFFICE_TOOL_OPEN;
    case IDS_CROFFICE_SAVE: return IDR_CROFFICE_TOOL_SAVE;
    case IDS_APP_CUT: return IDR_CROFFICE_TOOL_CUT;
    case IDS_APP_COPY: return IDR_CROFFICE_TOOL_COPY;
    case IDS_APP_PASTE: return IDR_CROFFICE_TOOL_PASTE;
    case IDS_CROFFICE_UNDO: return IDR_CROFFICE_TOOL_UNDO;
    case IDS_CROFFICE_REDO: return IDR_CROFFICE_TOOL_REDO;
    case IDS_CROFFICE_INSERT_TABLE: return IDR_CROFFICE_TOOL_INSERT_TABLE;
    case IDS_CROFFICE_BOLD: return IDR_CROFFICE_TOOL_BOLD;
    case IDS_CROFFICE_ITALIC: return IDR_CROFFICE_TOOL_ITALIC;
    case IDS_CROFFICE_UNDERLINE: return IDR_CROFFICE_TOOL_UNDERLINE;
    case IDS_CROFFICE_STRIKE: return IDR_CROFFICE_TOOL_STRIKE;
    case IDS_CROFFICE_FONT_COLOR: return IDR_CROFFICE_TOOL_FONT_COLOR;
    case IDS_CROFFICE_HIGHLIGHT: return IDR_CROFFICE_TOOL_HIGHLIGHT;
    case IDS_CROFFICE_ALIGN_LEFT: return IDR_CROFFICE_TOOL_ALIGN_LEFT;
    case IDS_CROFFICE_ALIGN_CENTER: return IDR_CROFFICE_TOOL_ALIGN_CENTER;
    case IDS_CROFFICE_ALIGN_RIGHT: return IDR_CROFFICE_TOOL_ALIGN_RIGHT;
    case IDS_CROFFICE_ALIGN_JUSTIFIED: return IDR_CROFFICE_TOOL_ALIGN_JUSTIFIED;
    case IDS_CROFFICE_INCREASE_INDENT: return IDR_CROFFICE_TOOL_INCREASE_INDENT;
    case IDS_CROFFICE_DECREASE_INDENT: return IDR_CROFFICE_TOOL_DECREASE_INDENT;
    case IDS_CROFFICE_INCREASE_SPACING: return IDR_CROFFICE_TOOL_INCREASE_SPACING;
    case IDS_CROFFICE_DECREASE_SPACING: return IDR_CROFFICE_TOOL_DECREASE_SPACING;
    case IDS_CROFFICE_LINE_SPACING: return IDR_CROFFICE_TOOL_LINE_SPACING;
    case IDS_CROFFICE_WRAP_TEXT: return IDR_CROFFICE_TOOL_WRAP_TEXT;
    case IDS_CROFFICE_ALIGN_TOP: return IDR_CROFFICE_TOOL_ALIGN_TOP;
    case IDS_CROFFICE_ALIGN_MIDDLE: return IDR_CROFFICE_TOOL_ALIGN_MIDDLE;
    case IDS_CROFFICE_ALIGN_BOTTOM: return IDR_CROFFICE_TOOL_ALIGN_BOTTOM;
    case IDS_CROFFICE_PERCENT_FORMAT: return IDR_CROFFICE_TOOL_PERCENT_FORMAT;
    case IDS_CROFFICE_DECIMAL_FORMAT: return IDR_CROFFICE_TOOL_DECIMAL_FORMAT;
    case IDS_CROFFICE_DATE_FORMAT: return IDR_CROFFICE_TOOL_DATE_FORMAT;
    case IDS_CROFFICE_NUMBER_FORMAT: return IDR_CROFFICE_TOOL_NUMBER_FORMAT;
    case IDS_CROFFICE_RECALCULATE: return IDR_CROFFICE_TOOL_RECALCULATE;
    case IDS_CROFFICE_ROW_HEIGHT: return IDR_CROFFICE_TOOL_ROW_HEIGHT;
    case IDS_CROFFICE_COLUMN_WIDTH: return IDR_CROFFICE_TOOL_COLUMN_WIDTH;
    case IDS_CROFFICE_CANCEL: return IDR_CROFFICE_TOOL_CANCEL;
    case IDS_CROFFICE_APPLY_INPUT: return IDR_CROFFICE_TOOL_APPLY_INPUT;
    case IDS_CROFFICE_NAVIGATION: return IDR_CROFFICE_TOOL_NAVIGATION;
    case IDS_CROFFICE_PREVIOUS: return IDR_CROFFICE_TOOL_PREVIOUS;
    case IDS_CROFFICE_NEXT: return IDR_CROFFICE_TOOL_NEXT;
    case IDS_CROFFICE_CELL_BACKGROUND:
    case IDS_CROFFICE_SHAPE_FILL: return IDR_CROFFICE_TOOL_SHAPE_FILL;
    case IDS_CROFFICE_GROW_FONT: return IDR_CROFFICE_TOOL_GROW_FONT;
    case IDS_CROFFICE_SHRINK_FONT: return IDR_CROFFICE_TOOL_SHRINK_FONT;
    default: return 0;
  }
}
}  // namespace

gfx::ImageSkia OfficeToolImage(int label) {
  static base::NoDestructor<std::map<int, gfx::ImageSkia>> cache;
  auto [entry, inserted] = cache->try_emplace(label);
  if (inserted) {
    libcr::SvgIconCache icon(ui::ResourceBundle::GetSharedInstance().LoadDataResourceString(
        ToolbarIconResource(label)), gfx::SizeF(kOfficeIconSize, kOfficeIconSize));
    for (int scale : {1, 2}) {
      const int size = scale * kOfficeIconSize;
      auto image = icon.GetImageModel(gfx::Size(size, size));
      if (!image.IsEmpty())
        entry->second.AddRepresentation(gfx::ImageSkiaRep(*image.GetImage().AsImageSkia().bitmap(), scale));
    }
  }
  return entry->second;
}

views::ImageButton* AddOfficeAction(views::View* row, int label, views::Button::PressedCallback callback) {
  auto* button = row->AddChildView(views::CreateVectorImageButton(std::move(callback)));
  auto image = OfficeToolImage(label);
  button->SetImageModel(views::Button::STATE_NORMAL, ui::ImageModel::FromImageSkia(image));
  button->SetImageModel(views::Button::STATE_DISABLED, ui::ImageModel::FromImageSkia(
      gfx::ImageSkiaOperations::CreateTransparentImage(image, 0.4)));
  button->SetPreferredSize(gfx::Size(28, 28));
  button->SetRequestFocusOnPress(false);
  auto name = gfx::RemoveAccelerator(l10n_util::GetStringUTF16(label));
  button->SetTooltipText(name);
  button->GetViewAccessibility().SetName(name);
  return button;
}

namespace {
class ColorMenu : public views::MenuButton, public ui::SimpleMenuModel::Delegate {
  METADATA_HEADER(ColorMenu, views::MenuButton)
 public:
  ColorMenu(int label, int clear_label, base::RepeatingCallback<void(std::optional<uint32_t>)> pick, bool full_icon)
      : MenuButton(base::BindRepeating(&ColorMenu::Open, base::Unretained(this))),
        pick_(std::move(pick)) {
    const auto name = l10n_util::GetStringUTF16(label);
    SetTooltipText(name);
    GetViewAccessibility().SetName(name);
    SetRequestFocusOnPress(false);
    if (!full_icon && (clear_label || label == IDS_CROFFICE_FONT_COLOR)) {
      SetPreferredSize(gfx::Size(16, kToolbarButtonSize));
      if (clear_label) {
        menu_.AddItemWithStringId(1, clear_label);
        menu_.AddSeparator(ui::NORMAL_SEPARATOR);
      }
      SetImageModel(STATE_NORMAL, ui::ImageModel::FromVectorIcon(
          vector_icons::kCaretDownOldIcon, ui::kColorIcon, 12));
    } else {
      SetHorizontalAlignment(gfx::ALIGN_CENTER);
      SetBorder(views::CreateEmptyBorder(gfx::Insets()));
      SetImageModel(STATE_NORMAL, ui::ImageModel::FromImageSkia(OfficeToolImage(label)));
      SetPreferredSize(gfx::Size(28, 28));
    }
    int id = 2;
    for (const auto& [key, rgb] : kWordHighlights)
      menu_.AddItemWithIcon(id++, base::ASCIIToUTF16(base::StringPrintf("#%06X", rgb)),
          ui::ImageModel::FromVectorIcon(vector_icons::kEditFilledIcon, SkColorSetA(rgb, 255), 16));
  }
  ~ColorMenu() override = default;
 private:
  void Open(const ui::Event& event) {
    if (runner_ && runner_->IsRunning()) return;
    runner_ = std::make_unique<views::MenuRunner>(&menu_, views::MenuRunner::COMBOBOX);
    runner_->RunMenuAt(GetWidget(), button_controller(), GetBoundsInScreen(),
                       views::MenuAnchorPosition::kTopLeft, ui::GetMenuSourceTypeForEvent(event));
  }
  void ExecuteCommand(int id, int) override {
    if (id == 1) pick_.Run(std::nullopt);
    else if (id >= 2 && static_cast<size_t>(id - 2) < std::size(kWordHighlights))
      pick_.Run(base::span(kWordHighlights)[id - 2].second);
  }
  base::RepeatingCallback<void(std::optional<uint32_t>)> pick_;
  ui::SimpleMenuModel menu_{this};
  std::unique_ptr<views::MenuRunner> runner_;
};
BEGIN_METADATA(ColorMenu)
END_METADATA
}  // namespace

views::MenuButton* AddToolbarPalette(views::View* row, int label, int clear_label,
    base::RepeatingCallback<void(std::optional<uint32_t>)> pick, bool full_icon) {
  return row->AddChildView(std::make_unique<ColorMenu>(label, clear_label, std::move(pick), full_icon));
}

views::View* AddToolbarDivider(views::View* row) {
  auto* line = row->AddChildView(std::make_unique<views::Separator>());
  line->SetOrientation(views::Separator::Orientation::kVertical);
  line->SetPreferredLength(18);
  return line;
}

}  // namespace croffice
