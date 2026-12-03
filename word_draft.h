#ifndef CROFFICE_WORD_DRAFT_H_
#define CROFFICE_WORD_DRAFT_H_

#include <string>
#include <vector>

namespace croffice {

enum class DraftRole { kTitle, kHeading, kBody, kSignature };
inline constexpr int kDraftTitleHalfPoints = 36;
struct WordDraft {
  std::u16string text;
  std::vector<DraftRole> roles;
};

}  // namespace croffice
#endif  // CROFFICE_WORD_DRAFT_H_
