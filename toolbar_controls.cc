#include "crOffice/toolbar_controls.h"

#include <algorithm>
#include <map>

#include "base/containers/lru_cache.h"
#include "base/containers/span.h"
#include "base/no_destructor.h"
#include "base/time/time.h"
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
#include "ui/color/color_provider.h"
#include "ui/gfx/color_utils.h"
#include "ui/gfx/text_utils.h"
#include "ui/gfx/canvas.h"
#include "ui/native_theme/native_theme.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/animation/ink_drop.h"
#include "ui/views/animation/ink_drop_host.h"
#include "ui/views/background.h"
#include "ui/views/border.h"
#include "ui/views/controls/button/image_button_factory.h"
#include "ui/views/controls/highlight_path_generator.h"
#include "ui/views/controls/separator.h"
#include "ui/views/widget/widget.h"

namespace croffice {

namespace {
class OfficeToolbarBackground : public views::Background {
 public:
  OfficeToolbarBackground() { set_color(ui::kColorSysBase); }

  void OnViewThemeChanged(views::View* view) override {
    set_color(OfficeToolbarBackgroundColor(*view));
    view->SchedulePaint();
  }

  void Paint(gfx::Canvas* canvas, views::View* view) const override {
    canvas->DrawColor(color().ResolveToSkColor(view->GetColorProvider()));
  }
};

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
    case IDS_CROFFICE_PAGE_SETUP: return IDR_CROFFICE_TOOL_PAGE_SETUP;
    case IDS_CROFFICE_SUPERSCRIPT: return IDR_CROFFICE_TOOL_SUPERSCRIPT;
    case IDS_CROFFICE_SUBSCRIPT: return IDR_CROFFICE_TOOL_SUBSCRIPT;
    case IDS_CROFFICE_CURRENCY: return IDR_CROFFICE_TOOL_CURRENCY;
    case IDS_CROFFICE_INCREASE_DECIMALS: return IDR_CROFFICE_TOOL_INCREASE_DECIMALS;
    case IDS_CROFFICE_DECREASE_DECIMALS: return IDR_CROFFICE_TOOL_DECREASE_DECIMALS;
    case IDS_CROFFICE_ALIGN_TO_SLIDE: return IDR_CROFFICE_TOOL_ALIGN_TO_SLIDE;
    case IDS_CROFFICE_AUTOSUM: return IDR_CROFFICE_TOOL_AUTOSUM;
    case IDS_CROFFICE_PLAY_FROM_SLIDE: return IDR_CROFFICE_TOOL_PLAY_FROM_SLIDE;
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

ui::ColorId OfficeToolbarBackgroundColor(const views::View& view) {
  const auto* widget = view.GetWidget();
  const bool tinted = widget && widget->GetColorMode() == ui::ColorProviderKey::ColorMode::kLight &&
      widget->GetNativeTheme()->preferred_contrast() != ui::NativeTheme::PreferredContrast::kMore &&
      widget->GetForcedColors() == ui::ColorProviderKey::ForcedColors::kNone;
  return tinted ? ui::kColorSysSurface3 : ui::kColorSysBase;
}

void SetOfficeToolbarBackground(views::View* row) {
  row->SetBackground(std::make_unique<OfficeToolbarBackground>());
}

void ConfigureOfficeToolbarButton(views::Button* button, bool circular) {
  if (circular) views::InstallCircleHighlightPathGenerator(button);
  else views::InstallRoundRectHighlightPathGenerator(button, gfx::Insets(), 8);
  button->SetAnimateOnStateChange(true);
  button->SetAnimationDuration(base::Milliseconds(160));
  button->SetHasInkDropActionOnClick(true);
  auto* ink = views::InkDrop::Get(button->ink_drop_view());
  ink->SetMode(views::InkDropHost::InkDropMode::ON);
  // Keep feedback visible over the persistent fill of a checked formatting button.
  ink->SetLayerRegion(views::LayerRegion::kAbove);
  ink->SetBaseColor(ui::kColorSysPrimary);
  ink->SetVisibleOpacity(0.16f);
  ink->SetHighlightOpacity(0.09f);
  ink->GetInkDrop()->SetShowHighlightOnHover(true);
  ink->GetInkDrop()->SetShowHighlightOnFocus(true);
}

namespace {

bool UsesOriginalArtwork(int label) {
  switch (label) {
    case IDS_CROFFICE_NEW:
    case IDS_CROFFICE_OPEN:
    case IDS_CROFFICE_SAVE:
    case IDS_APP_CUT:
    case IDS_APP_COPY:
    case IDS_APP_PASTE:
    case IDS_CROFFICE_UNDO:
    case IDS_CROFFICE_REDO:
    case IDS_CROFFICE_PAGE_SETUP:
    case IDS_CROFFICE_INSERT_TABLE:
    case IDS_CROFFICE_CURRENCY:
    case IDS_CROFFICE_RECALCULATE:
    case IDS_CROFFICE_CANCEL:
    case IDS_CROFFICE_APPLY_INPUT:
    case IDS_CROFFICE_NAVIGATION:
    case IDS_CROFFICE_PREVIOUS:
    case IDS_CROFFICE_NEXT:
    case IDS_CROFFICE_PLAY_FROM_SLIDE:
      return true;
    default:
      return false;
  }
}

// Several elementary glyphs have a light paper face behind dark strokes.
// Use darkness as well as alpha so tinting preserves the marks on that face.
SkBitmap ToolbarGlyphMask(const SkBitmap& source, int height) {
  SkBitmap mask;
  mask.allocN32Pixels(source.width(), height);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < source.width(); ++x) {
      const SkColor pixel = source.getColor(x, y);
      const int coverage = std::min(255, 2 * (255 - color_utils::GetLuma(pixel)));
      *mask.getAddr32(x, y) = SkColorSetA(SK_ColorBLACK, (SkColorGetA(pixel) * coverage + 127) / 255);
    }
  }
  mask.setImmutable();
  return mask;
}

const gfx::ImageSkia& ToolbarArtwork(int label) {
  static base::NoDestructor<std::map<int, gfx::ImageSkia>> cache;
  auto [entry, inserted] = cache->try_emplace(label);
  if (!inserted) return entry->second;
  libcr::SvgIconCache icon(ui::ResourceBundle::GetSharedInstance().LoadDataResourceString(
      ToolbarIconResource(label)), gfx::SizeF(kOfficeIconSize, kOfficeIconSize));
  // The font and highlight buttons draw their current color below the glyph.
  const int height = label == IDS_CROFFICE_FONT_COLOR || label == IDS_CROFFICE_HIGHLIGHT ? 18 : kOfficeIconSize;
  for (int scale : {1, 2}) {
    const int size = scale * kOfficeIconSize;
    const auto image = icon.GetImageModel(gfx::Size(size, size));
    if (image.IsEmpty()) continue;
    const SkBitmap source = image.GetImage().AsBitmap();
    entry->second.AddRepresentation(gfx::ImageSkiaRep(
        UsesOriginalArtwork(label) ? source : ToolbarGlyphMask(source, height * scale), scale));
  }
  return entry->second;
}

gfx::ImageSkia ThemedToolImage(int label, ui::ColorId ink, const ui::ColorProvider* colors) {
  if (!colors) return {};
  const SkColor color = colors->GetColor(ink);
  static base::NoDestructor<base::LRUCache<std::pair<int, SkColor>, gfx::ImageSkia>> cache(128);
  const auto key = std::pair(label, color);
  auto found = cache->Get(key);
  if (found == cache->end())
    found = cache->Put(key, gfx::ImageSkiaOperations::CreateColorMask(ToolbarArtwork(label), color));
  return found->second;
}

}  // namespace

