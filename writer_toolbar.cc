#include "crOffice/writer_toolbar.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "base/functional/bind.h"
#include "base/i18n/number_formatting.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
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
#include "ui/views/background.h"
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
  FormatButton(int id, base::RepeatingClosure action)
      : views::Button(std::move(action)), label_(id), image_(OfficeToolImage(id)),
        disabled_image_(OfficeToolImage(id, ui::kColorIconDisabled)) {
    ConfigureOfficeToolbarButton(this);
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
    image_ = OfficeToolImage(label_, checked == Checked::kTrue ? ui::kColorSysOnSecondaryContainer : ui::kColorIcon);
    GetViewAccessibility().SetCheckedState(checked);
    SetBackground(checked == Checked::kTrue ? views::CreatePillBackground(ui::kColorSysSecondaryContainer) : nullptr);
  }
  void SetSwatch(uint32_t rgb) {
    swatch_ = SkColorSetA(rgb, 255);
    SchedulePaint();
  }
  Checked checked() const { return checked_; }
 private:
  void OnThemeChanged() override {
    views::Button::OnThemeChanged();
    SchedulePaint();
  }
  void PaintButtonContents(gfx::Canvas* canvas) override {
    const auto* colors = GetColorProvider();
    const ui::ColorId foreground = !GetEnabledInViewsSubtree() ? ui::kColorIconDisabled :
        checked_ == Checked::kTrue ? ui::kColorSysOnSecondaryContainer : ui::kColorIcon;
    const SkColor ink = colors->GetColor(foreground);
    const int x = (width() - kOfficeIconSize) / 2;
    const int y = (height() - kOfficeIconSize) / 2;
    const auto image = (GetEnabledInViewsSubtree() ? image_ : disabled_image_).Rasterize(colors);
    if (!image.isNull()) canvas->DrawImageInt(image, x, y);
    if (swatch_) {
      const gfx::Rect strip(x + 2, y + 19, 20, 4);
      canvas->FillRect(strip, *swatch_);
      canvas->DrawRect(gfx::RectF(strip), colors->GetColor(ui::kColorSysOutline));
    }
    if (checked_ == Checked::kMixed) canvas->FillRect(gfx::Rect(width()/2 - 4, height() - 3, 8, 1), ink);
  }
  const int label_;
  ui::ImageModel image_, disabled_image_;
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
    ConfigureOfficeToolbarButton(this, label == IDS_CROFFICE_LINE_SPACING);
    const auto name = GetStringUTF16(label);
    SetTooltipText(name);
    GetViewAccessibility().SetName(name);
    SetRequestFocusOnPress(false);
    SetBorder(views::CreateEmptyBorder(gfx::Insets()));
    SetHorizontalAlignment(gfx::ALIGN_CENTER);
    if (label == IDS_CROFFICE_UNDERLINE) {
      SetToolbarMenuArrowImages(this);
      SetPreferredSize(gfx::Size(14, 28));
      choices_ = {{"single", GetStringUTF16(IDS_CROFFICE_UNDERLINE_SINGLE)},
                  {"double", GetStringUTF16(IDS_CROFFICE_UNDERLINE_DOUBLE)},
                  {"words", GetStringUTF16(IDS_CROFFICE_UNDERLINE_WORDS)},
                  {"none", GetStringUTF16(IDS_CROFFICE_UNDERLINE_NONE)}};
    } else if (label == IDS_CROFFICE_LINE_SPACING) {
      SetImageModel(STATE_NORMAL, OfficeToolImage(label));
      SetImageModel(STATE_DISABLED, OfficeToolImage(label, ui::kColorIconDisabled));
      SetPreferredSize(gfx::Size(28, 28));
      for (int spacing : {240, 276, 360, 480})
        choices_.emplace_back(base::NumberToString(spacing), base::FormatDouble(spacing / 240.0, 0, 2));
    } else {
      SetPreferredSize(gfx::Size(132, 28));
      SetToolbarMenuArrowImages(this);
      SetHorizontalAlignment(gfx::ALIGN_RIGHT);
      SetBorder(views::CreateRoundedRectBorder(1, 3, ui::kColorSysNeutralOutline));
    }
  }
  ~ParagraphMenu() override = default;
  void SetStyles(const std::map<std::string, std::string>& names, const std::vector<std::string>& gallery, const std::vector<std::string>& others) {
    if (runner_ && runner_->IsRunning()) runner_->Cancel();
    displayed_style_.reset();
    choices_.clear();
    names_.clear();
    for (const auto& [id, name] : names) {
      auto label = base::UTF8ToUTF16(name);
      if (id == "Normal" && base::EqualsCaseInsensitiveASCII(name, "normal"))
        label = GetStringUTF16(IDS_CROFFICE_STYLE_NORMAL);
      else if (id == "Title" && base::EqualsCaseInsensitiveASCII(name, "title"))
        label = GetStringUTF16(IDS_CROFFICE_STYLE_TITLE);
      else if (id == "Subtitle" && base::EqualsCaseInsensitiveASCII(name, "subtitle"))
        label = GetStringUTF16(IDS_CROFFICE_STYLE_SUBTITLE);
      else if (id.size() == 8 && id.starts_with("Heading") && id.back() >= '1' && id.back() <= '9' &&
               base::EqualsCaseInsensitiveASCII(name, std::string("heading ") + id.back()))
        label = l10n_util::GetStringFUTF16(IDS_CROFFICE_STYLE_HEADING, base::FormatNumber(id.back() - '0'));
      names_.emplace(id, std::move(label));
    }
    gallery_size_ = gallery.size();
    for (const auto* group : {&gallery, &others})
      for (const auto& id : *group) choices_.emplace_back(id, names_.at(id));
  }
  void ShowStyle(std::string_view id) {
    if (displayed_style_ && *displayed_style_ == id) return;
    displayed_style_.emplace(id);
    auto it = names_.find(std::string(id));
    SetText(it == names_.end() ? GetStringUTF16(IDS_CROFFICE_PARAGRAPH_STYLE) : it->second);
  }
  bool HasChoices() const { return !choices_.empty(); }
 private:
  void Open(const ui::Event& event) {
    if (runner_ && runner_->IsRunning()) return;
    runner_.reset();
    menu_.Clear();
    for (size_t i = 0; i < choices_.size(); ++i) {
      if (i && i == gallery_size_) menu_.AddSeparator(ui::NORMAL_SEPARATOR);
      menu_.AddItem(i + 1, choices_[i].second);
    }
    runner_ = std::make_unique<views::MenuRunner>(&menu_, views::MenuRunner::COMBOBOX);
    runner_->RunMenuAt(GetWidget(), button_controller(), GetBoundsInScreen(),
                       views::MenuAnchorPosition::kTopLeft, ui::GetMenuSourceTypeForEvent(event));
  }
  void ExecuteCommand(int id, int) override {
    if (id > 0 && static_cast<size_t>(id) <= choices_.size()) choose_.Run(choices_[id - 1].first);
  }
  size_t gallery_size_ = 0;
  std::map<std::string, std::u16string> names_;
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
    fonts_ = AddChildView(CreateToolbarFonts(apply_, 1, 768,
        base::BindRepeating(&Toolbar::StepSize, base::Unretained(this))));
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
    auto add_baseline = [&](int label, Run::Baseline baseline) {
      auto* button = AddChildView(std::make_unique<FormatButton>(label,
          base::BindRepeating(&Toolbar::ToggleBaseline, base::Unretained(this), baseline)));
      word_actions_.push_back(button);
      return button;
    };
    superscript_ = add_baseline(IDS_CROFFICE_SUPERSCRIPT, Run::Baseline::kSuperscript);
    subscript_ = add_baseline(IDS_CROFFICE_SUBSCRIPT, Run::Baseline::kSubscript);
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
  void SetStyles(const std::map<std::string, std::string>& names, const std::vector<std::string>& gallery, const std::vector<std::string>& others) override { style_->SetStyles(names, gallery, others); }
  void ApplyColor() { apply_.Run({.rgb = last_color_}); }
  void ChooseColor(std::optional<uint32_t> value) {
    if (!value) return;
    last_color_ = *value;
    color_->SetSwatch(last_color_);
    ApplyColor();
  }
  void ToggleBaseline(Run::Baseline baseline) {
    const auto* button = baseline == Run::Baseline::kSuperscript ? superscript_.get() : subscript_.get();
    apply_.Run({.baseline = button->checked() == Checked::kTrue ? Run::Baseline::kNormal : baseline});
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
    CommonValue<bool> bold, italic, underline, strike, superscript, subscript;
    CommonValue<std::optional<uint32_t>> highlight;
    CommonValue<int> size;
    CommonValue<std::string_view> font;
    auto collect = [&](const Run& run, size_t begin, size_t end) {
      const auto baseline = typing && typing->baseline ? *typing->baseline : run.baseline;
      superscript.Add(baseline == Run::Baseline::kSuperscript);
      subscript.Add(baseline == Run::Baseline::kSubscript);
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
      const auto& run = block->CaretStyleAt(selection.start());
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
    superscript_->SetChecked(checked(superscript));
    subscript_->SetChecked(checked(subscript));
    strike_->SetChecked(checked(strike));
    underline_->SetChecked(checked(underline));
    highlight_->SetChecked(highlight.mixed ? Checked::kMixed : highlight.value.value_or(std::nullopt) ? Checked::kTrue : Checked::kFalse);
    bold_->SetChecked(checked(bold));
    italic_->SetChecked(checked(italic));
    int hp = size.value.value_or(0);
    if (block && !hp) hp = (views::Textfield::GetDefaultFontList().GetFontSize() * 3 + 1) / 2;
    current_half_points_ = !size.mixed ? hp : 0;
    grow_->SetEnabled(current_half_points_ > 0 && current_half_points_ < kFontSizes.back());
    shrink_->SetEnabled(current_half_points_ > kFontSizes.front());
    fonts_->Update(font.value && !font.mixed ? base::UTF8ToUTF16(*font.value) : std::u16string(),
                   font.mixed, hp / 2.0, size.mixed);
    std::string_view alignment = block ? block->DisplayAlignment() : std::string_view();
    for (size_t i = 0; i < aligns_.size(); ++i)
      aligns_[i]->SetChecked(alignment == kAlignment[i] ? Checked::kTrue : Checked::kFalse);
  }
 private:
  static constexpr std::array kFontSizes = {2, 8, 12, 16, 18, 20, 21, 22, 24, 28, 32, 36, 40, 44,
                                             48, 52, 56, 64, 72, 80, 88, 96, 108, 120, 144, 192, 256, 384, 512, 768};
  void StepSize(bool increase) {
    if (!current_half_points_) return;
    if (increase) {
      auto next = std::ranges::upper_bound(kFontSizes, current_half_points_);
      if (next != kFontSizes.end()) apply_.Run({.half_points = *next});
    } else {
      auto current = std::ranges::lower_bound(kFontSizes, current_half_points_);
      if (current != kFontSizes.begin()) apply_.Run({.half_points = *std::prev(current)});
    }
  }
  int current_half_points_ = 0;
  raw_ptr<views::ImageButton> grow_, shrink_;
  raw_ptr<ParagraphMenu> style_;
  raw_ptr<FormatButton> color_;
  std::vector<raw_ptr<views::View>> word_actions_;
  uint32_t last_color_ = 0xc00000;
  uint32_t last_highlight_ = 0xffff00;
  static constexpr std::array<std::string_view, 4> kAlignment = {"left", "center", "right", "justified"};
  base::RepeatingCallback<void(const CharacterFormat&)> apply_;
  raw_ptr<ToolbarFonts> fonts_;
  raw_ptr<FormatButton> bold_, italic_, underline_, strike_, superscript_, subscript_, highlight_;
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
