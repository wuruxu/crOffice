#ifndef CROFFICE_ENGINE_WORD_FORMAT_H_
#define CROFFICE_ENGINE_WORD_FORMAT_H_

#include <cstdint>
#include <map>
#include <optional>
#include <string_view>
#include <utility>

namespace croffice {

inline constexpr std::pair<std::string_view, uint32_t> kWordHighlights[] = {
    {"black", 0}, {"blue", 0x0000ff}, {"cyan", 0x00ffff}, {"green", 0x00ff00},
    {"magenta", 0xff00ff}, {"red", 0xff0000}, {"yellow", 0xffff00}, {"white", 0xffffff},
    {"darkBlue", 0x000080}, {"darkCyan", 0x008080}, {"darkGreen", 0x008000},
    {"darkMagenta", 0x800080}, {"darkRed", 0x800000}, {"darkYellow", 0x808000},
    {"darkGray", 0x808080}, {"lightGray", 0xc0c0c0}};

// Paragraph distances are twips, character indents are hundredths of a
// character, and proportional line spacing is in 240ths of a line.
enum class ParagraphProperty {
  kBefore, kAfter, kLeft, kRight, kLeftChars, kRightChars, kFirstTwips, kFirstChars,
  kMultiple, kExact, kPageBreak, kKeepNext, kContextualSpacing
};
using ParagraphPatch = std::map<ParagraphProperty, int>;

struct PageGeometry {
  int width = 12240;
  int height = 15840;
  int left = 1440;
  int right = 1440;
  int top = 1440;
  int bottom = 1440;
  int header = 720;
  int footer = 720;
  bool landscape = false;
  bool operator==(const PageGeometry&) const = default;
};

struct PageSetup {
  enum class Paper { kA4, kLetter };
  std::optional<Paper> paper;
  std::optional<bool> landscape;
  std::optional<int> left, right, top, bottom, header, footer;
  bool entire_document = false;
  std::optional<PageGeometry> Resolve(PageGeometry page) const;
};

}  // namespace croffice
#endif