ui::ImageModel OfficeToolImage(int label, ui::ColorId ink) {
  const auto& image = ToolbarArtwork(label);
  if (image.isNull()) return {};
  if (UsesOriginalArtwork(label)) {
    return ui::ImageModel::FromImageSkia(ink == ui::kColorIconDisabled ?
        gfx::ImageSkiaOperations::CreateTransparentImage(image, 0.4) : image);
  }
  return ui::ImageModel::FromImageGenerator(base::BindRepeating(&ThemedToolImage, label, ink), image.size());
}

views::ImageButton* AddOfficeAction(views::View* row, int label, views::Button::PressedCallback callback) {
  auto* button = row->AddChildView(views::CreateVectorImageButton(std::move(callback)));
  ConfigureOfficeToolbarButton(button);
  button->SetImageModel(views::Button::STATE_NORMAL, OfficeToolImage(label));
  button->SetImageModel(views::Button::STATE_DISABLED, OfficeToolImage(label, ui::kColorIconDisabled));
  button->SetPreferredSize(gfx::Size(28, 28));
  button->SetRequestFocusOnPress(false);
  auto name = gfx::RemoveAccelerator(l10n_util::GetStringUTF16(label));
  button->SetTooltipText(name);
  button->GetViewAccessibility().SetName(name);
  return button;
}

void SetToolbarMenuArrowImages(views::MenuButton* button, int size) {
  button->SetImageModel(views::Button::STATE_NORMAL, ui::ImageModel::FromVectorIcon(
      vector_icons::kCaretDownOldIcon, ui::kColorIcon, size));
  button->SetImageModel(views::Button::STATE_DISABLED, ui::ImageModel::FromVectorIcon(
      vector_icons::kCaretDownOldIcon, ui::kColorIconDisabled, size));
}

