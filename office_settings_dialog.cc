#include "crOffice/office_settings.h"

#include <algorithm>
#include <array>
#include <memory>
#include <string_view>
#include <vector>

#include "base/auto_reset.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/nix/xdg_util.h"
#include "base/process/kill.h"
#include "base/process/launch.h"
#include "base/strings/utf_string_conversions.h"
#include "base/version_info/version_info.h"
#include "crOffice/codex_client.h"
#include "crOffice/croffice_version.h"
#include "crOffice/grit/croffice_strings.h"
#include "libcr/install_result_bubble.h"
#include "libcr/options_menu.h"
#include "libcr/overlay_scroll_bar.h"
#include "ui/base/clipboard/scoped_clipboard_writer.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/base/models/simple_combobox_model.h"
#include "ui/base/mojom/dialog_button.mojom.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/background.h"
#include "ui/views/border.h"
#include "ui/views/controls/button/md_text_button.h"
#include "ui/views/controls/combobox/combobox.h"
#include "ui/views/controls/highlight_path_generator.h"
#include "ui/views/controls/image_view.h"
#include "ui/views/controls/label.h"
#include "ui/views/controls/link.h"
#include "ui/views/controls/scroll_view.h"
#include "ui/views/controls/separator.h"
#include "ui/views/controls/styled_label.h"
#include "ui/views/layout/box_layout.h"
#include "ui/views/layout/fill_layout.h"
#include "ui/views/view_class_properties.h"
#include "ui/views/layout/table_layout.h"
#include "ui/views/widget/widget.h"
#include "ui/views/window/dialog_delegate.h"

namespace croffice {
void OpenOfficeLink(std::string url) {
  base::nix::CreateLaunchOptionsWithXdgActivation(base::BindOnce(
      [](std::string address, base::LaunchOptions options) {
        options.allow_new_privs = true;
        options.environment["MM_NOTTTY"] = "1";
        auto process = base::LaunchProcess(std::vector<std::string>{"xdg-open", address}, options);
        if (process.IsValid()) base::EnsureProcessGetsReaped(std::move(process));
      }, std::move(url)));
}

namespace {
using l10n_util::GetStringUTF16;
constexpr int kSettingsWidth = 820;
constexpr int kSettingsHeight = 560;
constexpr int kSettingsFooterHeight = 52;
constexpr int kNavigationWidth = 196;
constexpr float kFooterButtonWidthRatio = 0.182f;
constexpr char kProjectUrl[] = "https://github.com/libcr/crOffice";
constexpr char kSpecificationUrl[] =
    "https://learn.microsoft.com/openspecs/office_standards/ms-oi29500/";
constexpr char16_t kAuthorEmail[] = u"wrxzzj@gmail.com";

struct Language { std::string_view code; std::u16string_view name; };
constexpr auto kLanguages = std::to_array<Language>({
    {"", u""}, {"en-US", u"English (United States)"}, {"ja", u"日本語"}, {"ko", u"한국어"},
    {"zh-CN", u"简体中文"}, {"zh-HK", u"繁體中文（香港）"}, {"zh-TW", u"繁體中文（台灣）"},
    {"ar", u"العربية"}, {"fr", u"Français"}, {"fr-CA", u"Français (Canada)"}, {"ru", u"Русский"},
    {"es", u"Español"}, {"es-419", u"Español (Latinoamérica)"}, {"pt-BR", u"Português (Brasil)"},
    {"pt-PT", u"Português (Portugal)"}});


class AboutLink : public views::Link {
  METADATA_HEADER(AboutLink, views::Link)
 public:
  using views::Link::Link;

  void OnMouseReleased(const ui::MouseEvent& event) override {
    base::AutoReset<bool> scope(&pointer_activation_, true);
    Link::OnMouseReleased(event);
  }
  void OnGestureEvent(ui::GestureEvent* event) override {
    base::AutoReset<bool> scope(&pointer_activation_, true);
    Link::OnGestureEvent(event);
  }
  void RequestFocus() override {
    if (!pointer_activation_) Link::RequestFocus();
  }

