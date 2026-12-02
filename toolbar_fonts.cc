#include "crOffice/toolbar_fonts.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "base/functional/bind.h"
#include "base/i18n/number_formatting.h"
#include "base/i18n/rtl.h"
#include "base/no_destructor.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "components/vector_icons/vector_icons.h"
#include "crOffice/grit/croffice_strings.h"
#include "crOffice/toolbar_controls.h"
#include "crOffice/word_layout.h"
#include "third_party/icu/source/i18n/unicode/numfmt.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/menu_source_utils.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/menus/simple_menu_model.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/border.h"
#include "ui/views/controls/button/menu_button.h"
#include "ui/views/controls/menu/menu_runner.h"
#include "ui/views/controls/textfield/textfield.h"
#include "ui/views/controls/textfield/textfield_controller.h"
#include "ui/views/layout/box_layout.h"

namespace croffice {
BEGIN_METADATA(ToolbarFonts)
END_METADATA

namespace {
using l10n_util::GetStringUTF16;

constexpr std::array kNamedHalfPoints = {84, 72, 52, 48, 44, 36, 32, 30, 28, 24, 21, 18, 15, 13, 11, 10};

const std::vector<std::u16string>& NamedSizes() {
  static const base::NoDestructor<std::vector<std::u16string>> names([] {
    if (base::i18n::GetConfiguredLocale().starts_with("zh")) {
      auto labels = base::SplitString(GetStringUTF16(IDS_CROFFICE_NAMED_FONT_SIZES), u"|",
                                      base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
      if (labels.size() == kNamedHalfPoints.size()) return labels;
    }
    return std::vector<std::u16string>();
  }());
  return *names;
}

std::u16string SizeText(int half_points) {
  const auto& names = NamedSizes();
  for (size_t i = 0; i < names.size(); ++i)
    if (half_points == kNamedHalfPoints[i]) return names[i];
  return base::FormatDouble(half_points / 2.0, 0, 1);
}

std::optional<int> ParseSize(std::u16string_view text, int min_half_points, int max_half_points) {
  const auto& names = NamedSizes();
  for (size_t i = 0; i < names.size(); ++i)
    if (text == names[i]) return kNamedHalfPoints[i];
  UErrorCode error = U_ZERO_ERROR;
  std::unique_ptr<icu::NumberFormat> formatter(icu::NumberFormat::createInstance(error));
  if (U_FAILURE(error)) return {};
  formatter->setGroupingUsed(false);
  icu::Formattable number;
  icu::ParsePosition position(0);
  formatter->parse(icu::UnicodeString(text.data(), text.size()), number, position);
  double half_points = number.getDouble(error) * 2;
  if (U_FAILURE(error) || position.getIndex() != static_cast<int>(text.size()) ||
      !std::isfinite(half_points) || half_points < min_half_points || half_points > max_half_points ||
      half_points != std::floor(half_points)) return {};
  return static_cast<int>(half_points);
}

// Accept a complete value on Enter or menu selection. Intermediate text must
// never enter document history or move focus out of the input field.
class FormatPicker : public views::View, public views::TextfieldController,
                     public ui::SimpleMenuModel::Delegate, public views::ViewObserver {
  METADATA_HEADER(FormatPicker, views::View)
 public:
  FormatPicker(int id, int width, base::RepeatingCallback<bool(std::u16string_view)> commit,
               base::RepeatingCallback<void(bool)> step = {})
      : id_(id), commit_(std::move(commit)), step_(std::move(step)) {
    const auto name = GetStringUTF16(id);
    SetPreferredSize(gfx::Size(width, 28));
    auto* layout = SetLayoutManager(std::make_unique<views::BoxLayout>(views::BoxLayout::Orientation::kHorizontal));
    entry_ = AddChildView(std::make_unique<views::Textfield>());
    entry_->GetViewAccessibility().SetName(name);
    entry_->SetTooltipText(name);
    entry_->SetBorder(views::CreateEmptyBorder(gfx::Insets::VH(0, 5)));
    entry_->set_controller(this);
    entry_->AddObserver(this);
    layout->SetFlexForView(entry_, 1);
    arrow_ = AddChildView(std::make_unique<views::MenuButton>(
        base::BindRepeating(&FormatPicker::Open, base::Unretained(this))));
    ConfigureOfficeToolbarButton(arrow_, /*circular=*/false);
    arrow_->SetPreferredSize(gfx::Size(23, 26));
    arrow_->GetViewAccessibility().SetName(name);
    arrow_->SetTooltipText(name);
    arrow_->SetImageModel(views::Button::STATE_NORMAL,
        ui::ImageModel::FromVectorIcon(vector_icons::kCaretDownOldIcon, ui::kColorIcon, 14));
    SetBorder(views::CreateRoundedRectBorder(1, 3, ui::kColorSysNeutralOutline));
  }
  ~FormatPicker() override { entry_->RemoveObserver(this); }
  void ShowValue(std::u16string value, bool mixed) {
    value_ = std::move(value);
    if (!entry_->HasFocus() && entry_->GetText() != value_) entry_->SetText(value_);
    auto placeholder = GetStringUTF16(mixed ? IDS_CROFFICE_MIXED : id_);
    if (entry_->GetPlaceholderText() != placeholder) entry_->SetPlaceholderText(placeholder);
  }
 private:
  bool HandleKeyEvent(views::Textfield* field, const ui::KeyEvent& key) override {
    if (key.type() != ui::EventType::kKeyPressed || field->IsIMEComposing()) return false;
    if (key.key_code() == ui::VKEY_ESCAPE) {
      field->SetText(value_);
      field->SetInvalid(false);
      return true;
    }
    if (key.key_code() != ui::VKEY_RETURN) return false;
    const std::u16string text(base::TrimWhitespace(field->GetText(), base::TRIM_ALL));
    field->SetInvalid(!commit_.Run(text));
    return true;
  }
  void OnViewBlurred(views::View*) override {
    entry_->SetInvalid(false);
    if (entry_->GetText() != value_) entry_->SetText(value_);
  }
  void Open(const ui::Event& event) {
    if (runner_ && runner_->IsRunning()) return;
    runner_.reset();
    menu_.Clear();
    if (id_ == IDS_CROFFICE_FONT) {
      for (const auto& family : InstalledWordFontFamilies()) menu_.AddItem(menu_.GetItemCount() + 1, family);
      if (menu_.GetItemCount() == 0) return;
    } else {
      if (step_ && !value_.empty()) {
        menu_.AddItemWithStringId(kGrow, IDS_CROFFICE_GROW_FONT);
        menu_.AddItemWithStringId(kShrink, IDS_CROFFICE_SHRINK_FONT);
        menu_.AddSeparator(ui::NORMAL_SEPARATOR);
      }
      for (const auto& name : NamedSizes()) menu_.AddItem(menu_.GetItemCount() + 1, name);
      if (!NamedSizes().empty()) menu_.AddSeparator(ui::NORMAL_SEPARATOR);
      for (int size : {12, 14, 16, 18, 20, 21, 22, 24, 26, 28, 30, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 108, 120, 144})
        menu_.AddItem(menu_.GetItemCount() + 1, base::FormatDouble(size / 2.0, 0, 1));
    }
    runner_ = std::make_unique<views::MenuRunner>(&menu_, views::MenuRunner::COMBOBOX);
    runner_->RunMenuAt(GetWidget(), arrow_->button_controller(), GetBoundsInScreen(),
                       views::MenuAnchorPosition::kTopLeft, ui::GetMenuSourceTypeForEvent(event));
  }
  static constexpr int kGrow = 1000, kShrink = 1001;
  void ExecuteCommand(int command, int) override {
    if (step_ && (command == kGrow || command == kShrink)) step_.Run(command == kGrow);
    else commit_.Run(menu_.GetLabelAt(command - 1));
  }
  const int id_;
  base::RepeatingCallback<bool(std::u16string_view)> commit_;
  base::RepeatingCallback<void(bool)> step_;
  std::u16string value_;
  raw_ptr<views::Textfield> entry_;
  raw_ptr<views::MenuButton> arrow_;
  ui::SimpleMenuModel menu_{this};
  std::unique_ptr<views::MenuRunner> runner_;
};
BEGIN_METADATA(FormatPicker)
END_METADATA

class Fonts : public ToolbarFonts {
  METADATA_HEADER(Fonts, ToolbarFonts)
 public:
  Fonts(base::RepeatingCallback<void(const CharacterFormat&)> apply, int min_half_points, int max_half_points,
        base::RepeatingCallback<void(bool)> step_size)
      : apply_(std::move(apply)), min_half_points_(min_half_points), max_half_points_(max_half_points) {
    SetLayoutManager(std::make_unique<views::BoxLayout>(views::BoxLayout::Orientation::kHorizontal, gfx::Insets(), 2));
    font_ = AddChildView(std::make_unique<FormatPicker>(IDS_CROFFICE_FONT, 152,
        base::BindRepeating(&Fonts::Font, base::Unretained(this))));
    size_ = AddChildView(std::make_unique<FormatPicker>(IDS_CROFFICE_FONT_SIZE, 66,
        base::BindRepeating(&Fonts::Size, base::Unretained(this)), std::move(step_size)));
  }
  void Update(std::u16string family, bool mixed_family, double points, bool mixed_size) override {
    font_->ShowValue(std::move(family), mixed_family);
    std::u16string size;
    if (points && !mixed_size) size = points * 2 == std::floor(points * 2)
        ? SizeText(static_cast<int>(points * 2)) : base::FormatDouble(points, 0, 2);
    size_->ShowValue(std::move(size), mixed_size);
  }
 private:
  bool Font(std::u16string_view value) {
    if (value.empty() || value.size() > 255 || std::ranges::any_of(value, [](char16_t ch) {
          return ch < 0x20 || ch == 0xfffe || ch == 0xffff;
        })) return false;
    apply_.Run({.family = base::UTF16ToUTF8(value)});
    return true;
  }
  bool Size(std::u16string_view value) {
    auto hp = ParseSize(value, min_half_points_, max_half_points_);
    if (hp) apply_.Run({.half_points = hp});
    return hp.has_value();
  }
  base::RepeatingCallback<void(const CharacterFormat&)> apply_;
  const int min_half_points_, max_half_points_;
  raw_ptr<FormatPicker> font_, size_;
};
BEGIN_METADATA(Fonts)
END_METADATA
}  // namespace

std::unique_ptr<ToolbarFonts> CreateToolbarFonts(base::RepeatingCallback<void(const CharacterFormat&)> apply,
                                                int min_half_points, int max_half_points,
                                                base::RepeatingCallback<void(bool)> step_size) {
  return std::make_unique<Fonts>(std::move(apply), min_half_points, max_half_points, std::move(step_size));
}
}  // namespace croffice
