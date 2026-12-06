#ifndef CROFFICE_ENGINE_SLIDE_ANIMATIONS_H_
#define CROFFICE_ENGINE_SLIDE_ANIMATIONS_H_

#include "crOffice/office_document.h"

namespace croffice::ooxml {
void ReadObjectAnimations(Node* timing, const std::map<std::string, int>& shapes,
                          std::vector<SlideObjectAnimation>& effects, int& main_tail);
bool WriteObjectAnimations(Node* slide, const std::map<int, std::string>& shapes,
                           const std::vector<SlideObjectAnimation>& desired);
}  // namespace croffice::ooxml

#endif  // CROFFICE_ENGINE_SLIDE_ANIMATIONS_H_