 private:
  bool pointer_activation_ = false;
};
BEGIN_METADATA(AboutLink)
END_METADATA

std::unique_ptr<views::Label> CreateSectionTitle(std::u16string text) {
  auto label = std::make_unique<views::Label>(std::move(text));
  label->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
  label->SetEnabledColor(ui::kColorSysOnSurface);
  label->SetFontList(label->font_list()
                         .DeriveWithSizeDelta(4)
                         .DeriveWithWeight(gfx::Font::Weight::MEDIUM));
  return label;
}

std::unique_ptr<views::View> CreatePage(std::u16string title) {
  auto page = std::make_unique<views::View>();
  page->SetBorder(views::CreateEmptyBorder(gfx::Insets::TLBR(26, 30, 30, 30)));
  page->SetLayoutManager(std::make_unique<views::BoxLayout>(views::BoxLayout::Orientation::kVertical));
  page->AddChildView(CreateSectionTitle(std::move(title)));
  auto* separator = page->AddChildView(std::make_unique<views::Separator>());
  separator->SetBorder(views::CreateEmptyBorder(gfx::Insets::TLBR(8, 0, 16, 0)));
  return page;
}

std::unique_ptr<views::View> CreateSettingRow(
    std::u16string label_text,
    std::unique_ptr<views::View> control) {
  auto row = std::make_unique<views::View>();
  row->SetPreferredSize(gfx::Size(0, 52));
  auto* layout = row->SetLayoutManager(std::make_unique<views::BoxLayout>(
      views::BoxLayout::Orientation::kHorizontal));
  layout->set_cross_axis_alignment(
      views::BoxLayout::CrossAxisAlignment::kCenter);
  auto label = std::make_unique<views::Label>(std::move(label_text));
  label->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
  views::View* label_view = row->AddChildView(std::move(label));
  layout->SetFlexForView(label_view, 1);
  row->AddChildView(std::move(control));
  return row;
}

class SettingsNavigationButton : public views::LabelButton {
  METADATA_HEADER(SettingsNavigationButton, views::LabelButton)

 public:
  SettingsNavigationButton(PressedCallback callback, std::u16string text)
      : views::LabelButton(std::move(callback), std::move(text)) {
    SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
    SetPreferredSize(gfx::Size(168, 42));
    SetBorder(views::CreateEmptyBorder(gfx::Insets::VH(9, 14)));
    SetFocusBehavior(FocusBehavior::ALWAYS);
    views::InstallRoundRectHighlightPathGenerator(this, gfx::Insets(), 9);
    UpdateColors();
  }

  void SetSelected(bool selected) {
    selected_ = selected;
    GetViewAccessibility().SetIsSelected(selected_);
    UpdateColors();
  }

  void OnThemeChanged() override {
    views::LabelButton::OnThemeChanged();
    UpdateColors();
  }

 protected:
  void StateChanged(ButtonState old_state) override {
    views::LabelButton::StateChanged(old_state);
    UpdateColors();
  }

 private:
  void UpdateColors() {
    SetEnabledTextColors(selected_ ? ui::kColorSysOnSecondaryContainer
                                   : ui::kColorSysOnSurface);
    if (selected_) {
      SetBackground(views::CreateRoundedRectBackground(
          ui::kColorSysSecondaryContainer, 9));
    } else if (GetState() == STATE_HOVERED) {
      SetBackground(views::CreateRoundedRectBackground(
          ui::kColorSysStateHoverOnSubtle, 9));
    } else {
      SetBackground(nullptr);
    }
  }

