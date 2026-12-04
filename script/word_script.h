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
  std::optional<bool> word_search_matched;  // Across all literal searches in this script.
  // UTF-16 ranges in the final paragraph, keyed by its script snapshot ID.
  std::map<size_t, std::vector<gfx::Range>> word_feedback_ranges;
  std::map<size_t, Block> paragraphs;
  ScriptWordEdits word_edits;
  std::vector<WordRevisionDecision> revision_decisions;
  std::vector<WordTableResize> word_table_resizes;
  std::map<size_t, std::string> paragraph_styles;
  std::map<std::string, std::map<size_t, std::string>> story_styles;
  std::optional<bool> refresh_toc;
  std::map<std::string, bool> comment_resolutions;
  std::map<size_t, WordCheckboxValue> form_values;
  std::map<int, SlideFillEdit> shape_fills;
  std::map<int, SlideOutlineEdit> shape_outlines;
  bool submitted_edits = false;
  std::map<int, gfx::Vector2d> shape_offsets;
  std::map<int, gfx::Size> picture_sizes;
  std::vector<WordChapterCut> chapter_moves;
  ScriptCells cells;
  std::map<SheetTrack, double> track_sizes;
  std::vector<DocumentEdits::TabAction> tab_actions;
  std::unique_ptr<OfficeDocument> workbook;
  std::vector<DocumentEdits::ChartWorkbook> chart_workbooks;
  std::vector<std::u16string> added_sheets;
  std::map<int, std::string> number_formats;
  std::u16string report;
  bool report_only = false;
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
  std::string selected_chart_id;
  std::optional<CellAddress> sheet_view_origin;
  std::optional<int> selected_shape;
  bool shape_fillable = false;
  bool shape_alignable = false;
  bool shape_resizable = false;
  std::optional<size_t> title;
  gfx::Range line = gfx::Range::InvalidRange();
  std::vector<CellRange> sheet_selection_areas;
  std::optional<size_t> table_anchor;
  std::optional<DocumentEdits::WorkbookTabs> workbook_tabs;
  bool form_fields_only = false;
  std::map<int, std::shared_ptr<const OfficeChart>> charts;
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