views::MenuButton* AddToolbarMenuArrow(views::View* row, int label, views::Button::PressedCallback callback) {
  auto* button = row->AddChildView(std::make_unique<views::MenuButton>(std::move(callback)));
  ConfigureOfficeToolbarButton(button, /*circular=*/false);
  SetToolbarMenuArrowImages(button);
  button->SetPreferredSize(gfx::Size(16, kToolbarButtonSize));
  button->SetRequestFocusOnPress(false);
  const auto name = l10n_util::GetStringUTF16(label);
  button->GetViewAccessibility().SetName(name);
  button->SetTooltipText(name);
  return button;
}

namespace {
class SlideAlignmentMenu : public views::MenuButton, public ui::SimpleMenuModel::Delegate {
  METADATA_HEADER(SlideAlignmentMenu, views::MenuButton)
 public:
  explicit SlideAlignmentMenu(base::RepeatingCallback<void(int)> align)
      : MenuButton(base::BindRepeating(&SlideAlignmentMenu::Open, base::Unretained(this))),
        align_(std::move(align)) {
    ConfigureOfficeToolbarButton(this);
    SetRequestFocusOnPress(false);
    SetBorder(views::CreateEmptyBorder(gfx::Insets()));
    SetPreferredSize(gfx::Size(28, 28));
    SetHorizontalAlignment(gfx::ALIGN_CENTER);
    SetImageModel(STATE_NORMAL, OfficeToolImage(IDS_CROFFICE_ALIGN_TO_SLIDE));
    SetImageModel(STATE_DISABLED, OfficeToolImage(IDS_CROFFICE_ALIGN_TO_SLIDE, ui::kColorIconDisabled));
    const auto label = l10n_util::GetStringUTF16(IDS_CROFFICE_ALIGN_TO_SLIDE);
    GetViewAccessibility().SetName(label);
    SetTooltipText(label);
    for (int id : {IDS_CROFFICE_ALIGN_LEFT, IDS_CROFFICE_ALIGN_CENTER, IDS_CROFFICE_ALIGN_RIGHT,
                   IDS_CROFFICE_ALIGN_TOP, IDS_CROFFICE_ALIGN_MIDDLE, IDS_CROFFICE_ALIGN_BOTTOM}) {
      if (id == IDS_CROFFICE_ALIGN_TOP) menu_.AddSeparator(ui::NORMAL_SEPARATOR);
      menu_.AddItemWithIcon(id, l10n_util::GetStringUTF16(id), OfficeToolImage(id, ui::kColorMenuIcon));
    }
  }
  ~SlideAlignmentMenu() override = default;
 private:
  void Open(const ui::Event& event) {
    if (runner_ && runner_->IsRunning()) return;
    runner_ = std::make_unique<views::MenuRunner>(&menu_, views::MenuRunner::COMBOBOX);
    runner_->RunMenuAt(GetWidget(), button_controller(), GetBoundsInScreen(),
                       views::MenuAnchorPosition::kTopLeft, ui::GetMenuSourceTypeForEvent(event));
  }
  void ExecuteCommand(int id, int) override { align_.Run(id); }
  base::RepeatingCallback<void(int)> align_;
  ui::SimpleMenuModel menu_{this};
  std::unique_ptr<views::MenuRunner> runner_;
};
BEGIN_METADATA(SlideAlignmentMenu)
END_METADATA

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
    const bool arrow_only = !full_icon && (clear_label || label == IDS_CROFFICE_FONT_COLOR);
    ConfigureOfficeToolbarButton(this, !arrow_only);
    if (arrow_only) {
      SetPreferredSize(gfx::Size(16, kToolbarButtonSize));
      if (clear_label) {
        menu_.AddItemWithStringId(1, clear_label);
        menu_.AddSeparator(ui::NORMAL_SEPARATOR);
      }
      SetToolbarMenuArrowImages(this);
    } else {
      SetHorizontalAlignment(gfx::ALIGN_CENTER);
      SetBorder(views::CreateEmptyBorder(gfx::Insets()));
      SetImageModel(STATE_NORMAL, OfficeToolImage(label));
      SetImageModel(STATE_DISABLED, OfficeToolImage(label, ui::kColorIconDisabled));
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

views::MenuButton* AddSlideAlignmentMenu(views::View* row, base::RepeatingCallback<void(int)> align) {
  return row->AddChildView(std::make_unique<SlideAlignmentMenu>(std::move(align)));
}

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