  bool selected_ = false;
};

BEGIN_METADATA(SettingsNavigationButton)
END_METADATA

void SetCloseButtonLayout(views::View* footer, bool centered) {
  auto* layout = footer->SetLayoutManager(std::make_unique<views::TableLayout>());
  const float space = 1.0f - kFooterButtonWidthRatio;
  layout->AddPaddingColumn(centered ? space / 2 : space, 0);
  layout->AddColumn(views::LayoutAlignment::kStretch, views::LayoutAlignment::kCenter,
                    kFooterButtonWidthRatio, views::TableLayout::ColumnSize::kFixed, 0, 0);
  if (centered) {
    layout->AddPaddingColumn(space / 2, 0);
  }
  layout->AddRows(1, 1.0f);
}

class OfficeSettingsDialog : public views::DialogDelegate {
 public:
  explicit OfficeSettingsDialog(bool about) {
    SetTitle(GetStringUTF16(about ? IDS_CROFFICE_ABOUT_TITLE : IDS_CROFFICE_SETTINGS));
    SetModalType(ui::mojom::ModalType::kWindow);
    SetButtons(static_cast<int>(ui::mojom::DialogButton::kNone));
    set_use_custom_frame(about);
    SetAppIcon(OfficeAppIcon(32));
    SetShowIcon(false);
    if (about) {
      SetCenterTitle(true);
      auto contents = std::make_unique<views::View>();
      contents->SetPreferredSize(gfx::Size(680, 350));
      auto* layout = contents->SetLayoutManager(std::make_unique<views::BoxLayout>(
          views::BoxLayout::Orientation::kVertical, gfx::Insets::VH(6, 16)));
      auto* body = contents->AddChildView(AboutContent(true));
      layout->SetFlexForView(body, 1);
      contents->AddChildView(std::make_unique<views::Separator>());
      contents->AddChildView(Footer(true));
      SetContentsView(std::move(contents));
      return;
    }
    auto contents = std::make_unique<views::View>();
    contents->SetPreferredSize(gfx::Size(kSettingsWidth, kSettingsHeight));
    auto* root_layout =
        contents->SetLayoutManager(std::make_unique<views::BoxLayout>(
            views::BoxLayout::Orientation::kHorizontal));

    auto navigation = std::make_unique<views::View>();
    navigation->SetPreferredSize(gfx::Size(kNavigationWidth, 0));
    navigation->SetBackground(
        views::CreateSolidBackground(ui::kColorSysSurface2));
    navigation->SetBorder(
        views::CreateEmptyBorder(gfx::Insets::TLBR(18, 14, 18, 14)));
    auto* navigation_layout =
        navigation->SetLayoutManager(std::make_unique<views::BoxLayout>(
            views::BoxLayout::Orientation::kVertical, gfx::Insets(), 6));
    navigation_layout->set_cross_axis_alignment(
        views::BoxLayout::CrossAxisAlignment::kStretch);
    AddNavigationButton(navigation.get(),
                        l10n_util::GetStringUTF16(IDS_CROFFICE_GENERAL), 0);
    AddNavigationButton(navigation.get(),
                        l10n_util::GetStringUTF16(IDS_CROFFICE_INTERFACE), 1);
    AddNavigationButton(navigation.get(),
                        GetStringUTF16(IDS_CROFFICE_AI_SETTINGS), 2);
    AddNavigationButton(navigation.get(), GetStringUTF16(IDS_CROFFICE_ABOUT), 3);
    contents->AddChildView(std::move(navigation));

    auto separator = std::make_unique<views::Separator>();
    separator->SetOrientation(views::Separator::Orientation::kVertical);
    contents->AddChildView(std::move(separator));

    auto page_host = std::make_unique<views::View>();
    page_host_ = page_host.get();
    page_host_->SetLayoutManager(std::make_unique<views::FillLayout>());
    pages_.push_back(page_host_->AddChildView(CreateGeneralPage()));
    pages_.push_back(page_host_->AddChildView(std::make_unique<views::View>()));
    pages_.push_back(page_host_->AddChildView(CreateAiPage()));
    auto about_page = CreatePage(GetStringUTF16(IDS_CROFFICE_ABOUT_TITLE));
    about_page->AddChildView(AboutContent(false));
    pages_.push_back(page_host_->AddChildView(std::move(about_page)));
    auto scroll = std::make_unique<views::ScrollView>(
        views::ScrollView::ScrollWithLayers::kEnabled);
    settings_scroll_view_ = scroll.get();
    scroll->SetVerticalScrollBar(libcr::OverlayScrollBar::CreateWithExpandingThumb(
        views::ScrollBar::Orientation::kVertical));
    scroll->SetBackgroundColor(ui::kColorPrimaryBackground);
    scroll->SetHorizontalScrollBarMode(
        views::ScrollView::ScrollBarMode::kDisabled);
    scroll->SetUseContentsPreferredSize(true);
    scroll->ClipHeightTo(0, kSettingsHeight - kSettingsFooterHeight);
    scroll->SetContents(std::move(page_host));

    auto right_column = std::make_unique<views::View>();
    auto* right_layout =
        right_column->SetLayoutManager(std::make_unique<views::BoxLayout>(
            views::BoxLayout::Orientation::kVertical));
    views::View* scroll_view = right_column->AddChildView(std::move(scroll));
    right_layout->SetFlexForView(scroll_view, 1);

    right_column->AddChildView(Footer(false));
    views::View* right = contents->AddChildView(std::move(right_column));
    root_layout->SetFlexForView(right, 1);
    SelectPage(0);
    SetContentsView(std::move(contents));
  }

