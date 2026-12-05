#ifndef CROFFICE_OFFICE_SETTINGS_H_
#define CROFFICE_OFFICE_SETTINGS_H_

#include <string>
#include <string_view>

#include "base/callback_list.h"
#include "base/files/file_path.h"
#include "libcr/theme_mode.h"
#include "ui/base/models/image_model.h"

namespace views { class Widget; }

namespace croffice {

ui::ImageModel OfficeAppIcon(int size);
struct OfficeCodexOptions {
  std::string model;
  std::string effort;
  bool operator==(const OfficeCodexOptions&) const = default;
};
OfficeCodexOptions GetOfficeCodexOptions();
void SetOfficeCodexOptions(const OfficeCodexOptions& options);
base::CallbackListSubscription OnOfficeCodexOptionsChanged(base::RepeatingClosure callback);
std::u16string OfficeCodexEffortLabel(std::string_view value);
std::string OfficeCodexThread(const base::FilePath& path);
void SetOfficeCodexThread(const base::FilePath& path, const std::string& thread);
std::string OfficeLanguage();
void SetOfficeLanguage(std::string language);
inline constexpr int kDefaultSlidePaneWidth = 174;
inline constexpr int kMinSlidePaneWidth = 112;
inline constexpr int kMaxSlidePaneWidth = 420;
int OfficeSlidePaneWidth();
void SetOfficeSlidePaneWidth(int width);
inline constexpr int kDefaultCodexInputHeight = 48;
int OfficeCodexInputHeight();
void SetOfficeCodexInputHeight(int height);
bool ShowOfficeCropMarks();
void SetOfficeCropMarks(bool show);
base::CallbackListSubscription OnOfficeCropMarksChanged(base::RepeatingClosure callback);
libcr::ThemeMode OfficeTheme();
void ApplyOfficeTheme();
void SetOfficeTheme(libcr::ThemeMode mode);
void OpenOfficeLink(std::string url);
void ShowOfficeSettings(views::Widget* parent);
void ShowOfficeAbout(views::Widget* parent);

}  // namespace croffice
#endif
