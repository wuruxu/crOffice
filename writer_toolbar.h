#ifndef CROFFICE_WRITER_TOOLBAR_H_
#define CROFFICE_WRITER_TOOLBAR_H_

#include "base/functional/callback.h"
#include "crOffice/office_document.h"
#include "ui/views/view.h"

namespace croffice {

class WriterToolbar : public views::View {
  METADATA_HEADER(WriterToolbar, views::View)
 public:
  virtual void Update(const Block* block, gfx::Range selection,
                      const CharacterFormat* typing, bool editable, bool slide, bool style_editable) = 0;
  virtual void SetStyles(const std::map<std::string, std::string>& names, const std::vector<std::string>& gallery, const std::vector<std::string>& others) = 0;
  virtual void ToggleBold() = 0;
  virtual void ToggleItalic() = 0;
};

std::unique_ptr<WriterToolbar> CreateWriterToolbar(
    base::RepeatingCallback<void(const CharacterFormat&)> apply,
    base::RepeatingCallback<void(std::string)> align,
    base::RepeatingCallback<void(std::string)> style,
    base::RepeatingCallback<void(int, int)> paragraph);

}  // namespace croffice

#endif