 private:
  std::unique_ptr<views::View> Footer(bool centered) {
    auto footer = std::make_unique<views::View>();
    footer->SetPreferredSize(gfx::Size(0, kSettingsFooterHeight));
    footer->SetBorder(views::CreateEmptyBorder(gfx::Insets::VH(8, 16)));
    SetCloseButtonLayout(footer.get(), centered);
    footer->AddChildView(std::make_unique<views::MdTextButton>(base::BindRepeating(
        &OfficeSettingsDialog::CloseDialog, base::Unretained(this)), GetStringUTF16(IDS_CROFFICE_CLOSE)));
    return footer;
  }

  std::unique_ptr<views::View> AboutContent(bool large) {
    auto body = std::make_unique<views::View>();
    auto* layout = body->SetLayoutManager(std::make_unique<views::BoxLayout>(
        views::BoxLayout::Orientation::kHorizontal, gfx::Insets(), 24));
    layout->set_cross_axis_alignment(views::BoxLayout::CrossAxisAlignment::kCenter);
    auto* column = body->AddChildView(std::make_unique<views::View>());
    column->SetLayoutManager(std::make_unique<views::BoxLayout>(
        views::BoxLayout::Orientation::kVertical, gfx::Insets(), large ? 12 : 10));
    layout->SetFlexForView(column, 1);
    const auto& default_font = views::Label::GetDefaultFontList();
    const auto body_font = large ? default_font.DeriveWithSizeDelta(2) : default_font;
    auto label = [&](views::View* parent, std::u16string text, bool primary = false) {
      auto* view = parent->AddChildView(std::make_unique<views::Label>(std::move(text)));
      view->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
      view->SetEnabledColor(primary ? ui::kColorSysOnSurface : ui::kColorSysOnSurfaceSecondary);
      view->SetMultiLine(true);
      view->SetFontList(body_font);
    };
    auto link = [&](std::u16string text, base::RepeatingClosure callback) {
      auto view = std::make_unique<AboutLink>(text);
      view->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
      view->SetForceUnderline(false);
      view->SetCallback(std::move(callback));
      view->SetFontList(body_font);
      return view;
    };
    auto row = [&] {
      auto* view = column->AddChildView(std::make_unique<views::View>());
      view->SetLayoutManager(std::make_unique<views::BoxLayout>(
          views::BoxLayout::Orientation::kHorizontal, gfx::Insets(), 4));
      return view;
    };
    label(column, GetStringUTF16(IDS_CROFFICE_ABOUT_DESCRIPTION), true);
    label(column, u"crOffice " + base::ASCIIToUTF16(std::string_view(CROFFICE_VERSION_STRING)) +
        u" · Chromium " + base::ASCIIToUTF16(version_info::GetVersionNumber()));
    label(column, l10n_util::GetStringFUTF16(IDS_CROFFICE_ABOUT_BUILD_TIME,
          base::ASCIIToUTF16(std::string_view(CROFFICE_BUILD_TIME))));
    auto* project = row();
    label(project, GetStringUTF16(IDS_CROFFICE_PROJECT));
    project->AddChildView(link(base::ASCIIToUTF16(std::string_view(kProjectUrl)),
                               base::BindRepeating(&OpenOfficeLink, kProjectUrl)));
    auto* author = row();
    label(author, GetStringUTF16(IDS_CROFFICE_AUTHOR) + u": wuruxu");
    email_ = author->AddChildView(link(std::u16string(kAuthorEmail), base::BindRepeating(
        &OfficeSettingsDialog::CopyEmail, base::Unretained(this))));
    constexpr std::u16string_view kDocument = u"MS-OI29500";
    const auto reference = l10n_util::GetStringFUTF16(IDS_CROFFICE_FORMAT_REFERENCE,
        u"Microsoft [" + std::u16string(kDocument) + u"]", u"25.0", u"2026-08-18");
    auto* spec = column->AddChildView(std::make_unique<views::StyledLabel>());
    spec->SetText(reference);
    spec->SetDefaultEnabledColorId(ui::kColorSysOnSurfaceSecondary);
    spec->SetLineHeight(body_font.GetHeight());
    views::StyledLabel::RangeStyleInfo body_style;
    body_style.custom_font = body_font;
    const size_t length = spec->GetText().size();
    const size_t start = reference.find(kDocument);
    if (start != std::u16string::npos) {
      const size_t end = start + kDocument.size();
      if (start > 0) spec->AddStyleRange(gfx::Range(0, start), body_style);
      auto spec_link = link(std::u16string(kDocument), base::BindRepeating(&OpenOfficeLink, kSpecificationUrl));
      constexpr std::u16string_view tooltip = u"Office Implementation Information for ISO/IEC 29500 Standards Support";
      spec_link->SetCustomTooltipText(tooltip);
      spec_link->GetViewAccessibility().SetName(std::u16string(kDocument) + u" — " + std::u16string(tooltip));
      views::StyledLabel::RangeStyleInfo style;
      style.custom_view = spec_link.get();
      spec->AddCustomView(std::move(spec_link));
      spec->AddStyleRange(gfx::Range(start, end), style);
      if (end < length) spec->AddStyleRange(gfx::Range(end, length), body_style);
    } else if (length > 0) {
      spec->AddStyleRange(gfx::Range(0, length), body_style);
    }
    auto* icon = body->AddChildView(std::make_unique<views::ImageView>(OfficeAppIcon(115)));
    icon->SetPreferredSize(gfx::Size(156, 115));
    icon->SetImageSize(gfx::Size(115, 115));
    return body;
  }

