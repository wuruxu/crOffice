#ifndef CROFFICE_SCRIPT_WORD_SCRIPT_H_
#define CROFFICE_SCRIPT_WORD_SCRIPT_H_

#include "base/functional/callback.h"
#include "crOffice/ai_command_timing.h"
#include "crOffice/office_document.h"

namespace croffice {

struct DocumentScriptResult {
  DocumentScriptResult();
  ~DocumentScriptResult();
  DocumentScriptResult(DocumentScriptResult&&);
  std::string error;
  base::TimeTicks js_finished;
  int error_message = 0;
  bool replaces_rich_story = false;
  std::optional<size_t> page_replacements;
  std::map<size_t, Block> paragraphs;
  ScriptWordEdits word_edits;
  ScriptCells cells;
  std::map<int, std::string> number_formats;
  std::u16string sheet_summary;
  std::map<size_t, CellStyle> cell_styles;
  std::optional<WordDraft> draft;
  bool new_document = false;
  std::optional<bool> history_redo;
  Cursor cursor{};
  std::optional<CharacterFormat> typing;
};

struct WordScriptPage {
  size_t number = 0;
  size_t section = 0;
  std::map<size_t, std::vector<gfx::Range>> ranges;
  std::map<size_t, bool> first_even;
  bool can_undo = false;
  bool can_redo = false;
  std::optional<CellRange> sheet_selection;
  std::optional<size_t> title;
  gfx::Range line = gfx::Range::InvalidRange();
};

std::u16string SheetDisplayText(const OfficeDocument& document, const Block& cell, const Calculation& calculated,
                                std::optional<uint32_t>* color = nullptr, const DifferentialStyle* format = nullptr);

// The worker owns the snapshot. Only the caller may commit the result.
using DocumentScriptSource = std::variant<base::FilePath, std::string>;
void RunDocumentScript(DocumentScriptSource source, const OfficeDocument& document, WordScriptPage page, Cursor cursor,
                   std::optional<CharacterFormat> typing,
                   base::OnceCallback<void(DocumentScriptResult)> reply, AiCommandTiming timing = {});

}  // namespace croffice
#endif
