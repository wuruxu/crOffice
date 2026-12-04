#include "crOffice/sheet_toolbar.h"
#include "components/vector_icons/vector_icons.h"
#include "libcr/color_palette_view.h"
#include <algorithm>
#include <array>

#include "base/functional/bind.h"
#include "base/i18n/number_formatting.h"
#include "base/strings/utf_string_conversions.h"
#include "ui/views/background.h"
#include "ui/views/border.h"
#include "crOffice/grit/croffice_strings.h"
#include "crOffice/toolbar_controls.h"
#include "crOffice/toolbar_fonts.h"
#include "ui/views/controls/scroll_view.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/menu_source_utils.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/controls/button/menu_button.h"
#include "ui/views/controls/label.h"
#include "ui/views/controls/menu/menu_runner.h"
#include "ui/views/controls/textfield/textfield.h"
#include "ui/views/layout/box_layout.h"

namespace croffice {
namespace {

constexpr int kSheetToolbarRowHeight = 28;
constexpr int kFormulaVerticalPadding = 3;

class FormulaTextfield : public views::Textfield {
  METADATA_HEADER(FormulaTextfield, views::Textfield)
 public:
  FormulaTextfield() {
    SetExtraInsets(gfx::Insets::VH(kFormulaVerticalPadding - GetInsets().top(), 0));
  }