  std::unique_ptr<views::View> CreateGeneralPage() {
    auto page = CreatePage(GetStringUTF16(IDS_CROFFICE_GENERAL));
    std::vector<ui::SimpleComboboxModel::Item> languages;
    size_t selected = 0;
    const auto saved = OfficeLanguage();
    for (const auto& language : kLanguages) {
      if (language.code == saved) selected = languages.size();
      languages.emplace_back(language.code.empty() ? GetStringUTF16(IDS_CROFFICE_SYSTEM_LANGUAGE) :
                                                     std::u16string(language.name));
    }
    auto language_combo = std::make_unique<views::Combobox>(
        std::make_unique<ui::SimpleComboboxModel>(std::move(languages)));
    language_combo_ = language_combo.get();
    language_combo_->SetAccessibleName(GetStringUTF16(IDS_CROFFICE_LANGUAGE));
    language_combo_->SetPreferredSize(gfx::Size(260, 36));
    language_combo_->SetSelectedIndex(selected);
    language_combo_->SetCallback(base::BindRepeating(&OfficeSettingsDialog::OnLanguageChanged,
                                                     base::Unretained(this)));
    page->AddChildView(CreateSettingRow(
        l10n_util::GetStringUTF16(IDS_CROFFICE_LANGUAGE),
        std::move(language_combo)));

    auto restart_hint = std::make_unique<views::Label>(
        l10n_util::GetStringUTF16(IDS_CROFFICE_LANGUAGE_RESTART));
    restart_hint->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
    restart_hint->SetMultiLine(true);
    restart_hint->SetEnabledColor(ui::kColorSysOnSurfaceSecondary);
    page->AddChildView(std::move(restart_hint));

    auto theme_row = std::make_unique<views::View>();
    theme_row->SetPreferredSize(gfx::Size(0, 66));
    theme_row->SetBorder(
        views::CreateEmptyBorder(gfx::Insets::TLBR(14, 0, 0, 0)));
    auto* theme_layout =
        theme_row->SetLayoutManager(std::make_unique<views::BoxLayout>(
            views::BoxLayout::Orientation::kHorizontal));
    theme_layout->set_cross_axis_alignment(
        views::BoxLayout::CrossAxisAlignment::kCenter);
    auto style_label = std::make_unique<views::Label>(
        l10n_util::GetStringUTF16(IDS_CROFFICE_STYLE));
    style_label->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
    views::View* style_label_view =
        theme_row->AddChildView(std::move(style_label));
    theme_layout->SetFlexForView(style_label_view, 1);
    auto toggle_group = std::make_unique<views::View>();
    auto* toggle_layout =
        toggle_group->SetLayoutManager(std::make_unique<views::BoxLayout>(
            views::BoxLayout::Orientation::kHorizontal,
            gfx::Insets::VH(2, 10), 4));
    toggle_layout->set_main_axis_alignment(
        views::BoxLayout::MainAxisAlignment::kCenter);
    AddThemeButton(toggle_group.get(), libcr::ThemeMode::kSystem,
                   IDS_CROFFICE_THEME_SETTING_SYSTEM);
    AddThemeButton(toggle_group.get(), libcr::ThemeMode::kLight,
                   IDS_CROFFICE_THEME_SETTING_LIGHT);
    AddThemeButton(toggle_group.get(), libcr::ThemeMode::kDark,
                   IDS_CROFFICE_THEME_SETTING_DARK);
    theme_row->AddChildView(std::move(toggle_group));
    page->AddChildView(std::move(theme_row));
    return page;
  }
  std::unique_ptr<views::View> CreateAiPage() {
    auto page = CreatePage(GetStringUTF16(IDS_CROFFICE_AI_SETTINGS));
    auto add_picker = [&](int label, base::RepeatingClosure callback) {
      auto combo = std::make_unique<views::Combobox>();
      auto* picker = combo.get();
      picker->SetAccessibleName(GetStringUTF16(label));
      picker->SetPreferredSize(gfx::Size(260, 36));
      picker->SetCallback(std::move(callback));
      page->AddChildView(CreateSettingRow(GetStringUTF16(label), std::move(combo)));
      return picker;
    };
    model_combo_ = add_picker(IDS_CROFFICE_CODEX_MODEL, base::BindRepeating(
        &OfficeSettingsDialog::OnModelChanged, base::Unretained(this)));
    effort_combo_ = add_picker(IDS_CROFFICE_CODEX_EFFORT, base::BindRepeating(
        &OfficeSettingsDialog::OnEffortChanged, base::Unretained(this)));
    model_status_ = page->AddChildView(std::make_unique<views::Label>());
    model_status_->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
    model_status_->SetEnabledColor(ui::kColorSysOnSurfaceSecondary);
    model_status_->SetVisible(false);
    return page;
  }

