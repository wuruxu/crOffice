#include "crOffice/office_settings.h"

#include <algorithm>

#include "base/environment.h"
#include "base/files/file_util.h"
#include "base/files/important_file_writer.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "base/nix/xdg_util.h"
#include "base/no_destructor.h"
#include "base/task/thread_pool.h"
#include "base/values.h"
#include "crOffice/grit/croffice_strings.h"
#include "libcr/svg_icon.h"
#include "ui/base/resource/resource_bundle.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/linux/linux_ui_factory.h"
#include "ui/linux/linux_ui.h"
#include "base/functional/bind.h"
#include "base/task/sequenced_task_runner.h"
#include "ui/native_theme/native_theme.h"
#include "ui/native_theme/os_settings_provider.h"

namespace croffice {
namespace {

base::FilePath PreferencesPath() {
  return base::nix::GetXDGDirectory(base::Environment::Create().get(), "XDG_CONFIG_HOME", ".config")
      .AppendASCII("crOffice").AppendASCII("settings.json");
}

// Read on the main thread before localization, write snapshots in order.
base::DictValue& Preferences() {
  static base::NoDestructor<base::DictValue> prefs([] {
    std::string data;
    if (base::ReadFileToStringWithMaxSize(PreferencesPath(), &data, 1024 * 1024))
      return base::JSONReader::ReadDict(data, base::JSON_PARSE_RFC).value_or(base::DictValue());
    return base::DictValue();
  }());
  return *prefs;
}

base::RepeatingClosureList& CropMarksObservers() {
  static base::NoDestructor<base::RepeatingClosureList> observers;
  return *observers;
}

base::RepeatingClosureList& CodexOptionsObservers() {
  static base::NoDestructor<base::RepeatingClosureList> observers;
  return *observers;
}

void SavePreferences() {
  static base::NoDestructor<scoped_refptr<base::SequencedTaskRunner>> writer(
      base::ThreadPool::CreateSequencedTaskRunner({base::MayBlock(), base::TaskShutdownBehavior::BLOCK_SHUTDOWN}));
  writer->get()->PostTask(FROM_HERE, base::BindOnce([](base::DictValue prefs) {
    const auto path = PreferencesPath();
    auto json = base::WriteJson(prefs);
    if (!json || !base::CreateDirectory(path.DirName()) ||
        !base::ImportantFileWriter::WriteFileAtomically(path, *json))
      LOG(ERROR) << "Could not save crOffice preferences";
  }, Preferences().Clone()));
}

}  // namespace

ui::ImageModel OfficeAppIcon(int size) {
  static base::NoDestructor<libcr::SvgIconCache> cache(
      ui::ResourceBundle::GetSharedInstance().LoadDataResourceString(IDR_CROFFICE_APP_ICON),
      gfx::SizeF(256, 256));
  return cache->GetImageModel(gfx::Size(size, size));
}

OfficeCodexOptions GetOfficeCodexOptions() {
  OfficeCodexOptions options;
  if (const auto* model = Preferences().FindString("codex_model")) options.model = *model;
  if (const auto* effort = Preferences().FindString("codex_effort")) options.effort = *effort;
  return options;
}

void SetOfficeCodexOptions(const OfficeCodexOptions& options) {
  if (options == GetOfficeCodexOptions()) return;
  auto& prefs = Preferences();
  if (options.model.empty()) prefs.Remove("codex_model");
  else prefs.Set("codex_model", options.model);
  if (options.effort.empty()) prefs.Remove("codex_effort");
  else prefs.Set("codex_effort", options.effort);
  SavePreferences();
  CodexOptionsObservers().Notify();
}

base::CallbackListSubscription OnOfficeCodexOptionsChanged(base::RepeatingClosure callback) {
  return CodexOptionsObservers().Add(std::move(callback));
}

std::u16string OfficeCodexEffortLabel(std::string_view value) {
  static constexpr std::pair<std::string_view, int> labels[] = {
      {"none", IDS_CROFFICE_EFFORT_NONE}, {"minimal", IDS_CROFFICE_EFFORT_MINIMAL},
      {"low", IDS_CROFFICE_EFFORT_LOW}, {"medium", IDS_CROFFICE_EFFORT_MEDIUM},
      {"high", IDS_CROFFICE_EFFORT_HIGH}, {"xhigh", IDS_CROFFICE_EFFORT_EXTRA_HIGH},
      {"max", IDS_CROFFICE_EFFORT_MAX}, {"ultra", IDS_CROFFICE_EFFORT_ULTRA}};
  for (const auto& [key, label] : labels) if (key == value) return l10n_util::GetStringUTF16(label);
  return base::UTF8ToUTF16(value);
}

std::string OfficeCodexThread(const base::FilePath& path) {
  const auto* threads = Preferences().FindDict("codex_threads");
  if (path.empty() || !threads) return {};
  const auto* id = threads->FindString(base::HexEncode(path.value()));
  return id ? *id : std::string();
}

void SetOfficeCodexThread(const base::FilePath& path, const std::string& thread) {
  if (path.empty() || OfficeCodexThread(path) == thread) return;
  auto* threads = Preferences().EnsureDict("codex_threads");
  const auto key = base::HexEncode(path.value());
  if (thread.empty()) threads->Remove(key);
  else threads->Set(key, thread);
  SavePreferences();
}

std::string OfficeLanguage() {
  const auto* language = Preferences().FindString("language");
  return language ? *language : std::string();
}

void SetOfficeLanguage(std::string language) {
  Preferences().Set("language", std::move(language));
  SavePreferences();
}

int OfficeSlidePaneWidth() {
  return std::clamp(Preferences().FindInt("slide_pane_width").value_or(kDefaultSlidePaneWidth),
                    kMinSlidePaneWidth, kMaxSlidePaneWidth);
}

void SetOfficeSlidePaneWidth(int width) {
  width = std::clamp(width, kMinSlidePaneWidth, kMaxSlidePaneWidth);
  if (OfficeSlidePaneWidth() == width) return;
  Preferences().Set("slide_pane_width", width);
  SavePreferences();
}

int OfficeCodexInputHeight() {
  return std::max(kDefaultCodexInputHeight, Preferences().FindInt("codex_input_height").value_or(kDefaultCodexInputHeight));
}

void SetOfficeCodexInputHeight(int height) {
  height = std::max(kDefaultCodexInputHeight, height);
  if (OfficeCodexInputHeight() == height) return;
  Preferences().Set("codex_input_height", height);
  SavePreferences();
}

bool ShowOfficeCropMarks() {
  return Preferences().FindBool("show_crop_marks").value_or(true);
}

void SetOfficeCropMarks(bool show) {
  Preferences().Set("show_crop_marks", show);
  SavePreferences();
  CropMarksObservers().Notify();
}

base::CallbackListSubscription OnOfficeCropMarksChanged(base::RepeatingClosure callback) {
  return CropMarksObservers().Add(std::move(callback));
}

libcr::ThemeMode OfficeTheme() {
  const auto* theme = Preferences().FindString("theme");
  if (theme && *theme == "light") return libcr::ThemeMode::kLight;
  if (theme && *theme == "dark") return libcr::ThemeMode::kDark;
  return libcr::ThemeMode::kSystem;
}

void ApplyOfficeTheme() {
  using Scheme = ui::NativeTheme::PreferredColorScheme;
  auto scheme = ui::OsSettingsProvider::Get().PreferredColorScheme();
  switch (OfficeTheme()) {
    case libcr::ThemeMode::kLight: scheme = Scheme::kLight; break;
    case libcr::ThemeMode::kDark: scheme = Scheme::kDark; break;
    case libcr::ThemeMode::kSystem:
      if (scheme == Scheme::kNoPreference) {
        if (auto* theme = ui::GetDefaultLinuxUiTheme())
          scheme = theme->PreferDarkTheme() ? Scheme::kDark : Scheme::kLight;
      }
      break;
  }
  auto* native = ui::NativeTheme::GetInstanceForNativeUi();
  native->set_preferred_color_scheme(scheme);
  native->NotifyOnNativeThemeUpdated();
}

void SetOfficeTheme(libcr::ThemeMode mode) {
  Preferences().Set("theme", mode == libcr::ThemeMode::kSystem ? "system" :
                             mode == libcr::ThemeMode::kLight ? "light" : "dark");
  SavePreferences();
  ApplyOfficeTheme();
}

}  // namespace croffice
