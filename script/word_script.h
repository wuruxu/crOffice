#ifndef CROFFICE_SCRIPT_WORD_SCRIPT_H_
#define CROFFICE_SCRIPT_WORD_SCRIPT_H_

#include "base/functional/callback.h"
#include "crOffice/office_document.h"

namespace croffice {

struct QwenAreaEdit;

struct DocumentScriptResult {
  DocumentScriptResult();
  ~DocumentScriptResult();
  DocumentScriptResult(DocumentScriptResult&&);
  std::string error;
  int error_message = 0;
  bool replaces_rich_story = false;
  std::map<size_t, Block> paragraphs;
  ScriptWordEdits word_edits;
  ScriptCells cells;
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
};

std::u16string SheetDisplayText(const OfficeDocument& document, const Block& cell, const Calculation& calculated,
                                std::optional<uint32_t>* color = nullptr, const DifferentialStyle* format = nullptr);

// Prepare one atomic edit using the same page ranges and story bindings as scripts.
DocumentScriptResult PrepareWordAreaEdit(const OfficeDocument& document, WordScriptPage page,
                                         Cursor cursor, const QwenAreaEdit& edit);

// The worker owns the snapshot. Only the caller may commit the result.
void RunDocumentScript(base::FilePath path, const OfficeDocument& document, WordScriptPage page, Cursor cursor,
                   std::optional<CharacterFormat> typing,
                   base::OnceCallback<void(DocumentScriptResult)> reply);

}  // namespace croffice
#endif
