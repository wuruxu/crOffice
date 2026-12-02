#include "crOffice/writer_toolbar.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "base/functional/bind.h"
#include "base/i18n/number_formatting.h"
#include "base/strings/utf_string_conversions.h"
#include "cc/paint/paint_flags.h"
#include "components/vector_icons/vector_icons.h"
#include "crOffice/grit/croffice_strings.h"
#include "crOffice/word_layout.h"
#include "crOffice/toolbar_controls.h"
#include "crOffice/toolbar_fonts.h"
#include "base/strings/string_number_conversions.h"
#include "third_party/icu/source/common/unicode/utf16.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/menu_source_utils.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/color/color_provider.h"
#include "ui/gfx/canvas.h"
#include "ui/menus/simple_menu_model.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/border.h"
#include "ui/views/controls/button/menu_button.h"
#include "ui/views/controls/menu/menu_runner.h"
#include "ui/views/controls/separator.h"
#include "ui/views/controls/textfield/textfield.h"
#include "ui/views/layout/box_layout.h"

namespace croffice {
BEGIN_METADATA(WriterToolbar)
END_METADATA

namespace {
using l10n_util::GetStringUTF16;
using Checked = ax::mojom::CheckedState;

class FormatButton : public views::Button {
  METADATA_HEADER(FormatButton, views::Button)
 public:
  FormatButton(int id, base::RepeatingClosure action) : views::Button(std::move(action)), image_(OfficeToolImage(id)) {
    SetPreferredSize(gfx::Size(28, 28));
    SetRequestFocusOnPress(false);
    SetTooltipText(GetStringUTF16(id));
    GetViewAccessibility().SetName(GetStringUTF16(id));
    if (id != IDS_CROFFICE_FONT_COLOR) {
      GetViewAccessibility().SetRole(ax::mojom::Role::kToggleButton);
      GetViewAccessibility().SetCheckedState(Checked::kFalse);
    }
  }
  void SetChecked(Checked checked) {
    if (checked_ == checked) return;
    checked_ = checked;
    GetViewAccessibility().SetCheckedState(checked);
    SchedulePaint();
  }
  void SetSwatch(uint32_t rgb) {
    swatch_ = SkColorSetA(rgb, 255);
    SchedulePaint();
  }
  Checked checked() const { return checked_; }
 private:
  void PaintButtonContents(gfx::Canvas* canvas) override {
    const auto* colors = GetColorProvider();
    const bool active = checked_ == Checked::kTrue;
    if (active || GetState() == STATE_HOVERED || GetState() == STATE_PRESSED) {
      cc::PaintFlags paint;
      paint.setAntiAlias(true);
      paint.setColor(colors->GetColor(active ? ui::kColorSysSecondaryContainer : ui::kColorSysStateHoverOnSubtle));
      canvas->DrawRoundRect(GetLocalBounds(), 3, paint);
    }
    auto ink = colors->GetColor(GetEnabledInViewsSubtree() ? ui::kColorIcon : ui::kColorIconDisabled);
    const int x = (width() - kOfficeIconSize) / 2;
    const int y = (height() - kOfficeIconSize) / 2;
    canvas->DrawImageInt(image_, x, y, GetEnabledInViewsSubtree() ? 255 : 102);
    if (swatch_) canvas->FillRect(gfx::Rect(x + 2, y + 20, 20, 3), GetEnabledInViewsSubtree() ? *swatch_ : ink);
    if (checked_ == Checked::kMixed) canvas->FillRect(gfx::Rect(width()/2 - 4, height() - 3, 8, 1), ink);
  }
  gfx::ImageSkia image_;
  std::optional<SkColor> swatch_;
  Checked checked_ = Checked::kFalse;
};
BEGIN_METADATA(FormatButton)
END_METADATA

class ParagraphMenu : public views::MenuButton, public ui::SimpleMenuModel::Delegate {
  METADATA_HEADER(ParagraphMenu, views::MenuButton)
 public:
  ParagraphMenu(int label, base::RepeatingCallback<void(std::string)> choose)
      : MenuButton(base::BindRepeating(&ParagraphMenu::Open, base::Unretained(this))),
        choose_(std::move(choose)) {
    const auto name = GetStringUTF16(label);
    SetTooltipText(name);
    GetViewAccessibility().SetName(name);
    SetRequestFocusOnPress(false);
    SetBorder(views::CreateEmptyBorder(gfx::Insets()));
    SetHorizontalAlignment(gfx::ALIGN_CENTER);
    if (label == IDS_CROFFICE_UNDERLINE) {
      SetImageModel(STATE_NORMAL, ui::ImageModel::FromVectorIcon(vector_icons::kCaretDownOldIcon, ui::kColorIcon, 12));
      SetPreferredSize(gfx::Size(14, 28));
      choices_ = {{"single", GetStringUTF16(IDS_CROFFICE_UNDERLINE_SINGLE)},
                  {"double", GetStringUTF16(IDS_CROFFICE_UNDERLINE_DOUBLE)},
                  {"words", GetStringUTF16(IDS_CROFFICE_UNDERLINE_WORDS)},
                  {"none", GetStringUTF16(IDS_CROFFICE_UNDERLINE_NONE)}};
    } else if (label == IDS_CROFFICE_LINE_SPACING) {
      SetImageModel(STATE_NORMAL, ui::ImageModel::FromImageSkia(OfficeToolImage(label)));
      SetPreferredSize(gfx::Size(28, 28));
      for (int spacing : {240, 276, 360, 480})
        choices_.emplace_back(base::NumberToString(spacing), base::FormatDouble(spacing / 240.0, 0, 2));
    } else {
      SetPreferredSize(gfx::Size(132, 28));
      SetImageModel(STATE_NORMAL, ui::ImageModel::FromVectorIcon(vector_icons::kCaretDownOldIcon, ui::kColorIcon, 12));
      SetHorizontalAlignment(gfx::ALIGN_RIGHT);
      SetBorder(views::CreateRoundedRectBorder(1, 3, ui::kColorSysNeutralOutline));
    }
  }
  ~ParagraphMenu() override = default;
  void SetStyles(const std::map<std::string, std::string>& names) {
    if (runner_ && runner_->IsRunning()) runner_->Cancel();
    displayed_style_.reset();
    choices_.clear();
    for (const auto& [id, name] : names)
      choices_.emplace_back(id, base::UTF8ToUTF16(name));
    std::ranges::stable_sort(choices_, {}, &decltype(choices_)::value_type::second);
  }
  void ShowStyle(std::string_view id) {
    if (displayed_style_ && *displayed_style_ == id) return;
    displayed_style_.emplace(id);
    auto it = std::ranges::find(choices_, id, &decltype(choices_)::value_type::first);
    SetText(it == choices_.end() ? GetStringUTF16(IDS_CROFFICE_PARAGRAPH_STYLE) : it->second);
  }
  bool HasChoices() const { return !choices_.empty(); }
 private:
  void Open(const ui::Event& event) {
    if (runner_ && runner_->IsRunning()) return;
    runner_.reset();
    menu_.Clear();
    for (const auto& [id, name] : choices_) menu_.AddItem(menu_.GetItemCount() + 1, name);
    runner_ = std::make_unique<views::MenuRunner>(&menu_, views::MenuRunner::COMBOBOX);
    runner_->RunMenuAt(GetWidget(), button_controller(), GetBoundsInScreen(),
                       views::MenuAnchorPosition::kTopLeft, ui::GetMenuSourceTypeForEvent(event));
  }
  void ExecuteCommand(int id, int) override {
    if (id > 0 && static_cast<size_t>(id) <= choices_.size()) choose_.Run(choices_[id - 1].first);
  }
  std::optional<std::string> displayed_style_;
  std::vector<std::pair<std::string, std::u16string>> choices_;
  base::RepeatingCallback<void(std::string)> choose_;
  ui::SimpleMenuModel menu_{this};
  std::unique_ptr<views::MenuRunner> runner_;
};
BEGIN_METADATA(ParagraphMenu)
END_METADATA

// The first value is retained until a different value occurs in the selection.
template <typename T> struct CommonValue {
  std::optional<T> value;
  bool mixed = false;
  void Add(T next) {
    if (!value) value = next;
    else if (*value != next) mixed = true;
  }
};

class Toolbar : public WriterToolbar {
  METADATA_HEADER(Toolbar, WriterToolbar)
 public:
  Toolbar(base::RepeatingCallback<void(const CharacterFormat&)> apply,
          base::RepeatingCallback<void(std::string)> align,
    base::RepeatingCallback<void(std::string)> style,
    base::RepeatingCallback<void(int, int)> paragraph)
      : apply_(std::move(apply)) {
    SetLayoutManager(std::make_unique<views::BoxLayout>(views::BoxLayout::Orientation::kHorizontal, gfx::Insets(), 2));
    style_ = AddChildView(std::make_unique<ParagraphMenu>(IDS_CROFFICE_PARAGRAPH_STYLE, std::move(style)));
    fonts_ = AddChildView(CreateToolbarFonts(apply_));
    grow_ = AddOfficeAction(this, IDS_CROFFICE_GROW_FONT, base::BindRepeating(&Toolbar::StepSize, base::Unretained(this), true));
    shrink_ = AddOfficeAction(this, IDS_CROFFICE_SHRINK_FONT, base::BindRepeating(&Toolbar::StepSize, base::Unretained(this), false));
    AddToolbarDivider(this);
    bold_ = AddChildView(std::make_unique<FormatButton>(IDS_CROFFICE_BOLD,
        base::BindRepeating(&Toolbar::ToggleBold, base::Unretained(this))));
    italic_ = AddChildView(std::make_unique<FormatButton>(IDS_CROFFICE_ITALIC,
        base::BindRepeating(&Toolbar::ToggleItalic, base::Unretained(this))));
    underline_ = AddChildView(std::make_unique<FormatButton>(IDS_CROFFICE_UNDERLINE,
        base::BindRepeating(&Toolbar::ToggleUnderline, base::Unretained(this))));
    AddChildView(std::make_unique<ParagraphMenu>(IDS_CROFFICE_UNDERLINE,
        base::BindRepeating([](base::RepeatingCallback<void(const CharacterFormat&)> apply, std::string value) {
          apply.Run({.underline = Run::ParseUnderline(value)});
        }, apply_)));
    strike_ = AddChildView(std::make_unique<FormatButton>(IDS_CROFFICE_STRIKE,
        base::BindRepeating(&Toolbar::ToggleStrike, base::Unretained(this))));
    color_ = AddChildView(std::make_unique<FormatButton>(IDS_CROFFICE_FONT_COLOR,
        base::BindRepeating(&Toolbar::ApplyColor, base::Unretained(this))));
    color_->SetSwatch(last_color_);
    AddToolbarPalette(this, IDS_CROFFICE_FONT_COLOR, 0,
        base::BindRepeating(&Toolbar::ChooseColor, base::Unretained(this)));
    highlight_ = AddChildView(std::make_unique<FormatButton>(IDS_CROFFICE_HIGHLIGHT,
        base::BindRepeating(&Toolbar::ToggleHighlight, base::Unretained(this))));
    highlight_->SetSwatch(last_highlight_);
    AddToolbarPalette(this, IDS_CROFFICE_HIGHLIGHT, IDS_CROFFICE_CLEAR_HIGHLIGHT,
        base::BindRepeating(&Toolbar::ChooseHighlight, base::Unretained(this)));
    AddToolbarDivider(this);
    for (size_t i = 0; i < aligns_.size(); ++i) {
      constexpr std::array ids = {IDS_CROFFICE_ALIGN_LEFT, IDS_CROFFICE_ALIGN_CENTER, IDS_CROFFICE_ALIGN_RIGHT, IDS_CROFFICE_ALIGN_JUSTIFIED};
      aligns_[i] = AddChildView(std::make_unique<FormatButton>(ids[i], base::BindRepeating(align, std::string(kAlignment[i]))));
    }
    auto add = [&](int id) {
      word_actions_.push_back(AddOfficeAction(this, id, base::BindRepeating(paragraph, id, 0)));
    };
    word_actions_.push_back(AddToolbarDivider(this));
    add(IDS_CROFFICE_INCREASE_INDENT);
    add(IDS_CROFFICE_DECREASE_INDENT);
    word_actions_.push_back(AddToolbarDivider(this));
    word_actions_.push_back(AddChildView(std::make_unique<ParagraphMenu>(IDS_CROFFICE_LINE_SPACING,
        base::BindRepeating([](base::RepeatingCallback<void(int, int)> apply, std::string value) {
          int spacing;
          if (base::StringToInt(value, &spacing)) apply.Run(IDS_CROFFICE_LINE_SPACING, spacing);
        }, paragraph))));
    add(IDS_CROFFICE_INCREASE_SPACING);
    add(IDS_CROFFICE_DECREASE_SPACING);
  }
  void SetStyles(const std::map<std::string, std::string>& names) override { style_->SetStyles(names); }
  void ApplyColor() { apply_.Run({.rgb = last_color_}); }
  void ChooseColor(std::optional<uint32_t> value) {
    if (!value) return;
    last_color_ = *value;
    color_->SetSwatch(last_color_);
    ApplyColor();
  }
  void ToggleStrike() { apply_.Run({.strike = strike_->checked() != Checked::kTrue}); }
  void ToggleUnderline() {
    apply_.Run({.underline = underline_->checked() == Checked::kTrue ? Run::Underline::kNone : Run::Underline::kSingle});
  }
  void ApplyHighlight(std::optional<uint32_t> value) {
    CharacterFormat format;
    format.highlight.emplace(value);
    apply_.Run(format);
  }
  void ToggleHighlight() { ApplyHighlight(last_highlight_); }
  void ChooseHighlight(std::optional<uint32_t> color) {
    if (color) {
      last_highlight_ = *color;
      highlight_->SetSwatch(*color);
    }
    ApplyHighlight(color);
  }
  void ToggleBold() override { apply_.Run({.bold = bold_->checked() != Checked::kTrue}); }
  void ToggleItalic() override { apply_.Run({.italic = italic_->checked() != Checked::kTrue}); }
  void Update(const Block* block, gfx::Range selection, const CharacterFormat* typing, bool editable, bool slide, bool style_editable) override {
    style_->SetVisible(!slide);
    style_->SetEnabled(style_->HasChoices() && editable && style_editable);
    if (!slide) style_->ShowStyle(block ? block->style : std::string_view());
    for (const auto& action : word_actions_) action->SetVisible(!slide);
    grow_->SetVisible(slide);
    shrink_->SetVisible(slide);
    SetEnabled(editable);
    CommonValue<bool> bold, italic, underline, strike;
    CommonValue<std::optional<uint32_t>> highlight;
    CommonValue<int> size;
    CommonValue<std::string_view> font;
    auto collect = [&](const Run& run, size_t begin, size_t end) {
      strike.Add(typing && typing->strike ? *typing->strike : (run.strike || run.double_strike));
      highlight.Add(typing && typing->highlight ? *typing->highlight : run.highlight);
      underline.Add((typing && typing->underline ? *typing->underline : run.underline) != Run::Underline::kNone);
      int32_t pos = begin;
      do {
        UChar32 cp = 0;
        if (pos < static_cast<int32_t>(end)) U16_NEXT(run.text, pos, static_cast<int32_t>(end), cp);
        const bool complex = run.UsesComplexStyle(cp);
        bold.Add(typing && typing->bold ? *typing->bold : complex ? run.complex_bold : run.bold);
        italic.Add(typing && typing->italic ? *typing->italic : complex ? run.complex_italic : run.italic);
        const int hp = complex && run.complex_half_points ? run.complex_half_points : run.half_points;
        size.Add(typing && typing->half_points ? *typing->half_points : slide && !hp ? (run.size * 3 + 1) / 2 : hp);
        const auto& family = WordFontFamily(run, cp);
        font.Add(typing && typing->family ? *typing->family : family.empty() ? run.family : family);
      } while (pos < static_cast<int32_t>(end));
    };
    if (block && selection.is_empty()) {
      const auto& run = block->TypingAt(selection.start());
      size_t offset = selection.start();
      for (const auto& item : block->runs) {
        if (&item == &run) break;
        offset -= std::min(offset, item.text.size());
      }
      int32_t pos = std::min(offset, run.text.size());
      int32_t end = pos;
      if (pos) U16_BACK_1(run.text, 0, pos);
      else if (!run.text.empty()) U16_FWD_1(run.text, end, static_cast<int32_t>(run.text.size()));
      collect(run, pos, end);
    } else if (block) {
      size_t offset = 0;
      for (const auto& run : block->runs) {
        const size_t end = offset + run.text.size();
        if (offset >= selection.GetMax()) break;
        if (end > selection.GetMin() && !run.text.empty())
          collect(run, std::max<size_t>(offset, selection.GetMin()) - offset,
                  std::min<size_t>(end, selection.GetMax()) - offset);
        offset = end;
      }
    }
    auto checked = [](const CommonValue<bool>& v) {
      return v.mixed ? Checked::kMixed : v.value.value_or(false) ? Checked::kTrue : Checked::kFalse;
    };
    strike_->SetChecked(checked(strike));
    underline_->SetChecked(checked(underline));
    highlight_->SetChecked(highlight.mixed ? Checked::kMixed : highlight.value.value_or(std::nullopt) ? Checked::kTrue : Checked::kFalse);
    bold_->SetChecked(checked(bold));
    italic_->SetChecked(checked(italic));
    int hp = size.value.value_or(0);
    if (block && !hp) hp = (views::Textfield::GetDefaultFontList().GetFontSize() * 3 + 1) / 2;
    slide_half_points_ = slide && !size.mixed ? hp : 0;
    grow_->SetEnabled(slide_half_points_ > 0 && slide_half_points_ < kSlideSizes.back());
    shrink_->SetEnabled(slide_half_points_ > kSlideSizes.front());
    fonts_->Update(font.value && !font.mixed ? base::UTF8ToUTF16(*font.value) : std::u16string(),
                   font.mixed, hp / 2.0, size.mixed);
    std::string_view alignment = block ? block->DisplayAlignment() : std::string_view();
    for (size_t i = 0; i < aligns_.size(); ++i)
      aligns_[i]->SetChecked(alignment == kAlignment[i] ? Checked::kTrue : Checked::kFalse);
  }
 private:
  static constexpr std::array kSlideSizes = {2, 8, 12, 16, 18, 20, 21, 22, 24, 28, 32, 36, 40, 44,
                                             48, 52, 56, 64, 72, 80, 88, 96, 108, 120, 144, 192, 256, 384, 512, 768};
  void StepSize(bool increase) {
    if (!slide_half_points_) return;
    if (increase) {
      auto next = std::ranges::upper_bound(kSlideSizes, slide_half_points_);
      if (next != kSlideSizes.end()) apply_.Run({.half_points = *next});
    } else {
      auto current = std::ranges::lower_bound(kSlideSizes, slide_half_points_);
      if (current != kSlideSizes.begin()) apply_.Run({.half_points = *std::prev(current)});
    }
  }
  int slide_half_points_ = 0;
  raw_ptr<views::ImageButton> grow_, shrink_;
  raw_ptr<ParagraphMenu> style_;
  raw_ptr<FormatButton> color_;
  std::vector<raw_ptr<views::View>> word_actions_;
  uint32_t last_color_ = 0xc00000;
  uint32_t last_highlight_ = 0xffff00;
  static constexpr std::array<std::string_view, 4> kAlignment = {"left", "center", "right", "justified"};
  base::RepeatingCallback<void(const CharacterFormat&)> apply_;
  raw_ptr<ToolbarFonts> fonts_;
  raw_ptr<FormatButton> bold_, italic_, underline_, strike_, highlight_;
  std::array<raw_ptr<FormatButton>, kAlignment.size()> aligns_;
};
BEGIN_METADATA(Toolbar)
END_METADATA
}  // namespace

std::unique_ptr<WriterToolbar> CreateWriterToolbar(
    base::RepeatingCallback<void(const CharacterFormat&)> apply,
    base::RepeatingCallback<void(std::string)> align,
    base::RepeatingCallback<void(std::string)> style,
    base::RepeatingCallback<void(int, int)> paragraph) {
  return std::make_unique<Toolbar>(std::move(apply), std::move(align), std::move(style), std::move(paragraph));
}
}  // namespace croffice