  static std::u16string DefaultLabel(std::u16string value) {
    auto label = GetStringUTF16(IDS_CROFFICE_CODEX_DEFAULT);
    return value.empty() ? label : label + u" (" + value + u")";
  }

  void UpdateModelPicker() {
    auto options = GetOfficeCodexOptions();
    model_ids_ = {""};
    std::vector<ui::SimpleComboboxModel::Item> items;
    items.emplace_back(DefaultLabel(base::UTF8ToUTF16(catalog_.default_model)));
    for (const auto& info : catalog_.models) {
      items.emplace_back(base::UTF8ToUTF16(info.name));
      model_ids_.push_back(info.model);
    }
    auto selected = std::ranges::find(model_ids_, options.model);
    size_t index = selected - model_ids_.begin();
    if (selected == model_ids_.end()) {
      // Keep a saved provider model visible even if the catalog is unavailable.
      items.emplace_back(base::UTF8ToUTF16(options.model));
      model_ids_.push_back(options.model);
    }
    model_combo_->SetOwnedModel(std::make_unique<ui::SimpleComboboxModel>(std::move(items)));
    model_combo_->SetSelectedIndex(index);
    model_combo_->SetEnabled(model_ids_.size() > 1);
    UpdateEffortPicker(options);
  }

  void UpdateEffortPicker(const OfficeCodexOptions& options) {
    const auto& model = options.model.empty() ? catalog_.default_model : options.model;
    auto info = std::ranges::find(catalog_.models, model, &CodexModelInfo::model);
    auto default_effort = options.model.empty() ? catalog_.configured_effort : std::string();
    if (default_effort.empty() && info != catalog_.models.end()) default_effort = info->default_effort;
    effort_ids_ = {""};
    std::vector<ui::SimpleComboboxModel::Item> items;
    items.emplace_back(DefaultLabel(OfficeCodexEffortLabel(default_effort)));
    if (info != catalog_.models.end()) for (const auto& effort : info->efforts) {
      effort_ids_.push_back(effort);
      items.emplace_back(OfficeCodexEffortLabel(effort));
    }
    auto selected = std::ranges::find(effort_ids_, options.effort);
    size_t index = selected - effort_ids_.begin();
    if (selected == effort_ids_.end()) {
      effort_ids_.push_back(options.effort);
      items.emplace_back(OfficeCodexEffortLabel(options.effort));
    }
    effort_combo_->SetOwnedModel(std::make_unique<ui::SimpleComboboxModel>(std::move(items)));
    effort_combo_->SetSelectedIndex(index);
    effort_combo_->SetEnabled(effort_ids_.size() > 1);
  }

