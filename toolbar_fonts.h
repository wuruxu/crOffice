#ifndef CROFFICE_TOOLBAR_FONTS_H_
#define CROFFICE_TOOLBAR_FONTS_H_

#include "base/functional/callback.h"
#include "ui/views/view.h"

namespace croffice {
struct CharacterFormat;

class ToolbarFonts : public views::View {
  METADATA_HEADER(ToolbarFonts, views::View)
 public:
  virtual void Update(std::u16string family, bool mixed_family, double points, bool mixed_size) = 0;
};

std::unique_ptr<ToolbarFonts> CreateToolbarFonts(base::RepeatingCallback<void(const CharacterFormat&)> apply,
                                                int min_half_points = 1, int max_half_points = 768,
                                                base::RepeatingCallback<void(bool)> step_size = {});
}  // namespace croffice

#endif
