#ifndef CROFFICE_QWEN_EDIT_CHECK_H_
#define CROFFICE_QWEN_EDIT_CHECK_H_

#include <optional>
#include <string_view>

namespace croffice {

// The selector is resolved from the user's words. The model supplies the
// operation and operands, never a document index or package part name.
struct QwenArea {
  enum class Part { kPage, kHeader, kFooter };
  enum class Sections { kDocument, kCurrent, kFirst };
  enum class Pages { kDefault, kFirst, kEven, kAll };
  Part part;
  Sections sections;
  Pages pages;
  const char* PartName() const;
  const char* SectionName() const;
  const char* PagesName() const;
};

std::optional<QwenArea> FindQwenArea(std::string_view instruction);
const char* QwenAreaGrammarRoot(std::string_view instruction);
bool MatchesQwenAreaInstruction(std::string_view instruction, std::string_view op,
                                std::string_view match, std::string_view text,
                                std::string_view family, std::string_view points);

struct QwenWordIntent {
  std::string_view operation;
  std::string_view scope;
  std::string_view match = {};
  std::string_view text = {};
  std::string_view style = {};
  bool enabled = true;
};

bool MatchesQwenWordInstruction(std::string_view instruction, const QwenWordIntent& edit);
bool MatchesQwenSheetInstruction(std::string_view instruction, std::string_view function,
                                 std::string_view first_cell, std::string_view last_cell,
                                 std::string_view target);

}  // namespace croffice

#endif  // CROFFICE_QWEN_EDIT_CHECK_H_