 private:
  gfx::Size CalculatePreferredSize(const views::SizeBounds& available) const override {
    auto size = views::Textfield::CalculatePreferredSize(available);
    size.set_height(std::max(kSheetToolbarRowHeight, GetFontList().GetHeight() + GetInsets().height()));
    return size;
  }
};

BEGIN_METADATA(FormulaTextfield)
END_METADATA

}  // namespace

SheetToolbar::SheetToolbar(base::RepeatingCallback<void(std::u16string_view)> edit,
                           base::RepeatingCallback<void(bool)> finish, base::RepeatingClosure recalculate,
                           base::RepeatingCallback<void(std::string_view)> aggregate,
                           base::RepeatingCallback<void(SheetTrack, double)> resize, base::RepeatingCallback<void(CellFormatCommand, const CharacterFormat&)> format)
    : edit_(std::move(edit)), finish_(std::move(finish)), resize_(std::move(resize)), format_(std::move(format)),
      aggregate_(std::move(aggregate)) {
  SetLayoutManager(std::make_unique<views::BoxLayout>(views::BoxLayout::Orientation::kVertical, gfx::Insets(), 2));
  auto* strip = AddChildView(std::make_unique<views::ScrollView>(views::ScrollView::ScrollWithLayers::kEnabled));
  strip->SetHorizontalScrollBarMode(views::ScrollView::ScrollBarMode::kHiddenButEnabled);
  strip->SetTreatAllScrollEventsAsHorizontal(true);
  strip->SetUseContentsPreferredSize(true);
  strip->ClipHeightTo(kSheetToolbarRowHeight, kSheetToolbarRowHeight);
  strip->SetBackgroundColor(std::nullopt);
  auto* formatting = strip->SetContents(std::make_unique<views::View>());
  formatting->SetLayoutManager(std::make_unique<views::BoxLayout>(views::BoxLayout::Orientation::kHorizontal, gfx::Insets(), 1));
  using C = CellFormatCommand;
  auto add = [&](C command, int label) {
    auto* button = AddOfficeAction(formatting, label, base::BindRepeating(format_, command, CharacterFormat{}));
    button->GetViewAccessibility().SetRole(ax::mojom::Role::kToggleButton);
    formats_.emplace(command, std::make_pair(label, button));
  };
  fonts_ = formatting->AddChildView(CreateToolbarFonts(base::BindRepeating(format_, C::kFont), 2, 818));
  AddToolbarDivider(formatting);
  add(C::kBold, IDS_CROFFICE_BOLD);
  add(C::kItalic, IDS_CROFFICE_ITALIC);
  add(C::kUnderline, IDS_CROFFICE_UNDERLINE);
  AddToolbarDivider(formatting);
  auto color = [&](int label, C command, int reset, std::optional<libcr::PaletteColor> initial) {
    auto pick = base::BindRepeating([](SheetToolbar* toolbar, C command, std::optional<libcr::PaletteColor> color) {
      CharacterFormat format;
      if (color) {
        format.rgb = color->rgb & 0xffffff;
        if (color->tag > 0 && toolbar->palette_) {
          const int index = color->tag - 1;
          format.sheet_theme = (*toolbar->palette_)[index / 10][index % 10].theme;
        }
      }
      toolbar->format_.Run(command, format);
    }, base::Unretained(this), command);
    return formatting->AddChildView(std::make_unique<libcr::ColorPaletteButton>(
        OfficeToolImage(label),
        ui::ImageModel::FromVectorIcon(vector_icons::kCaretDownOldIcon, ui::kColorIcon, 12),
        l10n_util::GetStringUTF16(label), libcr::PaletteReset{l10n_util::GetStringUTF16(reset),
            command == C::kFontColor ? std::optional<SkColor>(SK_ColorBLACK) : std::nullopt},
        l10n_util::GetStringUTF16(IDS_CROFFICE_MORE_COLORS), initial, std::move(pick),
        OfficeToolImage(label, ui::kColorIconDisabled),
        ui::ImageModel::FromVectorIcon(vector_icons::kCaretDownOldIcon, ui::kColorIconDisabled, 12)));
  };
  font_color_ = color(IDS_CROFFICE_FONT_COLOR, C::kFontColor, IDS_CROFFICE_AUTOMATIC_COLOR, libcr::PaletteColor{SK_ColorBLACK});
  fill_color_ = color(IDS_CROFFICE_CELL_BACKGROUND, C::kFill, IDS_CROFFICE_NO_FILL, libcr::PaletteColor{SK_ColorYELLOW});
  AddToolbarDivider(formatting);
  add(C::kLeft, IDS_CROFFICE_ALIGN_LEFT);
  add(C::kCenter, IDS_CROFFICE_ALIGN_CENTER);
  add(C::kRight, IDS_CROFFICE_ALIGN_RIGHT);
  AddToolbarDivider(formatting);
  add(C::kTop, IDS_CROFFICE_ALIGN_TOP);
  add(C::kMiddle, IDS_CROFFICE_ALIGN_MIDDLE);
  add(C::kBottom, IDS_CROFFICE_ALIGN_BOTTOM);
  add(C::kWrap, IDS_CROFFICE_WRAP_TEXT);
  AddToolbarDivider(formatting);
  auto number_action = [&](C command, int label) {
    return AddOfficeAction(formatting, label, base::BindRepeating(format_, command, CharacterFormat{}));
  };
  currency_ = number_action(C::kCurrency, IDS_CROFFICE_CURRENCY);
  add(C::kPercent, IDS_CROFFICE_PERCENT_FORMAT);
  add(C::kDecimal, IDS_CROFFICE_DECIMAL_FORMAT);
  add(C::kDate, IDS_CROFFICE_DATE_FORMAT);
  increase_decimals_ = number_action(C::kIncreaseDecimals, IDS_CROFFICE_INCREASE_DECIMALS);
  decrease_decimals_ = number_action(C::kDecreaseDecimals, IDS_CROFFICE_DECREASE_DECIMALS);
  auto menu_button = [&](int label, views::Button::PressedCallback callback) {
    auto* button = formatting->AddChildView(std::make_unique<views::MenuButton>(std::move(callback)));
    ConfigureOfficeToolbarButton(button);
    button->SetRequestFocusOnPress(false);
    button->SetHorizontalAlignment(gfx::ALIGN_CENTER);
    button->SetBorder(views::CreateEmptyBorder(gfx::Insets()));
    button->SetPreferredSize(gfx::Size(28, 28));
    button->SetImageModel(views::Button::STATE_NORMAL, OfficeToolImage(label));
    button->SetImageModel(views::Button::STATE_DISABLED, OfficeToolImage(label, ui::kColorIconDisabled));
    const auto name = l10n_util::GetStringUTF16(label);
    button->GetViewAccessibility().SetName(name);
    button->SetTooltipText(name);
    return button;
  };
  format_button_ = menu_button(IDS_CROFFICE_NUMBER_FORMAT, base::BindRepeating(&SheetToolbar::OpenFormats, base::Unretained(this)));
  AddToolbarDivider(formatting);
  row_button_ = menu_button(IDS_CROFFICE_ROW_HEIGHT, base::BindRepeating(&SheetToolbar::OpenSizes, base::Unretained(this), true));
  column_button_ = menu_button(IDS_CROFFICE_COLUMN_WIDTH, base::BindRepeating(&SheetToolbar::OpenSizes, base::Unretained(this), false));
  recalculate_ = AddOfficeAction(formatting, IDS_CROFFICE_RECALCULATE, std::move(recalculate));

  auto* formula = AddChildView(std::make_unique<views::View>());
  auto* layout = formula->SetLayoutManager(std::make_unique<views::BoxLayout>(
      views::BoxLayout::Orientation::kHorizontal, gfx::Insets(), 3));
  layout->set_cross_axis_alignment(views::LayoutAlignment::kCenter);
  address_ = formula->AddChildView(std::make_unique<views::Label>());
  address_->SetBorder(views::CreateRoundedRectBorder(1, 3, ui::kColorSysNeutralOutline));
  address_->SetPreferredSize(gfx::Size(76,
      std::max(kToolbarButtonSize, address_->GetLineHeight() + address_->GetInsets().height())));
  cancel_ = AddOfficeAction(formula, IDS_CROFFICE_CANCEL, base::BindRepeating(finish_, false));
  accept_ = AddOfficeAction(formula, IDS_CROFFICE_APPLY_INPUT, base::BindRepeating(finish_, true));
  sum_ = AddOfficeAction(formula, IDS_CROFFICE_AUTOSUM, base::BindRepeating(aggregate_, std::string_view("SUM")));
  aggregates_ = AddToolbarMenuArrow(formula, IDS_CROFFICE_AGGREGATES,
      base::BindRepeating(&SheetToolbar::OpenAggregates, base::Unretained(this)));
  input_ = formula->AddChildView(std::make_unique<FormulaTextfield>());
  input_->SetDefaultWidthInChars(16);
  input_->set_controller(this);
  auto name = l10n_util::GetStringUTF16(IDS_CROFFICE_FORMULA_BAR);
  input_->GetViewAccessibility().SetName(name);
  input_->SetTooltipText(name);
  layout->SetFlexForView(input_, 1);
}

SheetToolbar::~SheetToolbar() = default;

bool SheetToolbar::IsFormulaAction(const views::View* view) const {
  return view == accept_ || view == cancel_;
}

void SheetToolbar::Update(size_t sheet, std::optional<CellAddress> address, std::u16string_view input, bool editable,
                         bool recalculate, std::optional<SheetTrack> row, std::optional<SheetTrack> column,
                         const CellStyle* style, std::string_view decimal_format, bool editing, std::string_view normal_font, double normal_points, const SheetThemePalette& palette) {
  address_->SetText(address ? base::ASCIIToUTF16(address->Name()) : std::u16string());
  const auto location = address ? std::optional(std::pair(sheet, *address)) : std::nullopt;
  if (!input_->IsIMEComposing() && (location_ != location || input_->GetText() != input)) {
    input_->SetText(input);
    input_->ClearEditHistory();
  }
  if (location_ != location || !style) {
    font_color_->ClosePalette();
    fill_color_->ClosePalette();
  }
  if (palette_ != palette) {
    palette_ = palette;
    libcr::PaletteGroup theme{l10n_util::GetStringUTF16(IDS_CROFFICE_THEME_COLORS), {}};
    for (size_t shade = 0; shade < palette.size(); ++shade) {
      for (size_t slot = 0; slot < palette[shade].size(); ++slot) {
        if (auto rgb = palette[shade][slot].rgb)
          theme.colors.push_back({SK_ColorBLACK | *rgb, static_cast<int>(1 + shade * 10 + slot)});
      }
    }
    libcr::PaletteGroup standard{l10n_util::GetStringUTF16(IDS_CROFFICE_STANDARD_COLORS), {}};
    for (uint32_t rgb : {0xc00000, 0xff0000, 0xffc000, 0xffff00, 0x92d050,
                         0x00b050, 0x00b0f0, 0x0070c0, 0x002060, 0x7030a0})
      standard.colors.push_back({SK_ColorBLACK | rgb});
    font_color_->SetGroups({theme, standard});
    fill_color_->SetGroups({std::move(theme), std::move(standard)});
  }
  auto current = [&](std::optional<uint32_t> rgb, std::optional<SheetThemeColor> reference)
      -> std::optional<libcr::PaletteColor> {
    if (!rgb) return {};
    if (reference) {
      for (size_t shade = 0; shade < palette.size(); ++shade) {
        const int slot = reference->slot;
        if (slot >= 0 && slot < 10 && palette[shade][slot].rgb == rgb)
          return libcr::PaletteColor{SK_ColorBLACK | *rgb, static_cast<int>(1 + shade * 10 + slot)};
      }
    }
    return libcr::PaletteColor{SK_ColorBLACK | *rgb};
  };
  if (style) {
    font_color_->SetCurrent(current(style->appearance.foreground, style->font_theme));
    fill_color_->SetCurrent(current(style->appearance.fill, style->fill_theme));
  }
  location_ = location;
  input_->SetReadOnly(!editable);
  sum_->SetEnabled(editable && !editing);
  aggregates_->SetEnabled(editable && !editing);
  recalculate_->SetEnabled(recalculate);
  accept_->SetEnabled(editable && editing);
  cancel_->SetEnabled(editable && editing);
  fonts_->SetEnabled(style != nullptr);
  fonts_->Update(style ? base::UTF8ToUTF16(style->font_name.empty() ? normal_font : std::string_view(style->font_name)) : std::u16string(),
                 false, style ? (style->font_points ? style->font_points : normal_points) : 0, false);
  font_color_->SetEnabled(style != nullptr);
  fill_color_->SetEnabled(style != nullptr);
  number_format_ = style ? std::optional(style->number_format) : std::nullopt;
  format_button_->SetEnabled(style != nullptr);
  using C = CellFormatCommand;
  auto update = [&](C command, bool checked) {
    const auto& [label, button] = formats_.at(command);
    button->SetEnabled(style != nullptr);
    if (checked != (button->background() != nullptr)) {
      button->SetBackground(checked ? views::CreatePillBackground(ui::kColorSysSecondaryContainer) : nullptr);
      button->SetImageModel(views::Button::STATE_NORMAL, OfficeToolImage(label,
          checked ? ui::kColorSysOnSecondaryContainer : ui::kColorIcon));
    }
    button->GetViewAccessibility().SetCheckedState(checked ? ax::mojom::CheckedState::kTrue : ax::mojom::CheckedState::kFalse);
  };
  update(C::kBold, style && style->appearance.bold.value_or(false));
  update(C::kItalic, style && style->appearance.italic.value_or(false));
  update(C::kUnderline, style && style->underline != SheetUnderline::kNone);
  update(C::kLeft, style && style->horizontal == "left");
  update(C::kCenter, style && style->horizontal == "center");
  update(C::kRight, style && style->horizontal == "right");
  update(C::kTop, style && style->vertical == "top");
  update(C::kMiddle, style && style->vertical == "center");
  update(C::kBottom, style && (style->vertical.empty() || style->vertical == "bottom"));
  update(C::kWrap, style && style->wrap_text);
  currency_->SetEnabled(style != nullptr);
  increase_decimals_->SetEnabled(OfficeDocument::AdjustDecimalPlaces(decimal_format, true).has_value());
  decrease_decimals_->SetEnabled(OfficeDocument::AdjustDecimalPlaces(decimal_format, false).has_value());
  update(C::kPercent, number_format_ == 9 || number_format_ == 10 || decimal_format.ends_with('%'));
  update(C::kDecimal, number_format_ == 2);
  update(C::kDate, number_format_ == 14);
  row_ = row;
  column_ = column;
  row_button_->SetEnabled(row.has_value());
  column_button_->SetEnabled(column.has_value());
}

void SheetToolbar::OnAfterUserAction(views::Textfield* sender) {
  if (!sender->GetReadOnly() && !sender->IsIMEComposing()) edit_.Run(sender->GetText());
}

bool SheetToolbar::HandleKeyEvent(views::Textfield* sender, const ui::KeyEvent& key) {
  if (key.type() != ui::EventType::kKeyPressed || sender->IsIMEComposing()) return false;
  if (key.key_code() != ui::VKEY_RETURN && key.key_code() != ui::VKEY_ESCAPE) return false;
  finish_.Run(key.key_code() == ui::VKEY_RETURN);
  return true;
}

void SheetToolbar::OpenSizes(bool rows, const ui::Event& event) {
  if (runner_ && runner_->IsRunning()) return;
  menu_track_ = rows ? row_ : column_;
  if (!menu_track_) return;
  runner_.reset();
  sizes_.Clear();
  constexpr std::array heights = {12, 15, 18, 24, 30, 48};
  constexpr std::array widths = {8, 10, 12, 16, 24, 32};
  for (int value : rows ? heights : widths)
    sizes_.AddItem(value, base::FormatNumber(value));
  auto* button = rows ? row_button_.get() : column_button_.get();
  runner_ = std::make_unique<views::MenuRunner>(&sizes_, views::MenuRunner::COMBOBOX);
  runner_->RunMenuAt(GetWidget(), button->button_controller(), button->GetBoundsInScreen(),
                     views::MenuAnchorPosition::kTopLeft, ui::GetMenuSourceTypeForEvent(event));
}

namespace {
constexpr int kFormatMenuBase = 100;
constexpr int kAggregateMenuBase = 200;
constexpr std::array<std::string_view, 5> kAggregates = {"SUM", "AVERAGE", "COUNT", "MIN", "MAX"};
}

void SheetToolbar::OpenAggregates(const ui::Event& event) {
  if (runner_ && runner_->IsRunning()) return;
  runner_.reset();
  sizes_.Clear();
  menu_track_.reset();
  for (size_t i = 0; i < kAggregates.size(); ++i)
    sizes_.AddItem(kAggregateMenuBase + i, base::ASCIIToUTF16(kAggregates[i]));
  runner_ = std::make_unique<views::MenuRunner>(&sizes_, views::MenuRunner::COMBOBOX);
  runner_->RunMenuAt(GetWidget(), aggregates_->button_controller(), aggregates_->GetBoundsInScreen(),
                     views::MenuAnchorPosition::kTopLeft, ui::GetMenuSourceTypeForEvent(event));
}

void SheetToolbar::OpenFormats(const ui::Event& event) {
  if (!number_format_ || (runner_ && runner_->IsRunning())) return;
  runner_.reset();
  sizes_.Clear();
  menu_track_.reset();
  sizes_.AddCheckItemWithStringId(kFormatMenuBase, IDS_CROFFICE_GENERAL);
  sizes_.AddCheckItemWithStringId(kFormatMenuBase + 2, IDS_CROFFICE_DECIMAL_FORMAT);
  sizes_.AddCheckItemWithStringId(kFormatMenuBase + 9, IDS_CROFFICE_PERCENT_FORMAT);
  sizes_.AddCheckItemWithStringId(kFormatMenuBase + 14, IDS_CROFFICE_DATE_FORMAT);
  runner_ = std::make_unique<views::MenuRunner>(&sizes_, views::MenuRunner::COMBOBOX);
  runner_->RunMenuAt(GetWidget(), format_button_->button_controller(), format_button_->GetBoundsInScreen(),
                     views::MenuAnchorPosition::kTopLeft, ui::GetMenuSourceTypeForEvent(event));
}

bool SheetToolbar::IsCommandIdChecked(int id) const {
  return id >= kFormatMenuBase && number_format_ == id - kFormatMenuBase;
}

void SheetToolbar::ExecuteCommand(int id, int) {
  if (id >= kAggregateMenuBase && static_cast<size_t>(id - kAggregateMenuBase) < kAggregates.size()) {
    if (aggregates_->GetEnabled()) aggregate_.Run(kAggregates[id - kAggregateMenuBase]);
  } else if (id >= kFormatMenuBase && number_format_) {
    switch (id - kFormatMenuBase) {
      case 0: format_.Run(CellFormatCommand::kGeneral, {}); break;
      case 2: format_.Run(CellFormatCommand::kDecimal, {}); break;
      case 9: format_.Run(CellFormatCommand::kPercent, {}); break;
      case 14: format_.Run(CellFormatCommand::kDate, {}); break;
    }
  } else if (menu_track_ && (menu_track_ == row_ || menu_track_ == column_))
    resize_.Run(*menu_track_, id);
}

BEGIN_METADATA(SheetToolbar)
END_METADATA

}  // namespace croffice