  void LoadModels() {
    if (loading_models_) return;
    UpdateModelPicker();
    if (!catalog_.models.empty()) return;
    loading_models_ = true;
    model_status_->SetText(GetStringUTF16(IDS_CROFFICE_CODEX_MODELS_LOADING));
    model_status_->SetVisible(true);
    CodexClient::ListModels(base::BindOnce(&OfficeSettingsDialog::ModelsLoaded, weak_.GetWeakPtr()));
  }

  void ModelsLoaded(CodexModelList catalog) {
    loading_models_ = false;
    catalog_ = std::move(catalog);
    UpdateModelPicker();
    model_status_->SetText(GetStringUTF16(IDS_CROFFICE_CODEX_MODELS_UNAVAILABLE));
    model_status_->SetVisible(catalog_.models.empty());
  }

  void OnModelChanged() {
    auto index = model_combo_->GetSelectedIndex();
    if (!index || *index >= model_ids_.size()) return;
    auto options = GetOfficeCodexOptions();
    if (options.model == model_ids_[*index]) return;
    options.model = model_ids_[*index];
    const auto& model = options.model.empty() ? catalog_.default_model : options.model;
    auto info = std::ranges::find(catalog_.models, model, &CodexModelInfo::model);
    if (info == catalog_.models.end() || !std::ranges::contains(info->efforts, options.effort)) options.effort.clear();
    SetOfficeCodexOptions(options);
    UpdateEffortPicker(options);
  }

