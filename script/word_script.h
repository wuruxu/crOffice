#ifndef CROFFICE_SCRIPT_WORD_SCRIPT_H_
#define CROFFICE_SCRIPT_WORD_SCRIPT_H_

#include "base/functional/callback.h"
#include "crOffice/ai_command_timing.h"
#include "crOffice/office_document.h"
#include "crOffice/document_object_mention.h"

namespace croffice {

class DocumentReference;
struct DocumentScriptResult;
struct ChartIconChoice {
  size_t matched = 0;
  std::vector<std::u16string> missing;
  // Empty slots leave those categories untouched. Images have already been decoded by the file picker.
  base::OnceCallback<void(std::vector<std::string>, base::OnceCallback<void(DocumentScriptResult)>)> resume;
};

struct DocumentScriptResult {
  DocumentScriptResult();
  ~DocumentScriptResult();
  DocumentScriptResult(DocumentScriptResult&&);
  std::unique_ptr<ChartIconChoice> icon_choice;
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
  std::vector<WordCommentEdit> added_comments;
  std::map<std::string, WordBookmarkEdit> added_bookmarks;
  std::vector<WordBodyEdit> word_body_edits;
  std::vector<WordRevisionDecision> revision_decisions;
  std::vector<WordTableResize> word_table_resizes;
  std::map<size_t, std::string> paragraph_styles;
  std::map<std::string, std::map<size_t, std::string>> story_styles;
  std::optional<bool> refresh_toc;
  std::map<std::string, bool> comment_resolutions;
  std::map<std::string, std::u16string> comment_authors;
  std::map<NoteKey, std::u16string> word_note_edits;
  std::map<std::string, WordThreadEdit> comment_edits;
  std::map<size_t, WordCheckboxValue> form_values;
  SlideObjectEdits slide_objects;
  std::map<int, SlideFillEdit> shape_fills;
  std::map<int, SlideOutlineEdit> shape_outlines;
  std::map<size_t, std::u16string> speaker_note_edits;
  bool submitted_edits = false;
  bool refresh_character_styles = false;
  std::map<int, gfx::Vector2d> shape_offsets;
  std::map<int, gfx::Size> picture_sizes;
  std::map<int, SlideTransformEdit> shape_transforms;  // Final local size and angle per object.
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
  std::vector<DocumentObjectMention> mentioned_objects;
  bool shape_fillable = false;
  bool shape_alignable = false;
  bool shape_resizable = false;
  bool shape_rotatable = false;
  std::optional<size_t> title;
  gfx::Range line = gfx::Range::InvalidRange();
  std::vector<CellRange> sheet_selection_areas;
  std::optional<size_t> table_anchor;
  std::optional<DocumentEdits::WorkbookTabs> workbook_tabs;
  bool form_fields_only = false;
  struct ShapePaint {
    std::optional<uint32_t> fill, stroke;  // Resolved ARGB colors.
    bool picture = false, pattern = false;
    SlideGradient gradient, stroke_gradient;
    double width = 0;
    std::string dash;
  };
  std::map<std::string, std::string> picture_icon_names;
  std::map<int, ShapePaint> paints;
  std::map<int, std::shared_ptr<const OfficeChart>> charts;
  struct BodyChart {
    std::string id, type;
    size_t block;
    std::shared_ptr<const OfficeChart> chart;
    std::optional<size_t> latest_data;
    std::u16string title;
    int first_slice_angle = 0;
  };
  std::vector<BodyChart> body_charts;
  struct NoteParagraph { std::u16string text; bool can_edit; };
  std::map<NoteKey, NoteParagraph> word_note_paragraphs;
  std::vector<std::u16string> statistics_notes;
  std::shared_ptr<const DocumentReference> reference;
};

std::u16string SheetDisplayText(const OfficeDocument& document, const Block& cell, const Calculation& calculated,
                                std::optional<uint32_t>* color = nullptr, const DifferentialStyle* format = nullptr);

// The worker owns the snapshot. Only the caller may commit the result.
void RunDocumentScript(std::string script, const OfficeDocument& document, WordScriptPage page, Cursor cursor,
                   std::optional<CharacterFormat> typing,
                   base::OnceCallback<void(DocumentScriptResult)> reply, AiCommandTiming timing);

}  // namespace croffice
#endif