  void OnEffortChanged() {
    auto model = model_combo_->GetSelectedIndex();
    auto effort = effort_combo_->GetSelectedIndex();
    if (model && *model < model_ids_.size() && effort && *effort < effort_ids_.size())
      SetOfficeCodexOptions({model_ids_[*model], effort_ids_[*effort]});
  }

  void AddNavigationButton(views::View* navigation,
                           std::u16string text,
                           int page_index) {
    auto button = std::make_unique<SettingsNavigationButton>(
        base::BindRepeating(&OfficeSettingsDialog::SelectPage,
                            base::Unretained(this), page_index),
        std::move(text));
    navigation_buttons_.push_back(
        navigation->AddChildView(std::move(button)));
  }

  void AddThemeButton(views::View* parent,
                      libcr::ThemeMode mode,
                      int string_id) {
    auto button = std::make_unique<libcr::ThemeToggleButton>(
        base::BindRepeating(
            &OfficeSettingsDialog::OnThemeSelected,
            base::Unretained(this), mode),
        mode, l10n_util::GetStringUTF16(string_id),
        OfficeTheme() == mode, libcr::ThemeToggleStyle::kSettings);
    button->SetFocusBehavior(views::View::FocusBehavior::ALWAYS);
    theme_buttons_.push_back(parent->AddChildView(std::move(button)));
  }

  void SelectPage(int page_index) {
    if (page_index == 2) LoadModels();
    for (size_t index = 0; index < pages_.size(); ++index) {
      const bool selected = static_cast<int>(index) == page_index;
      pages_[index]->SetVisible(selected);
      pages_[index]->SetProperty(views::kViewIgnoredByLayoutKey, !selected);
      navigation_buttons_[index]->SetSelected(selected);
    }
    page_host_->InvalidateLayout();
    settings_scroll_view_->ScrollToOffset(gfx::PointF());
  }

  void OnThemeSelected(libcr::ThemeMode mode) {
    SetOfficeTheme(mode);
    for (libcr::ThemeToggleButton* button : theme_buttons_) {
      button->SetSelected(button->theme_mode() == mode);
    }
  }

  void OnLanguageChanged() {
    if (auto index = language_combo_->GetSelectedIndex())
      SetOfficeLanguage(std::string(kLanguages[*index].code));
  }
  void CopyEmail() {
    ui::ScopedClipboardWriter(ui::ClipboardBuffer::kCopyPaste).WriteText(kAuthorEmail);
    copied_.Show(email_, GetStringUTF16(IDS_CROFFICE_COPIED));
  }
  void CloseDialog() { GetWidget()->Close(); }

  raw_ptr<views::Link> email_ = nullptr;
  raw_ptr<views::View> page_host_ = nullptr;
  raw_ptr<views::ScrollView> settings_scroll_view_ = nullptr;
  std::vector<raw_ptr<views::View>> pages_;
  std::vector<raw_ptr<SettingsNavigationButton>> navigation_buttons_;
  std::vector<raw_ptr<libcr::ThemeToggleButton>> theme_buttons_;
  raw_ptr<views::Combobox> language_combo_ = nullptr;
  raw_ptr<views::Combobox> model_combo_ = nullptr, effort_combo_ = nullptr;
  raw_ptr<views::Label> model_status_ = nullptr;
  CodexModelList catalog_;
  std::vector<std::string> model_ids_, effort_ids_;
  bool loading_models_ = false;
  libcr::InstallResultBubbleController copied_;
  base::WeakPtrFactory<OfficeSettingsDialog> weak_{this};
};

void ShowDialog(views::Widget* parent, bool about) {
  views::DialogDelegate::CreateDialogWidget(new OfficeSettingsDialog(about),
      parent->GetNativeWindow(), parent->GetNativeView())->Show();
}

}  // namespace

void ShowOfficeSettings(views::Widget* parent) { ShowDialog(parent, false); }
void ShowOfficeAbout(views::Widget* parent) { ShowDialog(parent, true); }

}  // namespace croffice
