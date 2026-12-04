#include "crOffice/script/word_script.h"

#include "crOffice/script/excel_range.h"
#include "crOffice/engine/model.h"

#include "ui/views/controls/textfield/textfield.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <mutex>
#include <set>
#include <tuple>
#include <utility>

#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/memory/raw_ref.h"
#include "base/i18n/break_iterator.h"
#include "base/i18n/case_conversion.h"
#include "base/numerics/safe_conversions.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "base/strings/string_util.h"
#include "base/threading/watchdog.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "third_party/abseil-cpp/absl/cleanup/cleanup.h"
#include "base/time/time.h"
#include "crOffice/grit/croffice_strings.h"
#include "crOffice/word_layout.h"
#include "gin/array_buffer.h"
#include "gin/converter.h"
#include "gin/function_template.h"
#include "gin/public/isolate_holder.h"
#include "gin/v8_initializer.h"
#include "third_party/icu/source/common/unicode/utf16.h"
#include "ui/base/resource/resource_bundle.h"
#include "ui/base/l10n/l10n_util.h"
#include "v8/include/v8.h"

namespace croffice {

DocumentScriptResult::DocumentScriptResult() = default;
DocumentScriptResult::~DocumentScriptResult() = default;
DocumentScriptResult::DocumentScriptResult(DocumentScriptResult&&) = default;

std::u16string SheetDisplayText(const OfficeDocument& document, const Block& cell, const Calculation& calculated,
                                std::optional<uint32_t>* color, const DifferentialStyle* format) {
  if (color) color->reset();
  if (calculated) {
    if (auto* flag = std::get_if<bool>(&calculated->value))
      return l10n_util::GetStringUTF16(*flag ? IDS_CROFFICE_TRUE : IDS_CROFFICE_FALSE);
    return document.CellDisplay(cell, color, calculated, format);
  }
  if (document.EnteredFormula(cell) || (cell.HasStoredFormula() && !cell.formula_cache))
    return l10n_util::GetStringUTF16(IDS_CROFFICE_RECALC_PENDING);
  auto value = document.CellDisplay(cell, color, {}, format);
  if (cell.IsBooleanValue()) {
    const auto raw = cell.CellValueText();
    if (!raw.empty())
      value = l10n_util::GetStringUTF16(raw == u"1" || base::EqualsCaseInsensitiveASCII(raw, u"true") ? IDS_CROFFICE_TRUE : IDS_CROFFICE_FALSE);
  }
  if (cell.HasStoredFormula()) {
    if (!document.CurrentFormulaCache(cell))
      return l10n_util::GetStringFUTF16(IDS_CROFFICE_STALE_VALUE, value);
  }
  return value;
}

namespace {

const std::string* Literal(const base::DictValue& item, std::string_view key) {
  const auto* text = item.FindString(key);
  if (!text || text->size() > 65536 || !base::IsStringUTF8(*text) ||
      std::ranges::any_of(*text, [](unsigned char c) { return c < 32 && c != '\t'; }) ||
      text->contains("\xef\xbf\xbe") || text->contains("\xef\xbf\xbf")) return nullptr;
  return text;
}

std::optional<WordDraft> ReadDraftParagraphs(const base::ListValue& paragraphs) {
  if (paragraphs.empty() || paragraphs.size() > 256) return {};
  WordDraft draft;
  for (const auto& value : paragraphs) {
    const auto* item = value.GetIfDict();
    if (!item) return {};
    const auto* text = Literal(*item, "text");
    const auto* role = item->FindString("role");
    if (!text || !role) return {};
    DraftRole style;
    if (*role == "title") style = DraftRole::kTitle;
    else if (*role == "heading") style = DraftRole::kHeading;
    else if (*role == "body") style = DraftRole::kBody;
    else if (*role == "signature") style = DraftRole::kSignature;
    else return {};
    if (!draft.roles.empty()) draft.text.push_back(u'\n');
    draft.roles.push_back(style);
    draft.text.append(base::UTF8ToUTF16(*text));
    if (draft.text.size() > 65536) return {};
  }
  if (draft.text.find_first_not_of(u" \n\t") == draft.text.npos) return {};
  return draft;
}

bool PlainText(std::u16string_view text, bool allow_line_breaks = false) {
  return std::ranges::none_of(text, [allow_line_breaks](char16_t c) {
    return (c < 0x20 && !(allow_line_breaks && c == u'\n')) || c == 0xfffe || c == 0xffff;
  });
}

std::optional<uint32_t> ParseRgbColor(const base::Value& value) {
  if (!value.is_string()) return {};
  std::string_view color = value.GetString();
  if (color.size() != 7 || color.front() != '#') return {};
  color.remove_prefix(1);
  uint32_t rgb;
  if (!std::ranges::all_of(color, base::IsHexDigit<char>) || !base::HexStringToUInt(color, &rgb)) return {};
  return rgb;
}

bool ParseFormat(const base::DictValue& values, CharacterFormat& format) {
  if (values.empty()) return false;
  for (const auto [key, value] : values) {
    if (key == "bold" && value.is_bool()) format.bold = value.GetBool();
    else if (key == "italic" && value.is_bool()) format.italic = value.GetBool();
    else if (key == "baseline" && value.is_string()) {
      if (value.GetString() == "normal") format.baseline = Run::Baseline::kNormal;
      else if (value.GetString() == "superscript") format.baseline = Run::Baseline::kSuperscript;
      else if (value.GetString() == "subscript") format.baseline = Run::Baseline::kSubscript;
      else return false;
    } else if (key == "strike" && value.is_bool()) format.strike = value.GetBool();
    else if (key == "underline" && value.is_string()) {
      format.underline = Run::ParseUnderline(value.GetString());
      if (!format.underline) return false;
    } else if (key == "color") {
      auto rgb = ParseRgbColor(value);
      if (!rgb) return false;
      format.rgb = *rgb;
    } else if (key == "highlight") {
      if (value.is_none() || (value.is_string() && value.GetString() == "none")) {
        format.highlight.emplace(std::nullopt);
      } else {
        if (!value.is_string()) return false;
        const auto* it = std::ranges::find(kWordHighlights, value.GetString(), &std::pair<std::string_view, uint32_t>::first);
        if (it == std::end(kWordHighlights)) return false;
        format.highlight.emplace(it->second);
      }
    } else if (key == "name" && value.is_string()) {
      const auto name = base::UTF8ToUTF16(value.GetString());
      if (name.empty() || name.size() > 255 || !PlainText(name)) return false;
      format.family = value.GetString();
    } else if (key == "size" && (value.is_int() || value.is_double())) {
      const double half = value.GetDouble() * 2;
      if (half < 1 || half > 768 || std::floor(half) != half) return false;
      format.half_points = static_cast<int>(half);
    } else return false;
  }
  return true;
}

base::DictValue RangeFont(const Block& block, gfx::Range range, const CharacterFormat* typing) {
  base::DictValue common;
  auto collect = [&](const Run& run, int32_t cp) {
    const bool complex = run.UsesComplexStyle(cp);
    const auto& family = WordFontFamily(run, cp);
    const int half = complex && run.complex_half_points ? run.complex_half_points : run.half_points;
    base::DictValue font;
    font.Set("name", typing && typing->family ? *typing->family : family.empty() ? run.family : family);
    const int size = typing && typing->half_points ? *typing->half_points : half;
    font.Set("size", size ? base::Value(size / 2.0) : base::Value());
    font.Set("bold", typing && typing->bold ? *typing->bold : complex ? run.complex_bold : run.bold);
    font.Set("italic", typing && typing->italic ? *typing->italic : complex ? run.complex_italic : run.italic);
    font.Set("underline", Run::UnderlineName(typing && typing->underline ? *typing->underline : run.underline));
    const auto baseline = typing && typing->baseline ? *typing->baseline : run.baseline;
    font.Set("baseline", baseline == Run::Baseline::kNormal ? "normal" :
                         baseline == Run::Baseline::kSuperscript ? "superscript" : "subscript");
    font.Set("strike", typing && typing->strike ? *typing->strike : run.strike);
    const auto rgb = typing && typing->rgb ? typing->rgb : run.rgb;
    font.Set("color", rgb ? base::StringPrintf("#%06X", *rgb) : "auto");
    const auto highlight = typing && typing->highlight ? *typing->highlight : run.highlight;
    std::string_view name = "none";
    for (const auto& [key, color] : kWordHighlights)
      if (highlight == color) name = key;
    font.Set("highlight", name);
    if (common.empty()) common = std::move(font);
    else {
      for (const auto [key, value] : font)
        if (*common.Find(key) != value) common.Set(key, base::Value());
    }
  };
  size_t offset = 0;
  const Run* caret = range.is_empty() ? &block.TypingAt(range.start()) : nullptr;
  for (const auto& run : block.runs) {
    const auto end = offset + run.text.size();
    if (&run == caret) {
      int32_t pos = std::min<size_t>(range.start() - offset, run.text.size());
      UChar32 cp = 0;
      if (pos) U16_PREV(run.text, 0, pos, cp);
      else if (!run.text.empty()) U16_NEXT(run.text, pos, static_cast<int32_t>(run.text.size()), cp);
      collect(run, cp);
      break;
    }
    if (end > range.start() && offset < range.end()) {
      int32_t i = std::max<size_t>(range.start(), offset) - offset;
      const int32_t limit = std::min<size_t>(range.end(), end) - offset;
      const std::string* previous_family = nullptr;
      bool previous_complex = false;
      while (i < limit) {
        UChar32 cp;
        U16_NEXT(run.text, i, limit, cp);
        const auto& family = WordFontFamily(run, cp);
        const bool complex = run.UsesComplexStyle(cp);
        if (&family != previous_family || complex != previous_complex) collect(run, cp);
        previous_family = &family;
        previous_complex = complex;
      }
    }
    offset = end;
    if (!range.is_empty() && offset >= range.end()) break;
  }
  if (common.empty()) collect(block.mark, 0);
  return common;
}

// Public distances use points. Preserve exact direct values, since the layout also
// stores rounded logical pixels for values inherited from paragraph styles.
base::DictValue DescribeParagraph(const Block& block, const gfx::FontList& fallback) {
  using P = ParagraphProperty;
  auto points = [&](P key, int pixels) {
    auto it = block.paragraph_patch.find(key);
    return it == block.paragraph_patch.end() ? pixels * 0.75 : it->second / 20.0;
  };
  base::DictValue out;
  for (bool right : {false, true}) {
    const auto chars = block.word_side_indents[block.bidi][right].chars;
    const int pixels = WordSideIndent(block, right, &fallback);
    out.Set(right ? "rightIndent" : "leftIndent", chars ? pixels * .75 : points(right ? P::kRight : P::kLeft, pixels));
    if (chars) out.Set(right ? "rightIndentCharacters" : "leftIndentCharacters", *chars / 100.0);
  }
  const double first = points(P::kFirstTwips, block.first_indent);
  out.Set("firstLineIndent", std::max(first, 0.0));
  out.Set("hangingIndent", std::max(-first, 0.0));
  if (block.first_indent_chars) out.Set("firstLineCharacters", *block.first_indent_chars / 100.0);
  out.Set("spaceBefore", block.fixed_auto_spacing && block.auto_before ? 5.0 : points(P::kBefore, WordSpacingPixels(block, true, &fallback)));
  out.Set("spaceAfter", block.fixed_auto_spacing && block.auto_after ? 10.0 : points(P::kAfter, WordSpacingPixels(block, false, &fallback)));
  if (block.line_rule == ParagraphFormat::LineRule::kAuto)
    out.Set("lineSpacing", block.line < 0 ? 1.0 : block.line / 240.0);
  else out.Set(block.line_rule == ParagraphFormat::LineRule::kExact ? "lineSpacingPoints" : "minimumLineSpacingPoints",
               block.line / 20.0);
  out.Set("contextualSpacing", block.contextual_spacing);
  out.Set("keepWithNext", block.keep_next);
  out.Set("pageBreakBefore", block.page_break);
  return out;
}

bool ParseParagraph(const base::DictValue& dict, ParagraphPatch& patch) {
  using P = ParagraphProperty;
  if (dict.empty() || (dict.contains("leftIndent") && dict.contains("leftIndentCharacters")) ||
      (dict.contains("rightIndent") && dict.contains("rightIndentCharacters")) ||
      (dict.contains("firstLineIndent") && dict.contains("hangingIndent")) ||
      (dict.contains("lineSpacing") && dict.contains("lineSpacingPoints"))) return false;
  for (const auto [key, value] : dict) {
    if (key == "keepWithNext" || key == "pageBreakBefore" || key == "contextualSpacing") {
      if (!value.is_bool()) return false;
      patch[key == "keepWithNext" ? P::kKeepNext : key == "pageBreakBefore" ? P::kPageBreak : P::kContextualSpacing] = value.GetBool();
      continue;
    }
    P prop;
    if (key == "leftIndent") prop = P::kLeft;
    else if (key == "rightIndent") prop = P::kRight;
    else if (key == "leftIndentCharacters") prop = P::kLeftChars;
    else if (key == "rightIndentCharacters") prop = P::kRightChars;
    else if (key == "firstLineIndent" || key == "hangingIndent") prop = P::kFirstTwips;
    else if (key == "spaceBefore") prop = P::kBefore;
    else if (key == "spaceAfter") prop = P::kAfter;
    else if (key == "lineSpacing") prop = P::kMultiple;
    else if (key == "lineSpacingPoints") prop = P::kExact;
    else return false;
    auto number = value.GetIfDouble();
    const bool chars = prop == P::kLeftChars || prop == P::kRightChars;
    if (!number || (*number < 0 && !chars && prop != P::kLeft && prop != P::kRight)) return false;
    double units = std::round(*number * (chars ? 100 : prop == P::kMultiple ? 240 : 20));
    if (std::abs(units) > 31680 || ((prop == P::kMultiple || prop == P::kExact) && units < 1)) return false;
    patch[prop] = static_cast<int>(key == "hangingIndent" ? -units : units);
  }
  return true;
}

// Owns private copies only. Failed scripts never publish their working state.
class Session {
 public:
  Session(std::map<size_t, Block> blocks, std::unique_ptr<OfficeDocument> model, WordScriptPage page,
          Cursor cursor, std::optional<CharacterFormat> typing, std::unique_ptr<gfx::FontList> default_font, bool codex)
      : blocks_(std::move(blocks)), model_(std::move(model)), page_(std::move(page)), default_font_(std::move(default_font)),
        track_ranges_(codex && model_->format == "docx"), next_id_(blocks_.empty() ? 0 : blocks_.rbegin()->first + 1), cursor_(cursor), typing_(std::move(typing)) {
    if (model_->format == "pptx") {
      live_offsets_ = model_->shape_offsets;
      std::set<int> seen;
      for (const auto& [id, block] : blocks_) {
        const auto shape = model_->slide_shapes.find(block.shape);
        if (shape == model_->slide_shapes.end() || (shape->second.type != "shape" && shape->second.type != "textBox")) continue;
        if (!seen.insert(block.shape).second) single_text_paragraphs_.erase(block.shape);
        else if (block.editable) single_text_paragraphs_.emplace(block.shape, id);
      }
    }
    if (model_->format == "docx") {
      word_order_.reserve(blocks_.size());
      for (const auto& [id, block] : blocks_) word_order_.push_back(id);
    }
  }

  std::string Invoke(std::string input, bool write) {
    auto req = base::JSONReader::ReadDict(input, base::JSON_PARSE_RFC);
    if (!req) return R"({"error":"Invalid request."})";
    const auto previous_count = result_.page_replacements;
    if (write) {
      result_.page_replacements.reset();
      result_.sheet_summary.clear();
    }
    if (write && page_.form_fields_only) {
      const auto* op = req->FindString("op");
      if (!op || (*op != "setFormField" && *op != "history"))
        Fail("Only form fields can be filled in this mode.", IDS_CROFFICE_SCRIPT_READ_ONLY);
    }
    auto value = result_.error.empty() ? Dispatch(*req) : std::nullopt;
    if (write) {
      // Report a page total only if every queued write was a replacement there.
      if (result_.submitted_edits && !previous_count) result_.page_replacements.reset();
      if (result_.page_replacements) *result_.page_replacements += previous_count.value_or(0);
      result_.submitted_edits = true;
    }
    if (!value) {
      if (result_.error.empty()) Fail("Invalid arguments for this operation.");
      base::DictValue error;
      error.Set("error", result_.error);
      return base::WriteJson(error).value_or("{}");
    }
    return base::WriteJson(*value).value_or("");
  }

  base::DictValue Metadata() const {
    base::ListValue ids;
    for (const auto& [i, block] : blocks_)
      if (block.body_paragraph) ids.Append(static_cast<int>(i));
    base::DictValue out;
    out.Set("format", model_->format);
    out.Set("canUndo", page_.can_undo);
    out.Set("canRedo", page_.can_redo);
    base::ListValue sheets;
    auto append_sheet = [&](size_t i, bool hidden) {
      sheets.Append(base::DictValue().Set("index", static_cast<int>(i)).Set("name", model_->sections.at(i))
          .Set("hidden", hidden));
    };
    for (auto i : model_->visible_sheets) append_sheet(i, false);
    for (auto i : model_->hidden_sheets) append_sheet(i, true);
    if (model_->format == "pptx") {
      base::ListValue slides;
      for (size_t i = 0; i < model_->sections.size(); ++i)
        slides.Append(base::DictValue().Set("index", static_cast<int>(i)).Set("name", model_->slide_names.contains(i) ? model_->slide_names.at(i) : std::u16string())
            .Set("hidden", model_->hidden_slides.contains(i)));
      out.Set("slides", std::move(slides));
    }
    base::ListValue areas;
    for (const auto& area : page_.sheet_selection_areas) areas.Append(area.first.Name() + ":" + area.last.Name());
    if (!page_.selected_chart_id.empty()) out.Set("selectedChartId", page_.selected_chart_id);
    out.Set("selectionAreas", std::move(areas));
    out.Set("sheets", std::move(sheets));
    out.Set("sheetCount", static_cast<int>(model_->sections.size()));
    out.Set("hasSelection", blocks_.contains(cursor_.block));
    if (blocks_.contains(cursor_.block) && page_.line.IsValid() &&
        page_.line.GetMax() <= blocks_.at(cursor_.block).Text().size()) {
      out.Set("line", base::DictValue().Set("id", static_cast<int>(cursor_.block))
          .Set("start", static_cast<int>(page_.line.start())).Set("end", static_cast<int>(page_.line.end()))
          .Set("version", 0));
    }
    if (page_.title) out.Set("title", static_cast<int>(*page_.title));
    if (page_.sheet_selection) out.Set("selectionAddress", page_.sheet_selection->first.Name() + ":" + page_.sheet_selection->last.Name());
    out.Set("body", std::move(ids));
    out.Set("sections", static_cast<int>(model_->word_sections.size()));
    out.Set("section", static_cast<int>(page_.section));
    out.Set("page", static_cast<int>(page_.number));
    return out;
  }

  DocumentScriptResult Finish(std::string error) {
    if (!error.empty()) result_.error = std::move(error);
    if (result_.error.empty()) {
      result_.report_only = !result_.report.empty() && !result_.submitted_edits;
      for (size_t id = 0; id < model_->checkboxes.size(); ++id) {
        const auto& field = model_->checkboxes[id];
        if (field.original != field.current) result_.form_values.emplace(id, field.current);
      }
      for (const auto& part : changed_stories_)
        result_.word_edits.stories.parts.emplace(part, std::move(model_->word_stories.at(part)));
      for (auto& [id, ranges] : result_.word_feedback_ranges) {
        std::ranges::sort(ranges);
        size_t count = 0;
        for (gfx::Range range : ranges) {
          if (count && (range == ranges[count - 1] || range.start() < ranges[count - 1].end())) {
            ranges[count - 1].set_end(std::max(ranges[count - 1].end(), range.end()));
          } else ranges[count++] = range;
        }
        ranges.resize(count);
      }
      result_.cursor = cursor_;
      result_.typing = std::move(typing_);
      for (const auto& [action, first] : appended_cells_) {
        auto& edit = result_.word_table_resizes[action];
        const int count = edit.kind == WordTableResize::Kind::kAppendColumn ? edit.rows : edit.columns;
        edit.cells.reserve(count);
        for (int i = 0; i < count; ++i) {
          result_.paragraph_styles.erase(first + i);  // The new paragraph carries its final style.
          edit.cells.push_back(std::move(blocks_.at(first + i)));
        }
      }
      // Native style actions address the reparsed document, including newly
      // inserted table paragraphs. Translate snapshot handles in document order.
      if (!inserted_.empty() && (!result_.paragraph_styles.empty() || !result_.chapter_moves.empty() || !result_.word_table_resizes.empty())) {
        std::vector<size_t> positions(next_id_);
        auto styles = std::exchange(result_.paragraph_styles, {});
        size_t position = 0;
        auto remap = [&](size_t id) {
          positions[id] = position;
          if (auto it = styles.find(id); it != styles.end())
            result_.paragraph_styles.emplace(position, std::move(it->second));
          ++position;
        };
        for (size_t id = 0; id < original_count_; ++id) {
          remap(id);
          if (auto it = inserted_.find(id); it != inserted_.end())
            for (size_t cell : it->second) remap(cell);
        }
        for (auto& edit : result_.word_table_resizes) edit.anchor = positions.at(edit.anchor);
        for (auto& cut : result_.chapter_moves) {
          cut.first = positions.at(cut.first);
          cut.middle = positions.at(cut.middle);
          if (cut.end != SIZE_MAX) cut.end = positions.at(cut.end);
        }
      }
      for (const auto& [anchor, ids] : inserted_) {
        auto& cells = result_.word_edits.inserted[anchor];
        for (auto id : ids) cells.push_back(std::move(blocks_.at(id)));
      }
      for (size_t id : changed_)
        if (id < original_count_) result_.paragraphs.emplace(id, std::move(blocks_.at(id)));
      if (model_->format == "xlsx" && (!result_.tab_actions.empty() || !pending_outlines_.empty() || workbook_ || recalculated_)) {
        if (!FlushWorkbookTabs(/*finishing=*/true)) return std::move(result_);
        if (workbook_) {
          result_.workbook = std::move(workbook_);
          return std::move(result_);
        }
      }
      for (const auto& part : edited_chart_books_) {
        const auto& book = *chart_books_.at(part);
        auto edits = book.Changes();
        if (!edits.empty()) result_.chart_workbooks.push_back({part, book.snapshot, std::make_shared<DocumentEdits>(std::move(edits))});
      }
      for (const auto& key : sheet_writes_) {
        auto index = model_->CellPosition(key.first, key.second);
        const auto style = model_->blocks.at(index).cell_style;
        if (style >= initial_styles_) {
          const auto& format = model_->cell_styles.at(style);
          result_.cell_styles.try_emplace(style, format);
          if (auto it = model_->number_formats.find(format.number_format); it != model_->number_formats.end())
            result_.number_formats.insert(*it);
        }
        result_.cells[key].emplace(std::move(model_->blocks.at(index)));
      }
    }
    return std::move(result_);
  }

 private:
  using Ranges = std::map<size_t, std::vector<gfx::Range>>;

  std::optional<base::Value> Fail(std::string reason, int message = IDS_CROFFICE_SCRIPT_ARGUMENT) {
    result_.error_message = message;
    result_.error = std::move(reason);
    return std::nullopt;
  }

  Block& Get(size_t id) {
    auto it = story_by_id_.find(id);
    if (it == story_by_id_.end()) return blocks_.at(id);
    return model_->word_stories.at(it->second.first).at(it->second.second);
  }

  base::DictValue Target(size_t id, gfx::Range range) {
    base::DictValue out;
    out.Set("id", static_cast<int>(id));
    out.Set("version", versions_[id]);
    out.Set("start", static_cast<int>(range.start()));
    out.Set("end", static_cast<int>(range.end()));
    return out;
  }

  static std::string Reference(const std::map<std::string, std::string>& refs, const std::string& kind) {
    auto it = refs.find(kind);
    return it == refs.end() ? std::string() : it->second;
  }

  std::optional<std::string> ResolveStory(const base::DictValue& scope, bool independent) {
    auto index = scope.FindInt("section");
    auto header = scope.FindBool("header");
    const auto* kind = scope.FindString("kind");
    if (!index || *index < 0 || static_cast<size_t>(*index) >= model_->word_sections.size() ||
        !header || !kind || (*kind != "first" && *kind != "even" && *kind != "default")) {
      Fail("Specify an existing section and a first, even, or default story.");
      return {};
    }
    return ResolveStory(*index, *header, *kind, independent);
  }

  std::string FirstPageStoryKind(size_t index) const {
    const auto parity = page_.first_even.find(index);
    return model_->even_headers && parity != page_.first_even.end() && parity->second ? "even" : "default";
  }

  std::optional<std::string> ResolveStory(size_t index, bool header, const std::string& kind,
                                          bool independent, std::optional<std::string> copy_from = {}) {
    auto& section = model_->word_sections[index];
    auto& refs = header ? section.headers : section.footers;
    const auto part = Reference(refs, kind);
    if (!independent) return part;
    const bool enable = kind == "first" && !section.title_page;
    if (!copy_from && !enable && !part.empty()) {
      size_t uses = 0;
      for (const auto& other : model_->word_sections) {
        for (const auto& [slot, name] : header ? other.headers : other.footers)
          if (name == part) ++uses;
      }
      if (uses == 1) return part;
    }
    if (enable && model_->even_headers && !page_.first_even.contains(index)) {
      Fail("Wait for pagination to finish before separating the first-page story.");
      return {};
    }
    const auto first_kind = FirstPageStoryKind(index);
    const auto source = copy_from.value_or(enable ? Reference(refs, first_kind) : part);
    auto& companion = header ? section.footers : section.headers;
    StorySetup setup{static_cast<size_t>(index), header, kind, source, part, enable,
                     Reference(companion, first_kind), Reference(companion, "first")};
    if (!section.setup_editable || (!source.empty() && !model_->word_stories.contains(source))) {
      Fail("The section or its source header/footer cannot be edited.", IDS_CROFFICE_SCRIPT_READ_ONLY);
      return {};
    }
    if (setup.section + 1 < model_->word_sections.size()) {
      const auto& next = model_->word_sections[setup.section + 1];
      if (!next.setup_editable && (!next.direct_story_refs.contains({header, kind}) ||
          (enable && setup.companion != setup.previous_companion && !next.direct_story_refs.contains({!header, "first"})))) {
        Fail("The next section is protected and inherits this header/footer.", IDS_CROFFICE_SCRIPT_READ_ONLY);
        return {};
      }
    }
    std::string key = "/story/" + base::NumberToString(index) + (header ? "/header/" : "/footer/") + kind;
    while (model_->word_stories.contains(key)) key += "~";
    model_->word_stories[key] = source.empty() ? std::vector<Block>{model_->EmptyStoryParagraph()}
                                                : model_->word_stories.at(source);
    refs[kind] = key;
    if (enable) {
      section.title_page = true;
      if (setup.companion.empty()) companion.erase("first");
      else companion["first"] = setup.companion;
    }
    result_.word_edits.stories.bindings.emplace_back(key, std::move(setup));
    changed_stories_.insert(key);
    return key;
  }

  const std::vector<size_t>& StoryIds(const std::string& part) {
    auto [it, fresh] = story_ids_.try_emplace(part);
    if (fresh && !part.empty()) {
      auto story = model_->word_stories.find(part);
      if (story != model_->word_stories.end()) {
        for (size_t i = 0; i < story->second.size(); ++i) {
          story_by_id_.emplace(next_id_, std::pair{part, i});
          it->second.push_back(next_id_++);
        }
      }
    }
    return it->second;
  }

  void MarkChanged(size_t id) {
    auto it = story_by_id_.find(id);
    if (it == story_by_id_.end()) changed_.insert(id);
    else changed_stories_.insert(it->second.first);
  }

  // Ordinary text can span styled runs. A field, break, or positioned tab
  // divides a story into distinct editable text segments.
  static std::vector<gfx::Range> StoryText(const Block& block) {
    std::vector<gfx::Range> ranges;
    size_t start = 0, offset = 0, tab = 0;
    auto flush = [&] {
      if (start != offset) ranges.emplace_back(start, offset);
      start = offset;
    };
    for (size_t i = 0; i < block.runs.size(); ++i) {
      while (tab < block.position_tabs.size() && block.position_tabs[tab].before_run == i) {
        flush();
        ++tab;
      }
      const auto& run = block.runs[i];
      if (run.field_content || run.source_break || run.text == u"\t") {
        flush();
        offset += run.text.size();
        start = offset;
      } else offset += run.text.size();
    }
    flush();
    return ranges;
  }

  void TextChanged(size_t id, base::span<const gfx::Range> matches, size_t length) {
    auto remap = [&](size_t pos, bool leading) {
      size_t old = 0, output = 0;
      for (const auto& match : matches) {
        if (pos < match.start() || (leading && pos == match.start())) break;
        output += match.start() - old + length;
        old = match.end();
        if (pos <= old) return output;
      }
      return output + pos - old;
    };
    if (track_ranges_ && id < original_count_) {
      auto& previous = result_.word_feedback_ranges[id];
      std::vector<gfx::Range> written;
      written.reserve(matches.size());
      size_t old_end = 0, new_end = 0;
      for (const auto& match : matches) {
        const size_t start = new_end + match.start() - old_end;
        new_end = start + length;
        old_end = match.end();
        written.emplace_back(start, new_end);
      }
      // Earlier operations used the coordinates before this batch. Translate
      // their endpoints without rescanning every match for every endpoint.
      auto translate = [&](size_t pos, bool right) -> size_t {
        auto next = std::ranges::upper_bound(matches, pos, {}, &gfx::Range::start);
        if (next == matches.begin()) return pos;
        const size_t i = next - matches.begin() - 1;
        if (pos == matches[i].start())
          return right && matches[i].is_empty() ? written[i].end() : written[i].start();
        if (pos < matches[i].end()) return right ? written[i].start() : written[i].end();
        return written[i].end() + pos - matches[i].end();
      };
      for (auto& range : previous) {
        // An insertion at an adjacent boundary belongs to the new change.
        const size_t start = translate(range.start(), true);
        const size_t end = translate(range.end(), false);
        range = gfx::Range(std::min(start, end), std::max(start, end));
      }
      if (previous.empty()) previous = std::move(written);
      else previous.insert(previous.end(), written.begin(), written.end());
    }
    if (id == cursor_.block) {
      cursor_.selection = gfx::Range(remap(cursor_.selection.start(), false), remap(cursor_.selection.end(), false));
      typing_.reset();
    }
    auto page = page_.ranges.find(id);
    if (page != page_.ranges.end()) {
      for (auto& range : page->second) {
        for (size_t edge : {range.start(), range.end()}) {
          auto it = std::ranges::lower_bound(matches, edge, {}, &gfx::Range::start);
          if (it != matches.begin() && std::prev(it)->end() > edge) page_stale_ = true;
        }
        range = gfx::Range(remap(range.start(), true), remap(range.end(), false));
      }
    }
    ++versions_[id];
    MarkChanged(id);
  }

  void AppendBodyText(size_t id, std::vector<size_t>& ids) const {
    const auto& block = blocks_.at(id);
    if (block.body_paragraph || block.table_id >= 0 || block.inserted_table) ids.push_back(id);
    if (auto cells = inserted_.find(id); cells != inserted_.end())
      ids.insert(ids.end(), cells->second.begin(), cells->second.end());
  }

  std::optional<std::vector<size_t>> ChapterParagraphs(const base::DictValue& scope) const {
    const auto heading = scope.FindInt("chapter");
    const auto nested = scope.FindBool("includeSubchapters");
    if (!heading || *heading < 0 || !nested) return {};
    auto first = std::ranges::find(word_order_, size_t(*heading));
    if (first == word_order_.end()) return {};
    const auto& root = blocks_.at(*first);
    if (!root.body_paragraph || root.outline >= 9) return {};
    std::vector<size_t> ids;
    for (auto it = first; it != word_order_.end(); ++it) {
      const auto& block = blocks_.at(*it);
      if (it != first && block.body_paragraph && block.outline < 9 &&
          (!*nested || block.outline <= root.outline)) break;
      AppendBodyText(*it, ids);
    }
    return ids;
  }

  std::optional<base::Value> Search(const base::DictValue& req, const std::string* replacement_arg) {
    const auto* scope = req.Find("scope");
    const auto* needle_arg = req.FindString("needle");
    if (!scope || !needle_arg || needle_arg->empty()) return Fail("A nonempty literal search string is required.");
    const auto needle = base::UTF8ToUTF16(*needle_arg);
    const auto replacement = replacement_arg ? base::UTF8ToUTF16(*replacement_arg) : std::u16string();
    if (!PlainText(needle) || (replacement_arg && !PlainText(replacement)))
      return Fail("Search and replacement must be single-line text.");
    const auto* options = req.FindDict("options");
    std::string occurrence = "all";
    bool whole_word = false, match_case = true;
    if (options) {
      for (const auto [key, value] : *options) {
        if (key == "wholeWord" && value.is_bool()) whole_word = value.GetBool();
        else if (key == "matchCase" && value.is_bool() && model_->format == "docx") match_case = value.GetBool();
        else if (key == "occurrence" && value.is_string()) occurrence = value.GetString();
        else return Fail("Unknown replacement option.");
      }
      if (occurrence != "all" && occurrence != "first" && occurrence != "even" && occurrence != "odd")
        return Fail("Unknown occurrence filter.");
    }
    const auto pattern = match_case ? needle : base::i18n::FoldCase(needle);
    size_t matched = 0, replaced = 0;
    Ranges targets;
    std::optional<std::vector<size_t>> body_order;
    auto whole = [&](size_t id) {
      size_t length = 0;
      for (const auto& run : Get(id).runs) length += run.text.size();
      targets[id].emplace_back(0, length);
    };
    if (model_->format == "pptx") {
      if (!replacement_arg) return {};
      const auto shape = scope->is_dict() ? scope->GetDict().FindInt("shape") : std::nullopt;
      const auto section = scope->is_dict() ? scope->GetDict().FindInt("section") : std::nullopt;
      if (!section || *section < 0 || size_t(*section) >= model_->sections.size()) return {};
      for (const auto& [id, block] : blocks_)
        if (block.section == size_t(*section) && (!shape || block.shape == *shape)) whole(id);
    } else if (scope->is_string() && scope->GetString() == "body") {
      body_order.emplace();
      for (size_t id : word_order_) AppendBodyText(id, *body_order);
      for (size_t id : *body_order) whole(id);
    } else if (scope->is_string() && scope->GetString() == "page") {
      if (page_stale_) return Fail("An edit crossed the captured page boundary. Run the page operation in a new script.", IDS_CROFFICE_SCRIPT_RANGE);
      targets = page_.ranges;
      if (replacement_arg) result_.page_replacements = 0;
    } else if (scope->is_dict() && scope->GetDict().contains("chapter")) {
      body_order = ChapterParagraphs(scope->GetDict());
      if (!body_order) return Fail("The chapter is no longer available.");
      for (size_t id : *body_order) whole(id);
    } else if (scope->is_dict() && scope->GetDict().contains("section")) {
      auto part = ResolveStory(scope->GetDict(), false);
      if (!part) return {};
      for (size_t id : StoryIds(*part)) whole(id);
    } else if (scope->is_dict()) {
      const auto& range = scope->GetDict();
      auto id = range.FindInt("id"), start = range.FindInt("start"), end = range.FindInt("end");
      if (!id || (!blocks_.contains(*id) && !story_by_id_.contains(*id)) || !start || !end ||
          *start < 0 || *start > *end || static_cast<size_t>(*end) > Get(*id).Text().size() ||
          range.FindInt("version") != versions_[*id]) return Fail("Stale range. Obtain a new range after changing text.", IDS_CROFFICE_SCRIPT_RANGE);
      targets[*id].emplace_back(*start, *end);
    } else return Fail("Unknown search scope.");

    base::ListValue found;
    std::vector<size_t> ordered_targets;
    if (body_order) ordered_targets = std::move(*body_order);
    else {
      for (const auto& [id, ranges] : targets) ordered_targets.push_back(id);
    }
    for (size_t id : ordered_targets) {
      const auto& ranges = targets.at(id);
      auto& block = Get(id);
      const auto text = block.Text();
      std::vector<gfx::Range> matches;
      std::optional<base::i18n::BreakIterator> boundaries;
      if (whole_word) {
        boundaries.emplace(text, base::i18n::BreakIterator::BREAK_WORD);
        if (!boundaries->Init()) return Fail("Cannot determine word boundaries.");
      }
      auto scan = [&](size_t begin, size_t end) {
        const auto segment = std::u16string_view(text).substr(begin, end - begin);
        std::u16string folded;
        std::vector<size_t> offsets;
        auto haystack = segment;
        if (!match_case) {
          offsets.push_back(0);
          for (size_t i = 0; i < segment.size();) {
            const size_t length = U16_IS_LEAD(segment[i]) && i + 1 < segment.size() &&
                U16_IS_TRAIL(segment[i + 1]) ? 2 : 1;
            if (segment[i] < 128) folded.push_back(base::ToLowerASCII(segment[i]));
            else folded += base::i18n::FoldCase(segment.substr(i, length));
            i += length;
            offsets.resize(folded.size() + 1, std::u16string_view::npos);
            offsets.back() = i;
          }
          haystack = folded;
        }
        for (size_t pos = 0; (pos = haystack.find(pattern, pos)) != haystack.npos;) {
          const size_t after = pos + pattern.size();
          if (!match_case && (offsets[pos] == segment.npos || offsets[after] == segment.npos)) {
            ++pos;
            continue;
          }
          const size_t start = begin + (match_case ? pos : offsets[pos]);
          const size_t stop = begin + (match_case ? after : offsets[after]);
          pos = after;
          if (boundaries && !(boundaries->IsStartOfWord(start) && boundaries->IsEndOfWord(stop))) continue;
          ++matched;
          if ((occurrence == "first" && matched != 1) || (occurrence == "even" && matched % 2) ||
              (occurrence == "odd" && !(matched % 2))) continue;
          matches.emplace_back(start, stop);
        }
      };
      if (story_by_id_.contains(id)) {
        const auto segments = StoryText(block);
        for (const auto& range : ranges)
          for (const auto& segment : segments) {
            const auto intersection = range.Intersect(segment);
            if (intersection.IsValid() && !intersection.is_empty()) scan(intersection.start(), intersection.end());
          }
      } else for (const auto& range : ranges) scan(range.start(), range.end());
      if (matches.empty()) continue;
      if (!replacement_arg) {
        for (const auto& match : matches) found.Append(Target(id, match));
      } else {
        std::erase_if(matches, [&](gfx::Range match) {
          return std::u16string_view(text).substr(match.start(), match.length()) == replacement;
        });
        if (matches.empty()) continue;
        if (!block.editable) return Fail("A match is in a read-only paragraph.", IDS_CROFFICE_SCRIPT_READ_ONLY);
        size_t offset = 0;
        auto match = matches.begin();
        for (const auto& run : block.runs) {
          while (match != matches.end() && match->end() <= offset) ++match;
          offset += run.text.size();
          if (match != matches.end() && match->start() < offset && !run.text.empty() && run.IsProtectedField())
            return Fail("A match is in protected text.", IDS_CROFFICE_SCRIPT_READ_ONLY);
        }
        for (const auto& span : matches) {
          if (replacement.size() <= span.length()) continue;
          const size_t growth = replacement.size() - span.length();
          if (growth > remaining_growth_) return Fail("The replacement exceeds the script text limit.");
          remaining_growth_ -= growth;
        }
        OfficeDocument::RewriteRanges(block, matches, replacement, nullptr);
        TextChanged(id, matches, replacement.size());
        replaced += matches.size();
        if (result_.page_replacements) *result_.page_replacements += matches.size();
      }
    }
    if (model_->format == "docx" && !result_.word_search_matched.value_or(false))
      result_.word_search_matched = matched != 0;
    if (!replacement_arg) return base::Value(std::move(found));
    base::DictValue summary;
    summary.Set("matched", static_cast<double>(matched));
    summary.Set("replaced", static_cast<double>(replaced));
    if (scope->is_string() && scope->GetString() == "page") summary.Set("pageNumber", static_cast<int>(page_.number));
    return base::Value(std::move(summary));
  }

  static base::Value OutlineLevel(const Block& block) {
    return block.outline >= 0 && block.outline < 9 ? base::Value(block.outline + 1) : base::Value();
  }

  std::optional<base::Value> ReadParagraphs(const base::DictValue& req) {
    const auto* fields = req.FindList("fields");
    int skip = req.FindInt("offset").value_or(0);
    int remaining = req.FindInt("limit").value_or(static_cast<int>(kMaxDocumentBlocks));
    if (!fields || skip < 0 || remaining < 0) return {};
    for (const auto& field : *fields)
      if (!field.is_string() || (field.GetString() != "text" && field.GetString() != "editable" &&
          field.GetString() != "alignment" && field.GetString() != "styleId" && field.GetString() != "outlineLevel" &&
          field.GetString() != "paragraphFormat")) return {};
    base::ListValue rows;
    for (size_t id : word_order_) {
      const auto& block = blocks_.at(id);
      if (!remaining) break;
      if (!block.body_paragraph) continue;
      if (skip) { --skip; continue; }
      --remaining;
      base::DictValue row;
      for (const auto& field : *fields) {
        const auto& name = field.GetString();
        if (name == "text") row.Set(name, block.Text());
        else if (name == "editable") row.Set(name, block.editable);
        else if (name == "styleId") row.Set(name, block.style);
        else if (name == "outlineLevel") row.Set(name, OutlineLevel(block));
        else if (name == "alignment") row.Set(name, block.alignment == "both" ? "Justified" : block.DisplayAlignment());
        else row.Set(name, DescribeParagraph(block, *default_font_));
      }
      rows.Append(std::move(row));
    }
    return base::Value(std::move(rows));
  }

  std::optional<base::Value> SectionPage(const base::DictValue& req, bool write) {
    const auto section = req.FindInt("section");
    if (!section || *section < 0 || size_t(*section) >= model_->word_sections.size()) return {};
    auto& item = model_->word_sections[*section];
    if (write) {
      const auto* patch = req.FindDict("setup");
      if (!patch || patch->empty()) return {};
      PageSetup setup;
      for (const auto [key, value] : *patch) {
        if (key == "landscape" && value.is_bool()) setup.landscape = value.GetBool();
        else if (key == "paper" && value.is_string()) {
          if (value.GetString() == "A4") setup.paper = PageSetup::Paper::kA4;
          else if (value.GetString() == "Letter") setup.paper = PageSetup::Paper::kLetter;
          else return {};
        } else {
          auto points = value.GetIfDouble();
          if (!points || std::abs(*points) > 1584 || (*points < 0 && key != "top" && key != "bottom")) return {};
          const int twips = static_cast<int>(std::round(*points * 20));
          if (key == "left") setup.left = twips;
          else if (key == "right") setup.right = twips;
          else if (key == "top") setup.top = twips;
          else if (key == "bottom") setup.bottom = twips;
          else if (key == "header") setup.header = twips;
          else if (key == "footer") setup.footer = twips;
          else return {};
        }
      }
      if (!model_->CanSetPage(*section, setup)) return Fail("The section is protected or the page dimensions are invalid.");
      item.SetGeometry(*setup.Resolve(item.geometry));
      result_.word_edits.pages[*section] = item.geometry;
    }
    const auto& p = item.geometry;
    base::DictValue out;
    out.Set("width", p.width / 20.0);
    out.Set("height", p.height / 20.0);
    out.Set("left", p.left / 20.0);
    out.Set("right", p.right / 20.0);
    out.Set("top", p.top / 20.0);
    out.Set("bottom", p.bottom / 20.0);
    out.Set("header", p.header / 20.0);
    out.Set("footer", p.footer / 20.0);
    out.Set("landscape", p.landscape);
    return base::Value(std::move(out));
  }

  auto TableKey(size_t id) const {
    const auto& block = blocks_.at(id);
    return std::tuple{id >= original_count_, block.inserted_table, block.formula_table, block.table_id};
  }

  base::Value Tables(bool current = false) const {
    base::ListValue tables;
    std::map<decltype(TableKey(0)), size_t> indices;
    auto append = [&](size_t id) {
      const auto& cell = blocks_.at(id);
      if (cell.table_id < 0 && !cell.inserted_table) return;
      if (current) {
        auto caret = blocks_.find(cursor_.block);
        if (caret == blocks_.end() || TableKey(cursor_.block) != TableKey(id)) return;
      }
      // Newly staged table IDs live in a separate namespace from committed IDs.
      auto [it, fresh] = indices.try_emplace(
          TableKey(id), tables.size());
      if (fresh) tables.Append(base::ListValue());
      base::DictValue entry;
      entry.Set("id", static_cast<int>(id));
      entry.Set("row", cell.row);
      entry.Set("column", cell.column);
      entry.Set("span", cell.grid_span);
      entry.Set("columns", cell.table_columns);
      entry.Set("source", static_cast<int>(cell.source_index));
      if (cell.merge_anchor) entry.Set("anchor", static_cast<int>(*cell.merge_anchor));
      tables[it->second].GetList().Append(std::move(entry));
    };
    for (size_t i : word_order_) {
      append(i);
      if (auto it = inserted_.find(i); it != inserted_.end())
        for (auto id : it->second) append(id);
    }
    if (current) return tables.empty() ? base::Value() : std::move(tables.front());
    return base::Value(std::move(tables));
  }

  std::optional<base::Value> SummarizeRange(size_t sheet, CellRange range, const base::ListValue* metrics, bool visible_only) {
    if (!metrics || metrics->empty() || metrics->size() > 6) return Fail("Specify summary metrics.");
    bool numbers = false, rows = false;
    for (const auto& item : *metrics) {
      if (!item.is_string()) return {};
      const auto& name = item.GetString();
      if (name != "sum" && name != "count" && name != "average" && name != "min" && name != "max" && name != "rowCount")
        return Fail("Unknown summary metric.");
      numbers |= name != "rowCount";
      rows |= name == "rowCount";
    }
    size_t count = 0;
    int populated_rows = 0, previous_row = 0;
    long double sum = 0;
    double low = 0, high = 0;
    if (!model_->VisitSheetCells(sheet, range, [&](const Block& cell) {
          const auto& styles = model_->worksheet_styles[sheet];
          if (visible_only && (styles.Hidden({cell.row, cell.column}) || styles.filtered_rows.contains(cell.row))) return true;
          if (rows && cell.row != previous_row && HasExcelRowData(cell)) {
            ++populated_rows;
            previous_row = cell.row;
          }
          if (!numbers) return true;
          const auto value = model_->CalculatedValue(cell);
          if (!value && (model_->EnteredFormula(cell) || (cell.HasStoredFormula() &&
              (!cell.formula_cache || !model_->CurrentFormulaCache(cell))))) return false;
          auto n = value ? value->Number() : cell.IsBooleanValue() ? std::nullopt : model_->CellNumber(cell);
          if (n) {
            low = count ? std::min(low, *n) : *n;
            high = count ? std::max(high, *n) : *n;
            sum += *n;
            ++count;
          }
          return true;
        })) return Fail("Cannot summarize a range with unavailable formula results.");
    base::DictValue out;
    std::u16string summary;
    for (const auto& item : *metrics) {
      const auto& name = item.GetString();
      if (out.contains(name)) continue;
      std::optional<double> value;
      if (name == "rowCount") value = populated_rows;
      else if (name == "count") value = count;
      else if (name == "sum") value = static_cast<double>(sum);
      else if (count) value = name == "average" ? static_cast<double>(sum / count) : name == "min" ? low : high;
      if (value && !std::isfinite(*value)) return Fail("Summary exceeds the numeric range.");
      out.Set(name, value ? base::Value(*value) : base::Value());
      if (!summary.empty()) summary += u"  ·  ";
      summary += base::ASCIIToUTF16(base::ToUpperASCII(name) + "(" + range.first.Name() + ":" + range.last.Name() + ")") + u" = " +
          (value ? base::NumberToString16(*value) : u"–");
    }
    result_.sheet_summary = std::move(summary);
    return base::Value(std::move(out));
  }

  std::optional<base::Value> WriteSheetValue(size_t sheet, CellAddress at, const base::Value& value, bool formula,
                                             bool* was_changed = nullptr) {
    std::u16string text;
    CellInputType type = CellInputType::kBlank;
    if (formula) {
      if (!value.is_string()) return Fail("A formula must be a string beginning with '='.");
      text = base::UTF8ToUTF16(value.GetString());
      if (text.size() < 2 || text.front() != u'=' || text.size() > 8193) return Fail("Invalid formula.");
      type = CellInputType::kFormula;
    } else if (value.is_string()) {
      type = CellInputType::kText;
      text = base::UTF8ToUTF16(value.GetString());
    } else if (auto n = value.GetIfDouble()) {
      type = CellInputType::kNumber;
      text = base::NumberToString16(*n);
    } else if (value.is_bool()) {
      type = CellInputType::kBoolean;
      text = value.GetBool() ? u"1" : u"0";
    } else if (!value.is_none()) return {};
    bool changed = false;
    if (!model_->SetScriptCell(sheet, at, std::move(text), type, changed))
      return Fail("Cannot write " + at.Name() + ". Check protection, merged cells, validation and cell limits.");
    if (was_changed) *was_changed = changed;
    if (changed) sheet_writes_.emplace(sheet, at);
    return base::Value(true);
  }

  bool ParseSheetFormat(const base::DictValue* patch, CharacterFormat& font, std::optional<uint32_t>& fill,
                        CellStyleEdit& layout) {
    const auto invalid = [&](const char* reason) { Fail(reason); return false; };
    if (!patch || patch->empty()) return false;
    for (const auto [key, value] : *patch) {
      if (key == "underline" && value.is_string()) {
        const auto& mode = value.GetString();
        if (mode == "none") layout.font.underline = SheetUnderline::kNone;
        else if (mode == "single") layout.font.underline = SheetUnderline::kSingle;
        else if (mode == "double") layout.font.underline = SheetUnderline::kDouble;
        else if (mode == "singleAccounting") layout.font.underline = SheetUnderline::kSingleAccounting;
        else if (mode == "doubleAccounting") layout.font.underline = SheetUnderline::kDoubleAccounting;
        else return invalid("Invalid underline style.");
      } else if (key == "verticalAlignment" && value.is_string()) {
        layout.vertical = value.GetString();
        if (layout.vertical != "top" && layout.vertical != "center" && layout.vertical != "bottom" &&
            layout.vertical != "justify" && layout.vertical != "distributed") return invalid("Invalid vertical alignment.");
      } else if (key == "size") {
        const auto points = value.GetIfDouble();
        if (!points || *points < 1 || *points > 409) return invalid("Font size must be between 1 and 409 points.");
        layout.font.points = *points;
      } else if (key == "bold" || key == "italic" || key == "color" || key == "name") {
        if (!ParseFormat(base::DictValue().Set(key, value.Clone()), font)) return false;
      } else if (key == "fill") {
        CharacterFormat color;
        if (!ParseFormat(base::DictValue().Set("color", value.Clone()), color)) return false;
        fill = color.rgb;
      } else if (key == "horizontalAlignment" && value.is_string()) {
        layout.horizontal = value.GetString();
        if (layout.horizontal != "general" && layout.horizontal != "left" &&
            layout.horizontal != "center" && layout.horizontal != "right" && layout.horizontal != "fill" &&
            layout.horizontal != "justify" && layout.horizontal != "distributed" &&
            layout.horizontal != "centerContinuous") return invalid("Unsupported horizontal alignment.");
      } else if (key == "wrapText" && value.is_bool()) {
        layout.wrap = value.GetBool();
      } else if (key == "numberFormat" && value.is_string()) {
        const auto& code = value.GetString();
        if (!PlainText(base::UTF8ToUTF16(code)) || !(layout.number = model_->InternNumberFormat(code)))
          return invalid("Invalid number format.");
      } else return false;
    }
    return true;
  }

  std::optional<base::Value> ReadSheetRange(const base::DictValue& req, size_t sheet, CellRange range, bool paged) {
    const bool visible = paged && req.FindBool("visibleOnly").value_or(false);
    const auto& styles = model_->worksheet_styles.at(sheet);
    std::vector<int> columns;
    base::ListValue column_addresses;
    for (int col = range.first.column; col <= range.last.column; ++col) {
      if (visible) {
        const auto hidden = styles.hidden_columns.lower_bound(col);
        if (hidden != styles.hidden_columns.end() && hidden->second <= col) continue;
        auto name = CellAddress{1, col}.Name();
        name.pop_back();
        column_addresses.Append(std::move(name));
      }
      columns.push_back(col);
    }
    const int width = columns.size();
    const int max_rows = width ? 65536 / width : 65536;
    const int first = paged ? req.FindInt("cursor").value_or(range.first.row) : range.first.row;
    const int limit = paged ? req.FindInt("limit").value_or(std::min(256, max_rows)) : range.last.row - first + 1;
    if (first < range.first.row || first > range.last.row || limit < 1 || limit > max_rows)
      return Fail("Specify a cursor within the range and at most 65536 cells per page.");
    std::vector<int> row_numbers;
    int next = first;
    while (width && next <= range.last.row) {
      if (visible && styles.RowHidden(next)) {
        next = std::max(next + 1, styles.row_geometry.RowAtOffset(styles.row_geometry.Offset(next)));
        continue;
      }
      if (visible && styles.filtered_rows.contains(next)) { ++next; continue; }
      if (static_cast<int>(row_numbers.size()) == limit) break;
      row_numbers.push_back(next++);
    }
    const int last_row = range.last.row;
    if (!width) next = last_row + 1;
    const int height = row_numbers.size();
    if (height) {
      range.first.row = row_numbers.front();
      range.last.row = row_numbers.back();
    }
    const auto* fields = req.FindList("fields");
    if (!fields || fields->empty() || (paged && fields->size() > 3)) return Fail("Select values, formulas or text.");
    base::DictValue out;
    for (const auto& field : *fields) {
      if (!field.is_string()) return {};
      const auto& name = field.GetString();
      if (name != "values" && name != "text" && name != "formulas") return {};
      if (paged && out.contains(name)) return Fail("Select each page field once.");
      base::ListValue rows;
      for (int r = 0; r < height; ++r) {
        base::ListValue row;
        for (int c = 0; c < width; ++c) row.Append(name == "text" ? base::Value("") : base::Value());
        rows.Append(std::move(row));
      }
      out.Set(name, std::move(rows));
    }
    auto* values = out.FindList("values");
    auto* texts = out.FindList("text");
    auto* formulas = out.FindList("formulas");
    size_t payload = 0;
    int returned = height;
    const bool complete = !height || model_->VisitSheetCells(sheet, range, [&](const Block& cell) {
      if (cell.runs.empty() && !cell.HasStoredFormula() && !cell.sheet_formula) return true;
      int r = cell.row - range.first.row, c = cell.column - range.first.column;
      if (visible) {
        const auto row = std::ranges::lower_bound(row_numbers, cell.row);
        const auto column = std::ranges::lower_bound(columns, cell.column);
        if (row == row_numbers.end() || *row != cell.row || column == columns.end() || *column != cell.column)
          return true;
        r = row - row_numbers.begin();
        c = column - columns.begin();
      }
      if (formulas) {
        auto formula = model_->FormulaTooltip(cell);
        if (!formula.empty()) {
          payload += formula.size();
          (*formulas)[r].GetList()[c] = base::Value(formula);
        }
      }
      if (values || texts) {
        const auto calculated = model_->CalculatedValue(cell);
        const bool pending = !calculated && (model_->EnteredFormula(cell) ||
            (cell.HasStoredFormula() && !cell.formula_cache));
        if (texts) {
          auto text = SheetDisplayText(*model_, cell, calculated);
          payload += text.size();
          (*texts)[r].GetList()[c] = base::Value(text);
        }
        if (values && !pending) {
          auto& value = (*values)[r].GetList()[c];
          if (calculated) {
            if (auto number = calculated->Number()) value = base::Value(*number);
            else if (auto* flag = std::get_if<bool>(&calculated->value)) value = base::Value(*flag);
            else {
              auto serialized = calculated->Serialize();
              payload += serialized.size();
              value = base::Value(std::move(serialized));
            }
          } else if (cell.IsBooleanValue()) {
            const auto raw = cell.CellValueText();
            value = base::Value(raw == u"1" || base::EqualsCaseInsensitiveASCII(raw, u"true"));
          } else if (auto number = model_->CellNumber(cell)) value = base::Value(*number);
          else {
            auto raw = cell.CellValueText();
            payload += raw.size();
            const auto input = cell.runs.empty() ? std::nullopt : cell.runs.front().input_type;
            if (!raw.empty() || input == CellInputType::kText || (cell.string_cache && !input))
              value = base::Value(raw);
          }
        }
      }
      if (payload <= (16u << 20)) return true;
      returned = r;  // The visitor is in worksheet order. Discard the partial row.
      return false;
    });
    if (!complete && (!paged || !returned || returned == height)) return Fail("Read this range in smaller chunks.");
    if (!paged) return base::Value(std::move(out));
    base::ListValue rows;
    for (int i = 0; i < returned; ++i) {
      base::DictValue row;
      row.Set("rowNumber", row_numbers[i]);
      for (auto [name, matrix] : out) row.Set(name, std::move(matrix.GetList()[i]));
      rows.Append(std::move(row));
    }
    if (returned < height) next = row_numbers[returned];
    base::DictValue page;
    page.Set("rows", std::move(rows));
    page.Set("nextCursor", next <= last_row ? base::Value(next) : base::Value());
    if (visible) page.Set("columnAddresses", std::move(column_addresses));
    return base::Value(std::move(page));
  }

  std::optional<base::Value> SheetRange(const base::DictValue& req, const std::string& op) {
    const auto sheet = req.FindInt("sheet");
    const auto* address = req.FindString("address");
    auto range = address ? CellRange::Parse(*address) : std::nullopt;
    if (!sheet || *sheet < 0 || !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet)) || !range)
      return Fail("Specify a visible worksheet and an A1 cell or rectangular range.");
    if (op == "sheetRead" || op == "sheetReadPage") return ReadSheetRange(req, *sheet, *range, op == "sheetReadPage");
    if (op == "sheetSummary")
      return SummarizeRange(*sheet, *range, req.FindList("metrics"), req.FindBool("visibleOnly").value_or(false));
    if (op == "sheetMatrix") {
      const auto* matrix = req.FindList("matrix");
      if (!CellAddress::Parse(*address) || !matrix || matrix->empty() || !(*matrix)[0].is_list())
        return Fail("writeMatrix requires one starting cell and a nonempty rectangular matrix.");
      const size_t width = (*matrix)[0].GetList().size();
      if (!width || width > size_t(16384 - range->first.column) ||
          matrix->size() > size_t(1048577 - range->first.row) || matrix->size() > 65536 / width)
        return Fail("The matrix exceeds the worksheet or 65536-cell limit.");
      range->last.row += static_cast<int>(matrix->size()) - 1;
      range->last.column += static_cast<int>(width) - 1;
    }
    const int height = range->last.row - range->first.row + 1, width = range->last.column - range->first.column + 1;
    const bool filtered = op == "sheetRowFormat" || op == "sheetRowValues";
    if (!filtered && height > 65536 / width) return Fail("Read or write at most 65536 cells per range.");
    if (op == "sheetFormat" || filtered) {
      CharacterFormat font;
      std::optional<uint32_t> fill;
      CellStyleEdit layout{};
      const auto* values = req.FindList("values");
      if (op != "sheetRowValues" && !ParseSheetFormat(req.FindDict("format"), font, fill, layout)) return {};
      std::vector<int> columns;
      std::vector<int> rows;
      if (filtered) {
        const auto* targets = req.FindList("columns");
        if (!targets || targets->empty() || targets->size() > size_t(width)) return Fail("Specify named columns.");
        std::set<int> unique;
        for (const auto& value : *targets) {
          auto index = value.GetIfInt();
          if (!index || *index < range->first.column || *index > range->last.column || !unique.insert(*index).second)
            return Fail("Invalid or repeated column.");
          columns.push_back(*index);
        }
        if (op == "sheetRowValues" && (!values || values->size() != columns.size()))
          return Fail("Supply one value per target column.");
        auto matches = MatchingExcelRows(*model_, req, *sheet, *range, 65536 / columns.size(), result_.error);
        if (!matches) return {};
        rows = std::move(*matches);
      }
      const auto count = filtered ? static_cast<int64_t>(rows.size() * columns.size()) : range->CellCount();
      int modified = 0;
      for (int i = 0; i < count; ++i) {
        const CellAddress at = filtered ? CellAddress{rows[i / columns.size()], columns[i % columns.size()]}
                                       : range->AddressAt(i);
        bool changed = false;
        if (op == "sheetRowValues") {
          if (!WriteSheetValue(*sheet, at, (*values)[i % columns.size()], false, &changed)) return {};
        } else {
          if (!model_->SetScriptCellFormat(*sheet, at, font, fill, changed, layout))
            return Fail("Cannot format " + at.Name() + ". Check sheet protection, merged cells and cell limits.");
          if (changed) sheet_writes_.emplace(*sheet, at);
        }
        if (changed) ++modified;
      }
      if (filtered)
        return base::Value(base::DictValue().Set("matched", static_cast<int>(rows.size())).Set("modified", modified));
      return base::Value(true);
    }
    const auto* matrix = req.FindList("matrix");
    if (!matrix || matrix->size() != size_t(height)) return Fail("The matrix height must match the range.");
    for (int r = 0; r < height; ++r) {
      const auto* row = (*matrix)[r].GetIfList();
      if (!row || row->size() != size_t(width)) return Fail("The matrix width must match the range.");
      for (int c = 0; c < width; ++c) {
        const auto& value = (*row)[c];
        const CellAddress at{range->first.row + r, range->first.column + c};
        if (!WriteSheetValue(*sheet, at, value, op == "sheetFormulas")) return {};
      }
    }
    return base::Value(true);
  }

  std::optional<base::Value> SetStoryText(const base::DictValue& req) {
    auto part = ResolveStory(req, false);
    const auto* text = req.FindString("text");
    if (!part || !text) return {};
    const auto replacement = base::UTF8ToUTF16(*text);
    if (!PlainText(replacement) || replacement.size() > remaining_growth_) return Fail("Invalid story text.");
    const size_t index = *req.FindInt("section");
    const bool header = *req.FindBool("header");
    const auto& kind = *req.FindString("kind");
    auto& section = model_->word_sections[index];
    if (!section.setup_editable) return Fail("Read-only section.", IDS_CROFFICE_SCRIPT_READ_ONLY);
    if (kind == "even" && !model_->even_headers) {
      for (size_t i = 0; i < model_->word_sections.size(); ++i) {
        for (bool side : {false, true}) {
          const auto& refs = side ? model_->word_sections[i].headers : model_->word_sections[i].footers;
          const auto visible = Reference(refs, "default");
          if (visible != Reference(refs, "even") && !ResolveStory(i, side, "even", true, visible)) return {};
        }
      }
      model_->even_headers = true;
      result_.word_edits.stories.enable_even_headers = true;
    }
    const auto& refs = header ? section.headers : section.footers;
    const auto visible = Reference(refs, kind == "first" && !section.title_page ? FirstPageStoryKind(index) : kind);
    bool rich = false;
    if (!visible.empty()) {
      const auto it = model_->word_stories.find(visible);
      if (it == model_->word_stories.end()) return Fail("Unavailable header or footer.");
      const auto& paragraphs = it->second;
      if (std::ranges::any_of(paragraphs, [](const Block& b) { return !b.editable && !b.replaceable_story_drawing; }))
        return Fail("Read-only header or footer.", IDS_CROFFICE_SCRIPT_READ_ONLY);
      rich = paragraphs.size() != 1 || std::ranges::any_of(paragraphs, [](const Block& b) {
        return b.replaceable_story_drawing || !b.pictures.empty() || !b.floating_pictures.empty() ||
            !b.position_tabs.empty() || b.table_id >= 0 || std::ranges::any_of(b.runs, [](const Run& run) {
              return run.field_content || run.source_break;
            });
      });
    }
    part = ResolveStory(index, header, kind, true, rich ? std::optional(std::string()) : std::nullopt);
    if (!part) return {};
    result_.replaces_rich_story |= rich;
    auto& block = model_->word_stories.at(*part).front();
    const auto original = block.Text();
    if (original != replacement) {
      const gfx::Range entire(0, original.size());
      OfficeDocument::RewriteRanges(block, base::span_from_ref(entire), replacement, nullptr);
      remaining_growth_ -= replacement.size();
      ++versions_[StoryIds(*part).front()];
      changed_stories_.insert(*part);
    }
    return base::Value(true);
  }

  std::optional<base::Value> InsertTable(std::optional<size_t> anchor, const base::DictValue& req) {
    const auto rows = req.FindInt("rows"), columns = req.FindInt("columns");
    if (!rows || !columns || *rows < 1 || *columns < 1 || *columns > 63)
      return Fail("Expected a positive row count and 1 to 63 columns.");
    if (!anchor || *anchor >= original_count_ || !blocks_.contains(*anchor) ||
        !blocks_.at(*anchor).editable || !blocks_.at(*anchor).body_paragraph)
      return Fail("No editable body paragraph at the table insertion point.", IDS_CROFFICE_SCRIPT_TABLE_ANCHOR);
    std::optional<uint32_t> header_fill;
    if (const auto* color = req.Find("headerFill")) {
      header_fill = ParseRgbColor(*color);
      if (!header_fill) return Fail("Expected a header fill color in #RRGGBB format.");
    }
    auto cells = model_->TableCells(blocks_.at(*anchor), blocks_.size(), *rows, *columns, next_id_ + 1);
    if (cells.empty()) return Fail("Cannot fit the table at this paragraph within the document limits.");
    std::vector<size_t> ids;
    for (auto& cell : cells) {
      if (cell.row == 0 && header_fill) cell.cell_fill = WordShading{*header_fill};
      ids.push_back(next_id_);
      blocks_.emplace(next_id_++, std::move(cell));
    }
    auto& after = inserted_[*anchor];
    after.insert(after.begin(), ids.begin(), ids.end());
    page_stale_ = true;
    return base::Value(static_cast<int>(ids.front()));
  }

  std::optional<base::Value> ResizeWordTable(const base::DictValue& req, std::string_view op) {
    const auto id = req.FindInt("id"), rows = req.FindInt("rows"), cols = req.FindInt("columns");
    if (!id || !blocks_.contains(*id) || !rows || *rows < 1 || !cols || *cols < 1 || *cols > 63) return {};
    const auto& anchor = blocks_.at(*id);
    if ((anchor.table_id < 0 && !anchor.inserted_table) || model_->track_revisions ||
        model_->opening_viewport || anchor.section >= model_->word_sections.size() ||
        !model_->word_sections[anchor.section].setup_editable)
      return Fail("Cannot change this table structure in the current editing mode.", IDS_CROFFICE_SCRIPT_READ_ONLY);
    using Kind = WordTableResize::Kind;
    const bool column = op == "appendWordColumn";
    auto& actions = result_.word_table_resizes;
    if (op == "repeatWordHeaders") {
      const auto count = req.FindInt("count");
      if (!count || *count < 0 || *count > *rows) return Fail("Invalid number of repeating header rows.");
      actions.push_back({Kind::kRepeatHeaders, size_t(*id), *rows, *cols, *count, {}});
      page_stale_ = true;
      return base::Value(true);
    }
    const int count = column ? *rows : *cols;
    const auto* templates = req.FindList("templates");
    const auto* values = req.FindList("values");
    if (!templates || templates->size() != size_t(count) || !values || values->size() > size_t(count) ||
        (column && *cols == 63) || blocks_.size() + size_t(count) > kMaxDocumentBlocks)
      return Fail("The new row or column exceeds the table or document limits.");
    const bool insert = op == "insertWordRow";
    const int position = insert ? req.FindInt("position").value_or(-1) : *rows;
    const int donor_row = insert ? req.FindInt("donor").value_or(-1) : *rows - 1;
    if (insert && (position < 0 || position > *rows || donor_row < 0 || donor_row >= *rows ||
                   (position != donor_row && position != donor_row + 1))) return Fail("Invalid row insertion point.");
    appended_cells_.emplace_back(actions.size(), next_id_);
    actions.push_back({column ? Kind::kAppendColumn : Kind::kAppendRow, size_t(*id), *rows, *cols, 0, {},
                       position, donor_row});
    base::ListValue ids;
    for (int i = 0; i < count; ++i) {
      const auto& item = (*templates)[i];
      const auto source = item.GetIfInt();
      if (!item.is_none() && (!source || !blocks_.contains(*source))) return {};
      const auto& donor = source ? blocks_.at(*source) : anchor;
      auto& cell = blocks_[next_id_];
      static_cast<ParagraphFormat&>(cell) = static_cast<const ParagraphFormat&>(donor);
      cell.table_id = anchor.table_id;
      cell.inserted_table = anchor.inserted_table;
      cell.section = anchor.section;
      cell.cell_fill = donor.cell_fill;
      cell.row = column ? i : position;
      cell.column = column ? *cols : i;
      Run run = cell.mark;
      if (!donor.runs.empty()) {
        const auto& first = donor.runs.front();
        run.bold = first.bold;
        run.complex_bold = first.complex_bold;
        run.italic = first.italic;
        run.complex_italic = first.complex_italic;
        run.rgb = first.rgb;
        run.family = first.family;
        run.high_ansi_family = first.high_ansi_family;
        run.east_asian_family = first.east_asian_family;
        run.complex_family = first.complex_family;
        run.half_points = first.half_points;
        run.complex_half_points = first.complex_half_points;
      }
      if (run != cell.mark) {
        cell.cell_mark_format = std::make_shared<WordCellMarkFormat>(cell.mark, run);
        cell.mark = run;
      }
      if (size_t(i) < values->size()) {
        if (!(*values)[i].is_string()) return {};
        run.text = base::UTF8ToUTF16((*values)[i].GetString());
        if (!PlainText(run.text) || run.text.size() > remaining_growth_) return Fail("Invalid Word cell text.");
        remaining_growth_ -= run.text.size();
      }
      cell.runs.push_back(std::move(run));
      ids.Append(static_cast<int>(next_id_++));
    }
    page_stale_ = true;
    return base::Value(std::move(ids));
  }

  std::optional<base::Value> ReadWordMatrix(const base::DictValue& req) {
    const auto* matrix = req.FindList("matrix");
    if (!matrix || matrix->empty() || !matrix->front().is_list()) return {};
    const size_t columns = matrix->front().GetList().size();
    if (!columns || matrix->size() > 65536 / columns) return Fail("Word table rectangle is too large.");
    base::ListValue result;
    size_t units = 0;
    for (const auto& line : *matrix) {
      const auto* row = line.GetIfList();
      if (!row || row->size() != columns) return {};
      base::ListValue values;
      for (const auto& entry : *row) {
        if (entry.is_none()) {
          values.Append(base::Value());
          continue;
        }
        const auto* ids = entry.GetIfList();
        if (!ids || ids->empty()) return {};
        std::u16string text;
        for (size_t i = 0; i < ids->size(); ++i) {
          const auto id = (*ids)[i].GetIfInt();
          if (!id || !blocks_.contains(*id)) return {};
          const auto& block = blocks_.at(*id);
          if (block.table_id < 0 && !block.inserted_table) return {};
          const auto paragraph = block.Text();
          units += paragraph.size() + (i != 0);
          if (units > (16u << 20)) return Fail("Read a smaller Word table rectangle.");
          if (i) text.push_back(u'\n');
          text += paragraph;
        }
        values.Append(text);
      }
      result.Append(std::move(values));
    }
    return base::Value(std::move(result));
  }

  std::optional<base::Value> EditTableCells(const base::DictValue& req) {
    const auto* cells = req.FindList("cells");
    const auto* texts = req.FindList("texts");
    const auto* font = req.FindDict("font");
    const auto* fill = req.Find("fill");
    CharacterFormat patch;
    const auto rgb = fill ? ParseRgbColor(*fill) : std::nullopt;
    if (!cells || cells->empty() || cells->size() > 65536 || !(fill || font || texts) ||
        (texts && texts->size() != cells->size()) || (fill && !rgb) || (font && !ParseFormat(*font, patch)))
      return Fail("Invalid Word cell edit.");
    for (size_t i = 0; i < cells->size(); ++i) {
      const auto* ids = (*cells)[i].GetIfList();
      if (!ids || ids->empty() || (texts && !(*texts)[i].is_string())) return {};
      auto replacement = texts ? base::UTF8ToUTF16((*texts)[i].GetString()) : std::u16string();
      if (!PlainText(replacement) || replacement.size() > remaining_growth_) return Fail("Invalid Word cell text.");
      remaining_growth_ -= replacement.size();
      for (const auto& item : *ids) {
        auto id = item.GetIfInt();
        if (!id || *id < 0 || !blocks_.contains(*id)) return {};
        auto& block = blocks_.at(*id);
        if (!block.editable || (block.table_id < 0 && !block.inserted_table))
          return Fail("This table cell is read-only.", IDS_CROFFICE_SCRIPT_READ_ONLY);
        if (texts && block.Text() != replacement) {
          const gfx::Range whole(0, block.Text().size());
          OfficeDocument::RewriteRanges(block, base::span_from_ref(whole), replacement, nullptr);
          TextChanged(*id, base::span_from_ref(whole), replacement.size());
        }
        replacement.clear();
        if (rgb) {
          block.cell_fill = WordShading{*rgb};
          block.edited_cell_fill = rgb;
        }
        if (font) {
          for (auto& run : block.runs) patch.Apply(run, run.text, /*all_scripts=*/true);
          if (block.Text().empty()) {
            Run before = block.mark;
            patch.Apply(block.mark, {}, /*all_scripts=*/true);
            if (block.mark != before)
              block.cell_mark_format = std::make_shared<WordCellMarkFormat>(
                  block.cell_mark_format ? block.cell_mark_format->inherited : before, block.mark);
          }
        }
        MarkChanged(*id);
      }
    }
    return base::Value(true);
  }

  OfficeDocument* ChartBook(const std::string& part) {
    if (part.empty()) return nullptr;
    auto [it, first] = chart_books_.try_emplace(part);
    if (first) {
      if (auto original = OfficeDocument::OpenChartWorkbook(model_->snapshot, part)) {
        it->second = original->SheetScriptSnapshot();
        it->second->snapshot = original->snapshot;
      }
    }
    return it->second.get();
  }

  std::optional<base::Value> SlideChart(const base::DictValue& req, std::string_view op, std::optional<int> section) {
    if (!section || *section < 0 || size_t(*section) >= model_->sections.size()) return Fail("Unknown slide.");
    if (op == "slideCharts") {
      base::ListValue list;
      for (const auto& [id, chart] : page_.charts) {
        const auto& shape = model_->slide_shapes.at(id);
        if (shape.section == size_t(*section))
          list.Append(base::DictValue().Set("id", id).Set("name", shape.name).Set("title", chart->title));
      }
      return base::Value(std::move(list));
    }
    const auto id = req.FindInt("shape");
    if (!id || !page_.charts.contains(*id) || model_->slide_shapes.at(*id).section != size_t(*section))
      return Fail("Unknown chart on this slide.");
    const auto& chart = *page_.charts.at(*id);
    auto* book = ChartBook(chart.embedded_workbook);
    auto reference = [&](const std::string& formula) -> OfficeChart::Reference {
      if (!book || formula.empty()) return {};
      auto ref = ooxml::ChartSourceRange(formula, *book, 0);
      return ref && ref->sheet < book->worksheet_styles.size() ? ref : std::nullopt;
    };
    if (op == "slideChartValues") {
      const auto* points = req.FindList("points");
      if (!book || !points || points->empty() || points->size() > 65536) return Fail("Specify editable embedded chart points.");
      std::map<int, OfficeChart::Reference> sources;
      std::set<std::pair<size_t, CellAddress>> targets;
      for (const auto& point : *points) {
        if (!point.is_dict()) return Fail("Invalid chart point.");
        const auto& entry = point.GetDict();
        const auto series = entry.FindInt("seriesIndex"), index = entry.FindInt("pointIndex");
        const auto value = entry.FindDouble("value");
        if (!series || size_t(*series) >= chart.series.size() || !index || *index < 0 || !value || !std::isfinite(*value))
          return Fail("Invalid chart series, point index or value.");
        auto [it, fresh] = sources.try_emplace(*series);
        if (fresh) it->second = reference(chart.series[*series].embedded_value_formula);
        const auto& ref = it->second;
        if (!ref || *index >= ref->cells.CellCount()) return Fail("The point has no editable embedded source cell.");
        const auto at = ref->cells.AddressAt(*index);
        if (!targets.emplace(ref->sheet, at).second) return Fail("Two chart points target the same cell.");
        bool changed = false;
        if (!book->SetScriptCell(ref->sheet, at, base::NumberToString16(*value), CellInputType::kNumber, changed))
          return Fail("Cannot edit chart source cell " + at.Name() + ".");
        if (changed) edited_chart_books_.insert(chart.embedded_workbook);
      }
      return base::Value(true);
    }
    base::ListValue series;
    size_t total = 0, text_units = 0;
    constexpr size_t kMaxLabelUnits = (16u << 20) / sizeof(char16_t);
    for (const auto& item : chart.series) {
      const auto values = reference(item.embedded_value_formula);
      const auto labels = reference(item.embedded_category_formula);
      const auto title = reference(item.embedded_name_formula);
      const size_t count = values ? size_t(values->cells.CellCount()) : item.values.size();
      total += count;
      if (total > 65536) return Fail("The chart exceeds the series data limit.");
      auto name = item.name;
      std::vector<std::optional<double>> numbers(count);
      std::vector<std::u16string> categories(count);
      if (!values) numbers = item.values;
      auto visit = [&](const OfficeChart::Reference& ref, auto consume) {
        return !ref || book->VisitSheetCells(ref->sheet, ref->cells, [&](const Block& cell) {
          const size_t index = cell.row - ref->cells.first.row + cell.column - ref->cells.first.column;
          if (index < count) consume(index, cell);
          return text_units <= kMaxLabelUnits;
        });
      };
      if (!visit(values, [&](size_t i, const Block& cell) {
            const auto value = ExcelKeyValue(*book, cell);
            if (value && std::holds_alternative<double>(*value)) numbers[i] = std::get<double>(*value);
          }) || !visit(labels, [&](size_t i, const Block& cell) {
            categories[i] = book->CellDisplay(cell, nullptr, book->CalculatedValue(cell));
            text_units += categories[i].size();
          }) || !visit(title, [&](size_t, const Block& cell) {
            name = book->CellDisplay(cell, nullptr, book->CalculatedValue(cell));
          })) return Fail("Cannot read the embedded chart data within the result limit.");
      text_units += name.size();
      base::ListValue data, names;
      for (size_t i = 0; i < count; ++i) {
        data.Append(numbers[i] ? base::Value(*numbers[i]) : base::Value());
        const auto& label = !labels && i < chart.categories.size() ? chart.categories[i] : categories[i];
        if (!labels) text_units += label.size();
        if (text_units > kMaxLabelUnits) return Fail("Chart labels exceed the result limit.");
        names.Append(label);
      }
      series.Append(base::DictValue().Set("index", static_cast<int>(series.size())).Set("name", name)
          .Set("hasValueSource", values.has_value()).Set("categories", std::move(names)).Set("values", std::move(data)));
    }
    return base::Value(std::move(series));
  }

  // Refresh the private package before a subsequent data operation needs the new
  // sheet names/order or rewritten formulas. Consecutive tab changes share a flush.
  bool FlushWorkbookTabs(bool finishing = false, DocumentEdits action = {}) {
    const bool data_edits = recalculated_ || !sheet_writes_.empty() || !result_.added_sheets.empty() || !result_.track_sizes.empty();
    action.outline_actions = std::move(pending_outlines_);
    pending_outlines_.clear();
    if (result_.tab_actions.empty() && !data_edits && action.empty()) return true;
    auto changes = model_->Changes();
    if (page_.workbook_tabs) changes.workbook_tabs = page_.workbook_tabs;
    for (const auto& [track, size] : result_.track_sizes) {
      changes.track_sizes[track] = size;
      changes.automatic_track_sizes.erase(track);
    }
    if (data_edits && action.empty()) action = std::exchange(changes, {});
    if (action.empty() && changes.empty() && result_.tab_actions.empty()) {
      recalculated_ = false;
      return true;
    }
    action.tab_actions = std::move(result_.tab_actions);
    result_.tab_actions.clear();
    const bool refreshing = action.refresh_pivots;
    auto next = OfficeDocument::ApplyPackageAction(model_->snapshot, std::move(changes), std::move(action));
    if (!next) {
      Fail(refreshing ? "Could not refresh the selected pivot table." : "Could not apply the worksheet edits.",
           refreshing ? IDS_CROFFICE_PIVOT_REFRESH_FAILED : IDS_CROFFICE_TAB_FAILED);
      return false;
    }
    if (!next->snapshot) return true;
    recalculated_ = false;
    if (!next->editor_sheet && workbook_) next->editor_sheet = workbook_->editor_sheet;
    workbook_ = std::move(next);
    if (!finishing) {
      model_ = workbook_->SheetScriptSnapshot();
      model_->snapshot = workbook_->snapshot;
    }
    sheet_writes_.clear();
    result_.track_sizes.clear();
    result_.added_sheets.clear();
    page_.workbook_tabs.reset();
    return true;
  }

  static std::optional<int> TableColumn(const SheetTable& table, std::string_view name) {
    auto it = table.columns.find(base::i18n::FoldCase(base::UTF8ToUTF16(name)));
    return it == table.columns.end() ? std::nullopt : std::optional(it->second);
  }

  std::optional<base::Value> AppendTableRows(const SheetTable& table, const base::ListValue& rows) {
    const size_t sheet = table.sheet;  // The flush replaces the model that owns table.
    if (rows.empty() || rows.size() > size_t(1048576 - table.range.last.row) ||
        rows.size() > 65536u / table.range.Width()) return Fail("Invalid table row count.");
    const int first = table.range.last.row + 1 - table.totals;
    CellRange extension{{table.range.last.row + 1, table.range.first.column},
                        {table.range.last.row + static_cast<int>(rows.size()), table.range.last.column}};
    if (!model_->VisitSheetCells(sheet, extension, [](const Block& b) { return !HasExcelRowData(b); }))
      return Fail("The table would overwrite data below it.");
    std::vector<std::pair<CellAddress, const base::Value*>> writes;
    int row = first;
    for (const auto& record : rows) {
      if (!record.is_dict()) return Fail("Supply records keyed by table column names.");
      std::set<int> seen;
      for (const auto [key, value] : record.GetDict()) {
        const auto col = TableColumn(table, key);
        if (!col || !seen.insert(*col).second || table.calculated_columns.contains(*col))
          return Fail("Unknown, duplicate or calculated table column.");
        writes.emplace_back(CellAddress{row, *col}, &value);
      }
      ++row;
    }
    const auto& filters = model_->worksheet_styles[sheet].filters;
    const bool filtered = std::ranges::any_of(filters, [&](const auto& item) {
      return item.part == table.part && !item.criteria.empty();
    });
    SheetValueFilter reapply{sheet, table.range.first};
    reapply.table_part = table.part;
    reapply.reapply = true;
    DocumentEdits action;
    action.extend_table.emplace(sheet, table.range.first);
    action.append_table_rows = static_cast<int>(rows.size());
    if (!FlushWorkbookTabs(false, std::move(action))) return {};
    for (const auto& [at, value] : writes)
      if (!WriteSheetValue(sheet, at, *value, false)) return {};
    if (filtered) {
      DocumentEdits refresh;
      refresh.filter = std::move(reapply);
      if (!FlushWorkbookTabs(false, std::move(refresh))) return {};
    }
    return base::Value(true);
  }

  std::optional<base::Value> UpdateTableRows(const base::DictValue& req, const SheetTable& table, bool upsert) {
    const auto* key_name = req.FindString("column");
    const auto key = key_name ? TableColumn(table, *key_name) : std::nullopt;
    const auto* records = req.FindList("records");
    if (!key || !records || records->empty() || records->size() > 65536) return Fail("Invalid key column or record count.");
    using Fields = std::map<int, const base::Value*>;
    std::map<SheetOperand, Fields> updates;
    std::vector<SheetOperand> input_order;
    size_t count = 0;
    for (const auto& record : *records) {
      if (!record.is_dict()) return Fail("Expected a table record.");
      Fields fields;
      std::optional<SheetOperand> id;
      for (const auto [field, value] : record.GetDict()) {
        const auto col = TableColumn(table, field);
        if (!col || ++count > 65536 || !fields.emplace(*col, &value).second)
          return Fail("Unknown or duplicate column, or too many input fields.");
        if (*col == *key) {
          if (value.is_string() && !value.GetString().empty()) id = base::UTF8ToUTF16(value.GetString());
          else if (value.is_bool()) id = value.GetBool();
          else if (auto n = value.GetIfDouble()) id = *n;
        } else if (table.calculated_columns.contains(*col)) return Fail("Cannot overwrite a calculated table column.");
      }
      fields.erase(*key);
      if (!id || (!upsert && fields.empty()) || !updates.emplace(*id, std::move(fields)).second)
        return Fail("Supply unique nonempty keys and valid update fields.");
      input_order.push_back(std::move(*id));
    }
    const CellRange keys{{table.range.first.row + table.headers, *key}, {table.range.last.row - table.totals, *key}};
    std::map<SheetOperand, int> rows;
    if (keys.first.row <= keys.last.row && !model_->VisitSheetCells(table.sheet, keys, [&](const Block& cell) {
          auto value = ExcelKeyValue(*model_, cell);
          if (!value || std::holds_alternative<std::monostate>(*value)) return false;
          const auto* text = std::get_if<std::u16string>(&*value);
          return (!text || !text->empty()) && rows.emplace(std::move(*value), cell.row).second;
        })) return Fail("The table key column contains empty, invalid or duplicate keys.");
    if (keys.first.row <= keys.last.row && rows.size() != size_t(keys.last.row - keys.first.row + 1))
      return Fail("The table key column contains empty cells.");
    base::ListValue additions;
    for (size_t i = 0; i < input_order.size(); ++i) {
      if (rows.contains(input_order[i])) continue;
      if (!upsert) return Fail("A requested key is missing from the table.");
      additions.Append((*records)[i].Clone());
    }
    int modified = 0;
    for (const auto& [id, fields] : updates) {
      if (!rows.contains(id)) continue;
      bool row_changed = false;
      for (const auto& [col, value] : fields) {
        bool changed = false;
        if (!WriteSheetValue(table.sheet, {rows.at(id), col}, *value, false, &changed)) return {};
        row_changed |= changed;
      }
      if (row_changed) ++modified;
    }
    if (upsert) {
      const int inserted = static_cast<int>(additions.size());
      if (inserted && !AppendTableRows(table, additions)) return {};
      return base::Value(base::DictValue().Set("inserted", inserted).Set("modified", modified)
          .Set("unchanged", static_cast<int>(updates.size()) - inserted - modified));
    }
    return base::Value(base::DictValue().Set("matched", static_cast<int>(updates.size())).Set("modified", modified));
  }

  static std::optional<SheetValueFilter::Custom> CustomTableFilter(const base::DictValue& req) {
    const auto* op = req.FindString("op");
    if (!op) return {};
    static constexpr std::pair<std::string_view, std::string_view> ops[] = {
        {"eq", "equal"}, {"ne", "notEqual"}, {"lt", "lessThan"}, {"lte", "lessThanOrEqual"},
        {"gt", "greaterThan"}, {"gte", "greaterThanOrEqual"}, {"contains", "equal"}};
    const auto it = std::ranges::find(ops, *op, [](const auto& pair) { return pair.first; });
    if (it == std::end(ops)) return {};
    std::u16string criterion;
    if (const auto* text = Literal(req, "value")) {
      const bool contains = *op == "contains";
      if (contains) criterion.push_back(u'*');
      for (char16_t ch : base::UTF8ToUTF16(*text)) {
        if ((contains || *op == "eq" || *op == "ne") && (ch == u'~' || ch == u'*' || ch == u'?'))
          criterion.push_back(u'~');
        criterion.push_back(ch);
      }
      if (contains) criterion.push_back(u'*');
    } else if (const auto n = req.FindDouble("value"); n && std::isfinite(*n) && *op != "contains") {
      criterion = base::NumberToString16(*n);
    } else return {};
    return SheetValueFilter::Custom{std::string(it->second), std::move(criterion)};
  }

  std::optional<base::Value> EditTable(const base::DictValue& req, const std::string& op) {
    const auto sheet = req.FindInt("sheet");
    const auto* name = req.FindString("table");
    if (!sheet || *sheet < 0 || !name || !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet))) return {};
    const auto it = model_->sheet_tables.find(base::i18n::FoldCase(base::UTF8ToUTF16(*name)));
    if (it == model_->sheet_tables.end() || it->second.sheet != size_t(*sheet)) return Fail("Unknown worksheet table.");
    const SheetTable& table = it->second;
    if (op == "tableFilters" || op == "tableSortState")
      return ReadTableRules(*model_, table, op == "tableSortState", result_.error);
    if (op == "tableUpdateByKey" || op == "tableUpsertByKey") return UpdateTableRows(req, table, op == "tableUpsertByKey");
    if (op == "tableAppend") {
      const auto* rows = req.FindList("records");
      return rows ? AppendTableRows(table, *rows) : std::nullopt;
    }
    SheetValueFilter filter{size_t(*sheet), table.range.first};
    filter.table_part = table.part;
    if (op == "tableSort") {
      const auto* keys = req.FindList("keys");
      if (!keys || keys->empty() || keys->size() > 64) return Fail("Supply one to 64 sort keys.");
      std::set<int> seen;
      for (const auto& key : *keys) {
        const auto* dict = key.GetIfDict();
        const auto* field = dict ? dict->FindString("column") : nullptr;
        const auto col = field ? TableColumn(table, *field) : std::nullopt;
        const auto* order = dict ? dict->FindString("order") : nullptr;
        if (!col || !seen.insert(*col).second || (order && *order != "ascending" && *order != "descending"))
          return Fail("Invalid table sort key.");
        filter.sort_columns.emplace_back(*col, order && *order == "descending");
      }
    } else if (op == "tableReapplySort") {
      filter.reapply_sort = true;
    } else if (op == "tableReapplyFilters") {
      const auto& filters = model_->worksheet_styles[*sheet].filters;
      const auto saved = std::ranges::find(filters, table.part, &WorksheetStyles::Filter::part);
      if (saved == filters.end() || saved->criteria.empty()) return base::Value(true);
      filter.header.column = saved->criteria.begin()->first;
      filter.reapply = true;
    } else {
      if (!table.headers) return Fail("This table has no filter header.");
      const auto* field = req.FindString("column");
      const auto col = field ? TableColumn(table, *field) : std::nullopt;
      if (!col) return Fail("Unknown table filter column.");
      filter.header.column = *col;
      if (op == "tableCustomFilter") {
        const auto* terms = req.FindList("conditions");
        const auto* logic = req.FindString("logic");
        if (!terms || terms->empty() || terms->size() > 2 || !logic || (*logic != "and" && *logic != "or"))
          return Fail("Supply one comparison or two comparisons joined by AND or OR.");
        filter.match_all = terms->size() == 2 && *logic == "and";
        for (const auto& item : *terms) {
          auto term = item.is_dict() ? CustomTableFilter(item.GetDict()) : std::nullopt;
          if (!term) return Fail("Invalid table filter operator or comparison value.");
          filter.comparisons.push_back(std::move(*term));
        }
      } else if (op == "tableTopBottomFilter") {
        const auto* direction = req.FindString("direction");
        const auto count = req.FindInt("count");
        const auto percent = req.FindBool("percent");
        if (!direction || (*direction != "top" && *direction != "bottom") || !count || !percent ||
            *count < 1 || *count > (*percent ? 100 : 500))
          return Fail("Choose top or bottom and 1–500 items or 1–100 percent.");
        filter.rank = SheetValueFilter::Rank{*direction == "top", *count, *percent};
      } else if (op == "tableColorFilter") {
        const auto* by = req.FindString("by");
        const auto* color = req.Find("color");
        const auto rgb = color ? ParseRgbColor(*color) : std::nullopt;
        if (!by || (*by != "fill" && *by != "font") || !rgb)
          return Fail("Choose fill or font and supply a #RRGGBB color.");
        filter.color = SheetValueFilter::Color{*by == "fill", rgb};
      } else if (op == "tableFilter") {
        const auto* values = req.FindList("values");
        if (!values || values->empty()) return Fail("Supply filter values or call clearFilter.");
        filter.exact_values.emplace();
        for (const auto& v : *values) {
          if (!v.is_string()) return Fail("Use display strings for table filter values.");
          filter.exact_values->push_back(base::UTF8ToUTF16(v.GetString()));
        }
      }
    }
    if (filter.sort_columns.empty() && !filter.reapply_sort) {
      // Applying pending edits reparses the package. At that point a previously
      // excluded row may already match, and its hidden bit alone is ambiguous.
      const auto& styles = model_->worksheet_styles[*sheet];
      const auto& known = styles.filtered_rows;
      const auto& uncertain = styles.uncertain_filter_rows;
      const int first = table.range.first.row, last = table.range.last.row;
      auto& previous = filter.previously_filtered_rows.emplace();
      std::set_union(known.upper_bound(first), known.upper_bound(last),
                     uncertain.upper_bound(first), uncertain.upper_bound(last), std::back_inserter(previous));
    }
    DocumentEdits action;
    action.filter = std::move(filter);
    if (!FlushWorkbookTabs(false, std::move(action))) return {};
    return base::Value(true);
  }

  static OfficeChart::Reference RectangularChartSource(const OfficeChart& chart) {
    if (chart.series.empty() || !chart.series.front().category_source) return {};
    const auto& categories = *chart.series.front().category_source;
    const auto& labels = categories.cells;
    if (labels.Width() != 1 || labels.first.row == 1) return {};
    int column = labels.first.column;
    for (const auto& series : chart.series) {
      ++column;
      CellAddress header{labels.first.row - 1, column};
      const CellRange values{{labels.first.row, column}, {labels.last.row, column}};
      if (!series.category_source || series.category_source->sheet != categories.sheet ||
          series.category_levels_source || series.category_source->cells != labels ||
          !series.value_source || series.value_source->sheet != categories.sheet || series.value_source->cells != values ||
          !series.name_source || series.name_source->sheet != categories.sheet ||
          series.name_source->cells != CellRange{header, header}) return {};
    }
    return SheetCommand::RangeArgument{categories.sheet, {{labels.first.row - 1, labels.first.column}, {labels.last.row, column}}};
  }

  base::Value DescribeSheetChart(const SheetDrawing& drawing) const {
    const auto& chart = *drawing.picture.chart;
    std::string type = "other";
    if (drawing.chart_type == SheetDrawing::ChartType::kClusteredColumn) type = "columnClustered";
    if (drawing.chart_type == SheetDrawing::ChartType::kStackedColumn) type = "columnStacked";
    base::DictValue result;
    result.Set("id", drawing.chart_id);
    result.Set("title", chart.title);
    result.Set("type", std::move(type));
    result.Set("source", base::Value());
    if (const auto source = RectangularChartSource(chart); source && source->sheet < model_->sections.size()) {
      result.Set("source", base::DictValue().Set("worksheetName", model_->sections[source->sheet])
          .Set("address", source->cells.first.Name() + ":" + source->cells.last.Name()));
    }
    result.Set("placement", base::Value());
    if (drawing.two_cell && !drawing.group_member)
      result.Set("placement", base::DictValue().Set("from", drawing.from.cell.Name()).Set("to", drawing.to.cell.Name()));
    return base::Value(std::move(result));
  }

  base::Value ChartFormat(const OfficeChart& chart) const {
    auto numeric = [](std::optional<double> value) { return value ? base::Value(*value) : base::Value(); };
    constexpr std::array positions = {"left", "right", "top", "bottom", "topRight"};
    base::DictValue legend, category, value_axis;
    legend.Set("visible", chart.legend);
    legend.Set("position", chart.legend ? base::Value(positions[static_cast<size_t>(chart.legend_position)]) : base::Value());
    category.Set("labelRotation", chart.category_style.rotation);
    category.Set("labelInterval", chart.category_display.explicit_label_interval ?
        base::Value(static_cast<double>(chart.category_display.label_interval)) : base::Value());
    value_axis.Set("minimum", numeric(chart.minimum));
    value_axis.Set("maximum", numeric(chart.maximum));
    value_axis.Set("majorUnit", numeric(chart.major_unit));
    bool on = false, off = false;
    auto observe = [&](const OfficeChart::DataLabel& label) {
      if (!label.deleted && label.value) on = true;
      else off = true;
    };
    for (const auto& series : chart.series) {
      const size_t count = series.value_source ? static_cast<size_t>(series.value_source->cells.CellCount()) : series.values.size();
      size_t overrides = 0;
      for (const auto& [index, label] : series.point_labels) {
        if (index >= count) continue;
        observe(label);
        ++overrides;
      }
      if (!count || overrides < count) observe(series.labels);
    }
    return base::Value(base::DictValue().Set("legend", std::move(legend)).Set("categoryAxis", std::move(category))
        .Set("valueAxis", std::move(value_axis)).Set("dataLabels", base::DictValue().Set("showValue",
            on && off ? base::Value() : base::Value(on))));
  }

  std::optional<base::Value> ChartSeriesDetails(const OfficeChart& source, const base::DictValue& req, bool points) {
    const auto* id = req.FindString("seriesId");
    uint32_t requested;
    if (!id || !base::StringToUint(*id, &requested)) return Fail("Expected a chart series ID.");
    const auto found = std::ranges::find(source.series, std::optional(requested), &OfficeChart::Series::series_id);
    if (found == source.series.end() || std::ranges::count(source.series, std::optional(requested), &OfficeChart::Series::series_id) != 1)
      return Fail("Chart series is missing or ambiguous.");
    if (!points) {
      constexpr std::array sources = {"automatic", "rgb", "theme", "none", "other"};
      using Source = OfficeChart::Series::FillSource;
      return base::Value(base::DictValue().Set("fillSource", sources[static_cast<size_t>(found->fill_source)])
          .Set("theme", found->fill_theme.empty() ? base::Value() : base::Value(found->fill_theme))
          .Set("fill", found->fill_source == Source::kNone || found->fill_source == Source::kOther ? base::Value() :
              base::Value(base::StringPrintf("#%06X", found->rgb & 0xffffff))));
    }
    if (model_->opening_viewport) return Fail("Chart points are unavailable while the worksheet is loading.");
    const size_t count = found->value_source ? static_cast<size_t>(found->value_source->cells.CellCount()) : found->values.size();
    if (count > 65536) return Fail("Chart series exceeds the point limit.");
    std::vector<size_t> original;
    const auto chart = model_->ResolveSheetChart(source, false, &original);
    const auto series = std::ranges::find(chart.series, std::optional(requested), &OfficeChart::Series::series_id);
    base::ListValue result;
    size_t units = 0;
    if (series != chart.series.end()) {
      for (size_t i = 0; i < std::min(original.size(), series->values.size()); ++i) {
        if (!series->values[i] || !std::isfinite(*series->values[i])) continue;
        units += chart.categories[i].size();
        if (units > (8u << 20)) return Fail("Chart labels exceed the result limit.");
        result.Append(base::DictValue().Set("sourceIndex", static_cast<int>(original[i]))
            .Set("category", chart.categories[i]).Set("value", *series->values[i]));
      }
    }
    return base::Value(std::move(result));
  }

  std::optional<base::Value> SheetCharts(const base::DictValue& req, const std::string& op) {
    const auto sheet = req.FindInt("sheet");
    if (!sheet || *sheet < 0 || !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet)) ||
        model_->worksheet_styles[*sheet].chart_sheet) return Fail("Expected a visible worksheet.");
    const auto& drawings = model_->worksheet_styles[*sheet].drawings;
    if (op == "sheetSelectedChart") {
      if (page_.selected_chart_id.empty()) return base::Value();
      const auto found = std::ranges::find(drawings, page_.selected_chart_id, &SheetDrawing::chart_id);
      return found != drawings.end() && found->picture.chart ? DescribeSheetChart(*found) : base::Value();
    }
    if (op == "sheetCharts") {
      base::ListValue items;
      for (const auto& drawing : drawings)
        if (drawing.picture.chart && !drawing.chart_id.empty()) items.Append(DescribeSheetChart(drawing));
      return base::Value(std::move(items));
    }
    const bool create = op == "sheetAddChart";
    const auto* id = req.FindString("id");
    if (!create && (!id || id->empty())) return Fail("Expected an existing worksheet chart.");
    if (op == "sheetChartData" || op == "sheetChartSeries" || op == "sheetChartFormat" ||
        op == "sheetSeriesFormat" || op == "sheetSeriesPoints") {
      const auto found = std::ranges::find(drawings, *id, &SheetDrawing::chart_id);
      if (found == drawings.end() || !found->picture.chart) return Fail("Expected a current worksheet chart.");
      const bool series_handles = op == "sheetChartSeries";
      if (op != "sheetChartData" && found->chart_type == SheetDrawing::ChartType::kOther)
        return Fail("Choose a clustered or stacked column chart.");
      if (op == "sheetChartFormat") return ChartFormat(*found->picture.chart);
      if (op == "sheetSeriesFormat" || op == "sheetSeriesPoints")
        return ChartSeriesDetails(*found->picture.chart, req, op == "sheetSeriesPoints");
      const auto chart = model_->ResolveSheetChart(*found->picture.chart, /*include_hidden=*/series_handles);
      base::ListValue result;
      if (series_handles) {
        std::set<uint32_t> ids;
        for (const auto& series : chart.series) {
          if (!series.series_id || !ids.insert(*series.series_id).second) return Fail("Chart series IDs are missing or ambiguous.");
          result.Append(base::DictValue().Set("id", base::NumberToString(*series.series_id)).Set("name", series.name));
        }
        return base::Value(std::move(result));
      }
      size_t points = 0, units = 0;
      for (const auto& series : chart.series) {
        const size_t count = std::max(series.values.size(), chart.categories.size());
        points += count;
        units += series.name.size();
        if (points > 65536 || units > (8u << 20)) return Fail("Chart data exceeds the result limit.");
        base::ListValue labels, values;
        for (size_t i = 0; i < count; ++i) {
          const auto label = i < chart.categories.size() ? std::u16string_view(chart.categories[i]) : std::u16string_view();
          units += label.size();
          if (units > (8u << 20)) return Fail("Chart labels exceed the result limit.");
          labels.Append(std::u16string(label));
          const auto value = i < series.values.size() ? series.values[i] : std::nullopt;
          values.Append(value && std::isfinite(*value) ? base::Value(*value) : base::Value());
        }
        result.Append(base::DictValue().Set("index", static_cast<int>(result.size())).Set("name", series.name)
            .Set("hasValueSource", series.value_source.has_value()).Set("categories", std::move(labels)).Set("values", std::move(values)));
      }
      return base::Value(std::move(result));
    }
    if (model_->opening_viewport || model_->sheet_locked[*sheet])
      return Fail("This worksheet is read-only.", IDS_CROFFICE_SCRIPT_READ_ONLY);
    DocumentEdits action;
    auto& edit = action.sheet_chart.emplace();
    edit.sheet = *sheet;
    if (!create) edit.id = *id;
    if (auto* type = req.FindString("type")) {
      if (*type != "columnClustered" && *type != "columnStacked") return Fail("Expected a supported column chart type.");
      edit.type = *type;
    }
    if (auto* title = req.FindString("title")) {
      auto text = base::UTF8ToUTF16(*title);
      if (!PlainText(text) || text.size() > 32767) return Fail("Expected a single-line chart title.");
      edit.title = *title;
    }
    if (const auto* axis = req.FindDict("categoryAxis")) {
      if (axis->contains("labelRotation")) {
        edit.category_label_rotation = axis->FindInt("labelRotation");
        if (!edit.category_label_rotation || *edit.category_label_rotation < -90 || *edit.category_label_rotation > 90)
          return Fail("Category axis label rotation must be a whole number from -90 to 90.");
      }
      if (const auto* interval = axis->Find("labelInterval")) {
        if (!interval->is_none() && (!interval->is_int() || interval->GetInt() < 1)) return Fail("Invalid category label interval.");
        edit.category_label_interval = interval->GetIfInt().value_or(0);
      }
    }
    if (const auto* axis = req.FindDict("valueAxis")) {
      for (const auto [key, value] : *axis) {
        if (key != "minimum" && key != "maximum" && key != "majorUnit") return Fail("Unknown value axis option.");
        const auto number = value.GetIfDouble();
        if (!value.is_none() && (!number || !std::isfinite(*number) || (key == "majorUnit" && *number <= 0)))
          return Fail("Invalid value axis setting.");
        edit.value_axis.emplace(key == "minimum" ? "min" : key == "maximum" ? "max" : "majorUnit", number);
      }
    }
    if (const auto* format = req.FindDict("seriesFormat")) {
      const auto* series_id = format->FindString("id");
      const auto* fill = format->Find("fill");
      uint32_t index;
      const auto rgb = fill ? ParseRgbColor(*fill) : std::nullopt;
      if (!series_id || !base::StringToUint(*series_id, &index) || !rgb) return Fail("Invalid chart series or fill color.");
      std::optional<size_t> point;
      if (format->contains("sourceIndex")) {
        const auto n = format->FindInt("sourceIndex");
        if (!n || *n < 0 || *n >= 65536) return Fail("Invalid chart point.");
        point = *n;
      }
      edit.series_fill = DocumentEdits::SheetChartEdit::SeriesFill{index, *rgb, point};
    }
    if (const auto* legend = req.FindDict("legend")) {
      edit.legend_visible = legend->FindBool("visible");
      if (const auto* pos = legend->FindString("position")) {
        if (*pos == "left") edit.legend_position = "l";
        else if (*pos == "right") edit.legend_position = "r";
        else if (*pos == "top") edit.legend_position = "t";
        else if (*pos == "bottom") edit.legend_position = "b";
        else if (*pos == "topRight") edit.legend_position = "tr";
        else return Fail("Unknown legend position.");
      }
      if ((!edit.legend_position && !edit.legend_visible) || (edit.legend_position && edit.legend_visible == false))
        return Fail("Invalid legend options.");
    }
    if (const auto* labels = req.FindDict("dataLabels")) {
      edit.label_values = labels->FindBool("showValue");
      if (!edit.label_values) return Fail("Expected dataLabels.showValue.");
    }
    if (const auto* source = req.FindString("sourceAddress")) {
      const auto index = req.FindInt("sourceSheet");
      const auto range = CellRange::Parse(*source);
      if (!index || *index < 0 || !std::ranges::binary_search(model_->visible_sheets, size_t(*index)) ||
          !range || range->Width() < 2 || range->Width() > 256 || range->Height() < 2 ||
          range->Height() > 32769 || range->CellCount() > 65536)
        return Fail("Use a header row, a category column and 1–255 value columns within 65536 cells.");
      edit.source = SheetCommand::RangeArgument{size_t(*index), *range};
    }
    if (const auto* where = req.FindDict("placement")) {
      const auto* from = where->FindString("from");
      const auto* to = where->FindString("to");
      auto first = from ? CellAddress::Parse(*from) : std::nullopt;
      auto last = to ? CellAddress::Parse(*to) : std::nullopt;
      if (!first || !last || first->row >= last->row || first->column >= last->column)
        return Fail("Chart placement requires a top-left and a lower-right cell.");
      edit.placement = CellRange{*first, *last};
    }
    std::set<std::string> previous;
    for (const auto& drawing : drawings)
      if (drawing.picture.chart) previous.insert(drawing.chart_id);
    if (create) {
      if (!edit.type || !edit.source) return Fail("Supply a chart type and a source range.");
      if (!edit.placement) {
        const auto& area = edit.source->cells;
        const bool local = edit.source->sheet == edit.sheet;
        constexpr int width = 8, height = 15;
        int row = std::min(local ? area.first.row : 2, 1048576 - height);
        int col = local ? area.last.column + 2 : 1;
        const CellRange band{{row, 0}, {row + height - 1, 16383}};
        model_->VisitSheetCells(*sheet, band, [&](const Block& cell) {
          if (HasExcelRowData(cell)) col = std::max(col, cell.column + 2);
          return true;
        });
        if (col + width > 16383) {
          col = local ? std::min(area.first.column, 16383 - width) : 1;
          row = std::min(1048576 - height, local ? area.last.row + 2 : row + height + 1);
        }
        std::vector<std::pair<int, int>> occupied;
        for (const auto& drawing : drawings)
          if (drawing.two_cell && drawing.from.cell.column < col + width && drawing.to.cell.column > col)
            occupied.emplace_back(drawing.from.cell.row, drawing.to.cell.row);
        std::ranges::sort(occupied);
        for (const auto& [top, bottom] : occupied) {
          if (row + height <= top) break;
          if (bottom > row) row = std::min(1048576 - height, bottom + 1);
        }
        edit.placement = CellRange{{row, col}, {row + height, col + width}};
      }
    } else {
      const auto found = std::ranges::find(drawings, *id, &SheetDrawing::chart_id);
      if (found == drawings.end() || !found->picture.chart || (!edit.ChangesChartPart() && !edit.placement))
        return Fail("Supply a current chart and at least one chart property.");
      if (edit.placement && found->group_member) return Fail("A grouped chart has no independent worksheet anchors.");
      if (edit.series_fill && edit.series_fill->point) {
        const auto& chart = *found->picture.chart;
        const auto series = std::ranges::find(chart.series, std::optional(edit.series_fill->id), &OfficeChart::Series::series_id);
        if (series == chart.series.end()) return Fail("Chart series is missing.");
        const size_t count = series->value_source ? static_cast<size_t>(series->value_source->cells.CellCount()) : series->values.size();
        if (*edit.series_fill->point >= count) return Fail("Chart point is outside the series.");
      }
      auto state = DescribeSheetChart(*found);
      const auto& info = state.GetDict();
      if (edit.title && info.FindString("title") && *info.FindString("title") == *edit.title) edit.title.reset();
      if (edit.type && info.FindString("type") && *info.FindString("type") == *edit.type) edit.type.reset();
      if (edit.source) {
        const auto current = RectangularChartSource(*found->picture.chart);
        if (current && current->sheet == edit.source->sheet && current->cells == edit.source->cells) edit.source.reset();
      }
      if (edit.placement && found->two_cell && found->from.offset.IsZero() && found->to.offset.IsZero() &&
          found->from.cell == edit.placement->first && found->to.cell == edit.placement->last) edit.placement.reset();
      if (!edit.ChangesChartPart() && !edit.placement) return state;
    }
    if (!FlushWorkbookTabs(false, std::move(action))) return {};
    for (const auto& drawing : model_->worksheet_styles[*sheet].drawings) {
      if (drawing.picture.chart && !drawing.chart_id.empty() &&
          (create ? !previous.contains(drawing.chart_id) : drawing.chart_id == *id))
        return DescribeSheetChart(drawing);
    }
    return Fail("The edited worksheet chart could not be read back.");
  }

  std::optional<base::Value> SheetRulesAndPanes(const base::DictValue& req, const std::string& op) {
    const auto sheet = req.FindInt("sheet");
    if (!sheet || *sheet < 0 || !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet)) ||
        model_->worksheet_styles[*sheet].chart_sheet) return Fail("Expected a visible worksheet.");
    const auto& styles = model_->worksheet_styles[*sheet];
    if (op == "sheetFreeze") return base::Value(base::DictValue().Set("rows", styles.frozen_rows).Set("columns", styles.frozen_columns));
    if (model_->opening_viewport || model_->sheet_locked[*sheet]) return Fail("This worksheet is read-only.", IDS_CROFFICE_SCRIPT_READ_ONLY);
    DocumentEdits action;
    if (op == "setSheetFreeze") {
      const auto rows = req.FindInt("rows"), columns = req.FindInt("columns");
      if (!rows || !columns || *rows < 0 || *rows >= 1048576 || *columns < 0 || *columns >= 16384 ||
          !model_->can_save_workbook_view) return Fail("Invalid frozen pane settings.");
      if ((*rows || *columns) && styles.view == WorksheetStyles::View::kPageLayout)
        return Fail("Switch out of page layout before freezing panes.");
      if (styles.frozen_rows == *rows && styles.frozen_columns == *columns && !styles.split_x && !styles.split_y)
        return base::Value(true);
      const size_t stable = sheet_order_.empty() ? size_t(*sheet) : size_t(sheet_order_.at(*sheet));
      action.freeze_panes = DocumentEdits::FreezePanes{size_t(*sheet), *rows, *columns,
          stable == page_.section ? page_.sheet_view_origin : std::nullopt};
    } else {
      const auto* address = req.FindString("address");
      const auto range = address ? CellRange::Parse(*address) : std::nullopt;
      const auto* list = req.FindList("choices");
      const auto allow_blank = req.FindBool("allowBlank");
      if (!range || !list || list->empty() || !allow_blank || styles.protected_contents)
        return Fail("Expected a writable range and a list of choices.");
      auto& edit = action.list_validation.emplace();
      edit.sheet = *sheet;
      edit.range = *range;
      edit.allow_blank = *allow_blank;
      size_t length = list->size() - 1;
      for (const auto& item : *list) {
        if (!item.is_string()) return Fail("Expected a text list choice.");
        auto choice = base::UTF8ToUTF16(item.GetString());
        length += choice.size() + std::count(choice.begin(), choice.end(), u'"');
        if (length > 255 || choice.empty() || !PlainText(choice) || choice.contains(u','))
          return Fail("Use comma-free list choices within 255 characters.");
        edit.choices.push_back(std::move(choice));
      }
    }
    if (!FlushWorkbookTabs(false, std::move(action))) return {};
    return base::Value(true);
  }

  std::optional<base::Value> WorksheetView(const base::DictValue& req, bool write) {
    const auto sheet = req.FindInt("sheet");
    if (!sheet || *sheet < 0 || !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet)) ||
        model_->worksheet_styles[*sheet].chart_sheet) return Fail("Expected a visible worksheet.");
    const auto& styles = model_->worksheet_styles[*sheet];
    constexpr std::array<std::string_view, 3> modes{"normal", "pageLayout", "pageBreakPreview"};
    size_t mode = static_cast<size_t>(styles.view);
    if (!write) return base::Value(base::DictValue().Set("mode", modes.at(mode)).Set("showGridLines", styles.DrawGridlines()));
    if (!model_->can_save_workbook_view || model_->opening_viewport) return Fail("Worksheet view changes are unavailable.");
    const auto* patch = req.FindDict("view");
    if (!patch || patch->empty()) return Fail("Supply worksheet view options.");
    std::optional<bool> grid;
    for (const auto [key, value] : *patch) {
      if (key == "mode" && value.is_string()) {
        const auto found = std::ranges::find(modes, value.GetString());
        if (found == modes.end()) return Fail("Unknown worksheet view mode.");
        mode = found - modes.begin();
      } else if (key == "showGridLines" && value.is_bool()) {
        grid = value.GetBool();
      } else return Fail("Invalid worksheet view option.");
    }
    const bool page_layout = mode == static_cast<size_t>(WorksheetStyles::View::kPageLayout);
    if (page_layout && grid && *grid != styles.print_page.gridlines)
      return Fail("Page layout uses the print gridline setting.");
    using Action = DocumentEdits::SheetAction;
    if (mode != static_cast<size_t>(styles.view))
      result_.tab_actions.emplace_back(Action{Action::Kind::kView, size_t(*sheet), mode});
    if (!page_layout && grid && *grid != styles.show_gridlines)
      result_.tab_actions.emplace_back(Action{Action::Kind::kGrid, size_t(*sheet)});
    return base::Value(true);
  }

  std::optional<base::Value> EditTab(const base::DictValue& req) {
    const auto index = req.FindInt("index");
    const auto* kind = req.FindString("kind");
    const bool slides = model_->format == "pptx";
    if (!index || *index < 0 || size_t(*index) >= model_->sections.size() || !kind ||
        (!slides && model_->format != "xlsx") || req.FindBool("slides") != slides) return {};
    const auto stable = req.FindInt("snapshotId");
    if (!stable || *stable < 0 || size_t(*stable) >= model_->sections.size()) return {};
    const auto destination = req.FindInt("destination");
    const auto* value = req.Find("value");
    if (!value) return {};
    if (*kind == "move" && (!destination || *destination < 0 || size_t(*destination) >= model_->sections.size())) return {};
    if (*kind == "move" && *index == *destination) return base::Value(true);
    if (*kind == "hidden" && !value->is_bool()) return {};
    std::u16string name;
    if (*kind == "rename") {
      if (!value->is_string()) return {};
      name = base::UTF8ToUTF16(value->GetString());
      if (slides ? name.empty() : !OfficeDocument::ValidWorksheetName(name)) return Fail("Invalid tab name.");
    }
    if (slides) {
      using Action = DocumentEdits::SlideAction;
      if (!model_->can_manage_slides || (*kind != "rename" && *kind != "move" && *kind != "hidden")) return {};
      const auto action = *kind == "rename" ? Action::Kind::kRename : *kind == "move" ? Action::Kind::kMove :
          value->GetBool() ? Action::Kind::kHide : Action::Kind::kShow;
      result_.tab_actions.emplace_back(Action{action, size_t(*index), size_t(destination.value_or(0)), std::move(name)});
    } else {
      using Action = DocumentEdits::SheetAction;
      std::optional<uint32_t> color;
      Action::Kind action;
      if (*kind == "color") {
        action = Action::Kind::kColor;
        if (!value->is_none() && !(color = ParseRgbColor(*value))) return Fail("Expected a tab color in #RRGGBB format.");
      } else {
        if (model_->workbook_structure_locked) return Fail("Workbook structure is protected.", IDS_CROFFICE_SCRIPT_READ_ONLY);
        if (*kind == "rename") action = Action::Kind::kRename;
        else if (*kind == "move") action = Action::Kind::kMove;
        else if (*kind == "hidden") action = value->GetBool() ? Action::Kind::kHide : Action::Kind::kShow;
        else return {};
      }
      if (*kind == "hidden" && req.FindBool("alreadyHidden") == value->GetBool()) return base::Value(true);
      if (*kind == "move") {
        if (sheet_order_.empty()) {
          for (size_t i = 0; i < model_->sections.size(); ++i) sheet_order_.push_back(static_cast<int>(i));
        }
        const auto id = sheet_order_.at(*index);
        sheet_order_.erase(sheet_order_.begin() + *index);
        sheet_order_.insert(sheet_order_.begin() + *destination, id);
      }
      result_.tab_actions.emplace_back(Action{action, size_t(*index), size_t(destination.value_or(0)), color, std::move(name)});
    }
    return base::Value(true);
  }

  std::optional<base::Value> WorksheetOutline(const base::DictValue& req, bool edit) {
    const auto sheet = req.FindInt("sheet");
    if (!sheet || *sheet < 0 || !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet))) return {};
    auto& styles = model_->worksheet_styles[*sheet];
    if (!edit) {
      base::ListValue list;
      auto append = [&](const char* axis, const WorksheetStyles::Outline& groups) {
        for (const auto& [summary, group] : groups)
          list.Append(base::DictValue().Set("axis", axis).Set("summary", summary)
              .Set("first", group.first).Set("last", group.last).Set("collapsed", group.collapsed));
      };
      append("row", styles.row_outline);
      append("column", styles.column_outline);
      return base::Value(std::move(list));
    }
    const auto* axis = req.FindString("axis");
    const auto summary = req.FindInt("summary");
    const auto collapsed = req.FindBool("collapsed");
    if (!axis || (*axis != "row" && *axis != "column") || !summary || !collapsed) return {};
    const bool rows = *axis == "row";
    auto& groups = rows ? styles.row_outline : styles.column_outline;
    const auto selected = groups.find(*summary);
    if (selected == groups.end()) return Fail("This outline group no longer exists.");
    if (selected->second.collapsed == *collapsed) return base::Value(true);
    if (model_->opening_viewport || model_->sheet_locked[*sheet] || styles.protected_contents)
      return Fail("This outline group is read-only.", IDS_CROFFICE_SCRIPT_READ_ONLY);

    // Apply the inner toggle with its ancestors expanded so inherited hidden
    // rows or columns are not saved as manually hidden detail.
    std::vector<int> ancestors;
    for (const auto& [marker, group] : groups)
      if (group.collapsed && group.first <= selected->second.first && group.last >= selected->second.last &&
          marker != *summary) ancestors.push_back(marker);
    std::ranges::sort(ancestors, [&](int a, int b) {
      const auto& first = groups.at(a);
      const auto& second = groups.at(b);
      return first.last - first.first > second.last - second.first;
    });
    using Action = DocumentEdits::SheetAction;
    auto toggle = [&](int marker) {
      const auto kind = rows ? Action::Kind::kRowOutline : Action::Kind::kColumnOutline;
      pending_outlines_.push_back(Action{kind, size_t(*sheet), size_t(marker), {}, {}});
    };
    for (int marker : ancestors) toggle(marker);
    toggle(*summary);
    for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) toggle(*it);
    selected->second.collapsed = *collapsed;
    return base::Value(true);
  }

  std::optional<base::Value> ResizeTracks(const base::DictValue& req) {
    const auto* address = req.FindString("address");
    const auto range = address ? CellRange::Parse(*address) : std::nullopt;
    const auto row = req.FindBool("row");
    const auto size = req.FindDouble("size");
    const auto sheet = req.FindInt("sheet");
    if (!range || !row || !size || !sheet || *sheet < 0 || !std::isfinite(*size) || *size <= 0 ||
        *size > (*row ? 409.5 : 255.)) return Fail("Invalid Excel track size or address.");
    const int first = *row ? range->first.row : range->first.column;
    const int last = *row ? range->last.row : range->last.column;
    if (last - first >= 65536) return Fail("Resize at most 65536 tracks per operation.");
    for (int i = first; i <= last; ++i) {
      SheetTrack track{size_t(*sheet), *row ? SheetAxis::kRow : SheetAxis::kColumn, i};
      if (!model_->CanResizeTrack(track)) return Fail("This track is protected.", IDS_CROFFICE_SCRIPT_READ_ONLY);
      result_.track_sizes[track] = *size;
    }
    return base::Value(true);
  }

  static size_t BookmarkOffset(const Block& block, size_t first_run) {
    size_t offset = 0;
    for (const auto& run : block.runs) {
      if (run.origin >= first_run) break;
      offset += run.text.size();
    }
    return offset;
  }

  std::optional<base::Value> BookmarkRanges(const base::DictValue& req) {
    const auto* name = req.FindString("name");
    if (!name || !model_->bookmarks.contains(*name)) return Fail("Unknown Word bookmark.");
    const auto& start = model_->bookmarks.at(*name);
    const auto& end = model_->bookmark_ends.at(*name);
    const auto first = std::ranges::find(word_order_, start.block);
    const auto last = std::ranges::find(word_order_, end.block);
    base::ListValue ranges;
    if (first == word_order_.end()) return base::Value(std::move(ranges));
    if (last < first) return Fail("The bookmark boundaries are out of order.");
    const auto& origin = blocks_.at(*first);
    const auto columns = model_->bookmark_columns.find(*name);
    auto append = [&](size_t id, bool starts, bool ends) {
      const auto& block = blocks_.at(id);
      if (block.floating_text != origin.floating_text || (origin.floating_text && block.shape != origin.shape) ||
          block.endnote_paragraph != origin.endnote_paragraph) return;
      if (columns != model_->bookmark_columns.end()) {
        const auto [low, high] = columns->second;
        if (low < 0 || block.table_id != origin.table_id || block.column < 0 || block.column > high ||
            block.column + block.grid_span <= low) return;
      }
      const auto begin = starts ? BookmarkOffset(block, start.first_run) : 0;
      const auto stop = BookmarkOffset(block, ends ? end.first_run : SIZE_MAX);
      if (begin < stop) ranges.Append(Target(id, gfx::Range(begin, stop)));
    };
    for (auto it = first; it != word_order_.end(); ++it) {
      append(*it, it == first, it == last);
      if (it == last) break;
      if (auto added = inserted_.find(*it); added != inserted_.end())
        for (size_t id : added->second) append(id, false, false);
    }
    return base::Value(std::move(ranges));
  }

  bool CanFillField(const WordCheckbox& field) const {
    return !model_->opening_viewport && !model_->original_preview.has_value() && !field.current.unwrapped &&
           field.CanFill(model_->filling_forms);
  }

  base::Value ReadFormFields() const {
    base::ListValue fields;
    for (size_t id = 0; id < model_->checkboxes.size(); ++id) {
      const auto& field = model_->checkboxes[id];
      if (field.current.unwrapped) continue;
      const auto& choices = field.choices;
      std::string type = "checkbox";
      base::Value value(field.current.value());
      base::ListValue options;
      if (choices && (choices->dropdown || choices->text_input)) {
        type = choices->dropdown ? (choices->text_input ? "comboBox" : "dropdown") : choices->date_picker ? "date" : "text";
        value = base::Value(field.current.text);
        if (choices->dropdown) {
          for (size_t i = 0; i < choices->ItemCount(); ++i) options.Append(choices->labels.at(i));
          if (field.current.selection < choices->ItemCount()) value = base::Value(choices->labels.at(field.current.selection));
        }
      }
      fields.Append(base::DictValue().Set("id", static_cast<int>(id)).Set("name", field.name).Set("type", type)
          .Set("value", std::move(value)).Set("choices", std::move(options)).Set("canFill", CanFillField(field)));
    }
    return base::Value(std::move(fields));
  }

  std::optional<base::Value> SetFormField(const base::DictValue& req) {
    const auto id = req.FindInt("id");
    if (!id || *id < 0 || size_t(*id) >= model_->checkboxes.size()) return Fail("Unknown form field.");
    const auto& field = model_->checkboxes[*id];
    if (!CanFillField(field)) return Fail("This form field is read-only.", IDS_CROFFICE_SCRIPT_READ_ONLY);
    auto next = field.current;
    const auto& choices = field.choices;
    if (!choices || (!choices->dropdown && !choices->text_input)) {
      const auto checked = req.FindBool("value");
      if (!checked) return Fail("Expected a boolean checkbox value.");
      if (next.value() == *checked) return base::Value(true);
      next.checked = *checked;
    } else {
      const auto* raw = req.FindString("value");
      if (!raw || !base::IsStringUTF8(*raw) || raw->size() > 262144) return Fail("Invalid form text.");
      const auto text = base::UTF8ToUTF16(*raw);
      if (std::ranges::any_of(text, [&](char16_t ch) {
            return (ch < 32 && ch != u'\t' && !(choices->multiline && ch == u'\n')) || ch == 0xfffe || ch == 0xffff;
          })) return Fail("Invalid character in form field.");
      bool selected = false;
      if (choices->dropdown) {
        for (size_t i = 0; i < choices->ItemCount(); ++i) {
          if (choices->labels.at(i) != text) continue;
          if (selected) return Fail("The option label is ambiguous.");
          selected = true;
          next.selection = i;
          if (choices->content_list) next.text = text;
        }
      }
      if (!selected) {
        if (!choices->text_input) return Fail("Select an existing list option.");
        if (choices->content_list) next.selection = choices->ItemCount();
        auto formatted = choices->FormatInput(text, choices->date_picker ? &next.iso_date : nullptr);
        if (!formatted) return Fail("Invalid form field value.");
        next.text = std::move(*formatted);
      }
    }
    if (next != field.current && !model_->SetCheckbox(*id, std::move(next))) return Fail("The form field rejected this value.");
    return base::Value(true);
  }

  static constexpr auto kRevisionKinds = std::to_array<const char*>({"insert", "delete", "runFormat", "paragraphFormat",
        "insertRow", "deleteRow", "insertCell", "deleteCell", "cellMerge", "sectionFormat"});
  static_assert(kRevisionKinds.size() == WordRevision::kSectionFormat + 1);

  std::optional<base::Value> ReviewRevision(const base::DictValue& req) {
    const auto* id = req.FindString("id");
    const auto* type = req.FindString("type");
    const auto accept = req.FindBool("accept");
    if (!id || !type || !accept || model_->opening_viewport || model_->original_preview.has_value())
      return Fail("Revision review is unavailable.");
    auto& revisions = model_->word_revisions;
    const auto revision = std::ranges::find_if(revisions, [&](const WordRevision& item) {
      return item.id == *id && *type == kRevisionKinds.at(item.kind);
    });
    if (revision == revisions.end()) return Fail("The revision is no longer available.");
    result_.revision_decisions.push_back({revision->kind, revision->id, *accept});
    revisions.erase(revision);
    page_stale_ = true;
    return base::Value(true);
  }

  base::Value ReadRevisions() const {
    base::ListValue items;
    for (const auto& change : model_->word_revisions) {
      items.Append(base::DictValue().Set("id", change.id).Set("type", kRevisionKinds.at(change.kind)).Set("author", change.author)
          .Set("excerpt", change.excerpt).Set("paragraphId", blocks_.contains(change.block) ?
              base::Value(static_cast<int>(change.block)) : base::Value()));
    }
    return base::Value(std::move(items));
  }

  base::Value ReadComments(const base::DictValue& req) const {
    base::ListValue list;
    for (const auto& [id, thread] : model_->word_comments) {
      const auto& root = thread->front();
      const auto pending = result_.comment_resolutions.find(root.paragraph_id);
      const bool resolved = pending != result_.comment_resolutions.end() ? pending->second : root.resolved;
      if (auto filter = req.FindBool("resolved"); filter && *filter != resolved) continue;
      base::ListValue replies;
      for (const auto& item : *thread)
        if (item.depth) replies.Append(base::DictValue().Set("author", item.author).Set("text", item.text)
            .Set("depth", static_cast<int>(item.depth)));
      base::Value anchor;
      if (auto it = model_->comment_ranges.find(id); it != model_->comment_ranges.end()) {
        const auto& range = it->second;
        auto endpoint = [&](const Bookmark& mark) {
          const auto offset = BookmarkOffset(blocks_.at(mark.block), mark.first_run);
          return base::DictValue().Set("paragraphId", static_cast<int>(mark.block)).Set("offset", static_cast<int>(offset));
        };
        const auto& start = range.start ? range.start : range.end;
        const auto& end = range.end ? range.end : range.start;
        if (start && end && blocks_.contains(start->block) && blocks_.contains(end->block))
          anchor = base::Value(base::DictValue().Set("start", endpoint(*start)).Set("end", endpoint(*end)));
      }
      list.Append(base::DictValue().Set("id", id).Set("author", root.author).Set("text", root.text)
          .Set("resolved", resolved).Set("canResolve", root.can_resolve && !model_->original_preview.has_value())
          .Set("replies", std::move(replies)).Set("anchor", std::move(anchor)));
    }
    return base::Value(std::move(list));
  }

  std::optional<base::Value> ReadSlideShapes(std::optional<int> section, bool title_only) const {
    if (!section || *section < 0 || size_t(*section) >= model_->sections.size()) return {};
    std::optional<int> title;
    if (title_only) {
      auto found = std::ranges::find_if(model_->slide_shapes, [&](const auto& item) {
        return item.second.section == size_t(*section) && item.second.title;
      });
      if (found == model_->slide_shapes.end()) return base::Value();
      title = found->first;
    }
    std::map<int, std::u16string> texts;
    for (const auto& [id, block] : blocks_) {
      if (block.section != size_t(*section) || (title && block.shape != *title)) continue;
      auto [item, first] = texts.try_emplace(block.shape);
      if (!first) item->second.push_back(u'\n');
      item->second += block.Text();
    }
    base::ListValue shapes;
    for (const auto& [id, item] : model_->slide_shapes) {
      if (item.section != size_t(*section) || (title_only && !item.title)) continue;
      auto bounds = item.bounds;
      bounds.Offset(gfx::Vector2dF(model_->SlideOffset(id, live_offsets_)));
      auto descriptor = base::DictValue().Set("id", id).Set("type", item.type).Set("name", item.name)
          .Set("geometry", item.geometry.empty() ? base::Value() : base::Value(item.geometry))
          .Set("isSmartArt", item.smart_art).Set("isTitle", item.title)
          .Set("text", texts.contains(id) ? texts.at(id) : std::u16string())
          .Set("canSetText", single_text_paragraphs_.contains(id)).Set("canResize", model_->CanResizePicture(id))
          .Set("canFill", model_->shape_fills.contains(id)).Set("canSetOutline", model_->shape_fills.contains(id))
          .Set("canAlign", live_offsets_.contains(id)).Set("canMove", live_offsets_.contains(id))
          .Set("bounds", base::DictValue().Set("x", bounds.x()).Set("y", bounds.y())
              .Set("width", bounds.width()).Set("height", bounds.height()));
      if (title_only) return base::Value(std::move(descriptor));
      shapes.Append(std::move(descriptor));
    }
    return title_only ? base::Value() : base::Value(std::move(shapes));
  }

  std::optional<base::Value> SetShapeText(const base::DictValue& req) {
    const auto shape = req.FindInt("shape");
    const auto* value = req.FindString("text");
    if (!shape || !value || !single_text_paragraphs_.contains(*shape))
      return Fail("This shape needs one editable text paragraph.", IDS_CROFFICE_SCRIPT_READ_ONLY);
    const size_t id = single_text_paragraphs_.at(*shape);
    auto& block = blocks_.at(id);
    if (req.FindInt("section") != static_cast<int>(block.section)) return Fail("Unknown shape on this slide.");
    auto replacement = base::UTF8ToUTF16(*value);
    base::ReplaceSubstringsAfterOffset(&replacement, 0, u"\r\n", u"\n");
    std::ranges::replace(replacement, u'\r', u'\n');
    if (!PlainText(replacement, /*allow_line_breaks=*/true)) return Fail("Slide text contains an invalid control character.");
    const auto old = block.Text();
    if (old == replacement) return base::Value(true);
    if (replacement.size() > old.size()) {
      const size_t growth = replacement.size() - old.size();
      if (growth > remaining_growth_) return Fail("Slide text exceeds the script text limit.");
      remaining_growth_ -= growth;
    }
    const gfx::Range whole(0, old.size());
    OfficeDocument::RewriteRanges(block, base::span_from_ref(whole), replacement, nullptr);
    TextChanged(id, base::span_from_ref(whole), replacement.size());
    return base::Value(true);
  }

  std::optional<base::Value> ResizePicture(const base::DictValue& req, int id) {
    if (!model_->CanResizePicture(id)) return Fail("This picture cannot be resized.", IDS_CROFFICE_SCRIPT_READ_ONLY);
    const auto width = req.FindDouble("width"), height = req.FindDouble("height");
    if (width.has_value() == height.has_value()) return Fail("Specify one picture dimension.");
    const double dimension = width ? *width : *height;
    if (!(dimension >= 1 && dimension <= 100000)) return Fail("Picture dimension must be between 1 and 100000 DIP.");
    const auto& edit = model_->picture_edits.at(id);
    const auto initial = initial_picture_sizes_.try_emplace(id, model_->picture_sizes.at(id)).first->second;
    const auto ratio = edit.lock_aspect ? edit.original : initial;
    const int fixed = base::ClampRound(dimension);
    const gfx::Size size(width ? fixed : std::max(1, base::ClampRound(double(fixed) * ratio.width() / ratio.height())),
                         height ? fixed : std::max(1, base::ClampRound(double(fixed) * ratio.height() / ratio.width())));
    if (!edit.Allows(size)) return Fail("The proportional picture size exceeds the supported dimensions.");
    if (size == model_->picture_sizes.at(id)) return base::Value(true);
    if (size == initial) result_.picture_sizes.erase(id);
    else result_.picture_sizes[id] = size;
    model_->picture_sizes.at(id) = size;
    auto bounds = model_->PictureTransform(id, 0).MapRect(gfx::RectF(gfx::SizeF(edit.original)));
    bounds.Offset(-gfx::Vector2dF(model_->SlideOffset(id, model_->shape_offsets)));
    model_->slide_shapes.at(id).bounds = bounds;
    return base::Value(true);
  }

  std::optional<base::Value> EditSlideShape(const base::DictValue& req, std::string_view op) {
    const auto section = req.FindInt("section");
    auto id = req.FindInt("shape");
    if (!id || !section || !model_->slide_shapes.contains(*id) ||
        model_->slide_shapes.at(*id).section != size_t(*section)) return Fail("Unknown shape on this slide.");
    if (op == "shapeSize") return ResizePicture(req, *id);
    if (op == "shapeOutline") {
      if (!model_->shape_fills.contains(*id)) return Fail("This shape does not support outline edits.");
      const auto* color = req.Find("color");
      const auto rgb = color ? ParseRgbColor(*color) : std::nullopt;
      const auto width = req.FindDouble("width");
      if ((color && !rgb) || (req.contains("width") && (!width || !std::isfinite(*width) || *width < 0.1 || *width > 512)) ||
          (!rgb && !width)) return Fail("Specify an outline color as #RRGGBB or a width from 0.1 to 512 DIP.");
      auto& outline = result_.shape_outlines[*id];
      if (rgb) outline.color = rgb;
      if (width) outline.width = width;
      return base::Value(true);
    }
    if (op == "shapeFill") {
      if (!model_->shape_fills.contains(*id)) return Fail("This shape does not support fill edits.");
      const auto* color = req.Find("color");
      if (req.contains("bands") || req.contains("gradient")) {
        const bool smooth = req.contains("gradient");
        const auto* list = req.FindList(smooth ? "gradient" : "bands");
        const auto angle = req.FindInt("angle");
        if (color || (smooth && req.contains("bands")) || !list || !angle || *angle < 0 || *angle >= 360 ||
            list->size() < 2 || list->size() > 16)
          return Fail("Specify either bands or a gradient with 2 to 16 colors and an integer angle from 0 to 359.");
        SlideLinearFill fill;
        fill.mode = smooth ? SlideLinearFill::Mode::kGradient : SlideLinearFill::Mode::kBands;
        fill.angle = *angle;
        for (const auto& value : *list) {
          const auto rgb = ParseRgbColor(value);
          if (!rgb) return Fail("Specify fill colors as #RRGGBB.");
          fill.colors.push_back(*rgb);
        }
        result_.shape_fills.insert_or_assign(*id, std::move(fill));
      } else {
        const auto rgb = color ? ParseRgbColor(*color) : std::nullopt;
        if (!rgb) return Fail("Specify a fill color as #RRGGBB.");
        if (model_->shape_fills.at(*id) == *rgb) result_.shape_fills.erase(*id);
        else result_.shape_fills[*id] = *rgb;
      }
      return base::Value(true);
    }
    if (!live_offsets_.contains(*id)) return Fail("This shape cannot be moved.");
    auto offset = live_offsets_.at(*id);
    if (op == "shapeMove") {
      const auto x = req.FindInt("x"), y = req.FindInt("y");
      if (!x || !y || !base::IsValueInRangeForNumericType<int>(int64_t(offset.x()) + *x) ||
          !base::IsValueInRangeForNumericType<int>(int64_t(offset.y()) + *y))
        return Fail("The movement exceeds the slide coordinate range.");
      offset += gfx::Vector2d(*x, *y);
    } else {
      const auto* axes = req.FindDict("axes");
      if (!axes || axes->empty()) return Fail("Specify a movable shape and alignment.");
      auto bounds = model_->slide_shapes.at(*id).bounds;
      bounds.Offset(gfx::Vector2dF(model_->SlideOffset(*id, live_offsets_)));
      for (const auto [axis, value] : *axes) {
        const auto* pos = value.GetIfString();
        if (!pos) return {};
        if (axis == "horizontal") {
          if (*pos == "left") offset.set_x(offset.x() + base::ClampRound(-bounds.x()));
          else if (*pos == "center") offset.set_x(offset.x() + base::ClampRound(model_->paper_width * .5f - bounds.CenterPoint().x()));
          else if (*pos == "right") offset.set_x(offset.x() + base::ClampRound(model_->paper_width - bounds.right()));
          else return Fail("Invalid horizontal alignment.");
        } else if (axis == "vertical") {
          if (*pos == "top") offset.set_y(offset.y() + base::ClampRound(-bounds.y()));
          else if (*pos == "middle") offset.set_y(offset.y() + base::ClampRound(model_->paper_height * .5f - bounds.CenterPoint().y()));
          else if (*pos == "bottom") offset.set_y(offset.y() + base::ClampRound(model_->paper_height - bounds.bottom()));
          else return Fail("Invalid vertical alignment.");
        } else return Fail("Unknown alignment axis.");
      }
    }
    live_offsets_[*id] = offset;
    if (model_->shape_offsets.at(*id) == offset) result_.shape_offsets.erase(*id);
    else result_.shape_offsets[*id] = offset;
    return base::Value(true);
  }

  std::optional<base::DictValue> NamedRangeTarget(size_t sheet,
      const std::optional<SheetCommand::RangeArgument>& ref) const {
    if (!ref || ref->current_table_row || ref->implicit_row || ref->spill_anchor) return {};
    const size_t target = ref->sheet == SIZE_MAX ? sheet : ref->sheet;
    if (!std::ranges::binary_search(model_->visible_sheets, target)) return {};
    const int stable = sheet_order_.empty() ? static_cast<int>(target) : sheet_order_.at(target);
    return base::DictValue().Set("sheet", stable).Set("worksheetName", model_->sections.at(target))
        .Set("address", ref->cells.first.Name() + ":" + ref->cells.last.Name());
  }

  base::Value ListNamedRanges(size_t sheet) const {
    base::ListValue list;
    for (size_t scope : {sheet, SIZE_MAX}) {
      auto it = model_->defined_name_spellings.lower_bound({scope, {}});
      for (; it != model_->defined_name_spellings.end() && it->first.first == scope; ++it) {
        auto target = NamedRangeTarget(sheet, model_->defined_ranges.at(it->first));
        if (!target) continue;
        target->Remove("sheet");
        target->Set("name", it->second);
        target->Set("scope", scope == SIZE_MAX ? "workbook" : "worksheet");
        list.Append(std::move(*target));
      }
    }
    return base::Value(std::move(list));
  }

  std::optional<base::Value> SetPivotFilter(size_t sheet, const WorksheetStyles::PivotTable& pivot,
                                           const base::DictValue& req) {
    const auto* name = req.FindString("field");
    const auto* items = req.FindList("items");
    if (!name || !items || items->empty()) return Fail("Specify a filter field and at least one item.");
    if (model_->opening_viewport || model_->worksheet_styles[sheet].protected_contents || model_->sheet_locked[sheet])
      return Fail("The worksheet is read-only.", IDS_CROFFICE_SCRIPT_READ_ONLY);
    const auto label = base::UTF8ToUTF16(*name);
    std::optional<int> index;
    for (const auto& field : pivot.fields) {
      if (field.role != "filter" || field.name != label) continue;
      if (index) return Fail("The pivot filter field name is ambiguous.");
      index = field.index;
    }
    if (!index) return Fail("Unknown pivot filter field.");
    const auto page = std::ranges::find(pivot.page_fields, *index, &WorksheetStyles::PivotTable::PageField::field);
    if (page == pivot.page_fields.end()) return Fail("This report filter cannot be edited.");
    std::set<std::u16string> requested;
    for (const auto& value : *items)
      if (!value.is_string() || !requested.insert(base::UTF8ToUTF16(value.GetString())).second)
        return Fail("Specify unique filter item labels.");
    std::set<int> indices;
    std::set<std::u16string> matched;
    bool changed = false;
    for (const auto& member : page->items) {
      const bool select = requested.contains(member.label);
      if (select) {
        if (!matched.insert(member.label).second) return Fail("A requested pivot item label is ambiguous.");
        indices.insert(member.index);
      }
      changed |= select != member.selected;
    }
    if (matched.size() != requested.size()) return Fail("Unknown pivot filter item.");
    if (!changed) return base::Value(true);
    DocumentEdits action;
    SheetValueFilter filter{sheet, page->button.range.first};
    filter.pivot_selection.emplace(pivot.part, *index, std::move(indices));
    filter.pivot_all = l10n_util::GetStringUTF16(IDS_CROFFICE_PIVOT_ALL);
    filter.pivot_multiple = l10n_util::GetStringUTF16(IDS_CROFFICE_PIVOT_MULTIPLE);
    action.filter = std::move(filter);
    action.refresh_pivots = true;
    action.pivot_sheet = sheet;
    action.pivot_part = pivot.part;
    if (!FlushWorkbookTabs(false, std::move(action))) return {};
    return base::Value(true);
  }

  std::optional<base::Value> Dispatch(base::DictValue& req) {
    const auto* op = req.FindString("op");
    if (!op) return Fail("Missing operation name.");
    if (*op == "report") {
      const auto* value = req.FindString("text");
      if (!value || value->empty() || value->size() > 262144) return Fail("Expected nonempty report text.");
      auto text = base::UTF8ToUTF16(*value);
      if (text.size() > 65536) return Fail("A report may contain up to 65536 UTF-16 code units.");
      result_.report = std::move(text);
      return base::Value(true);
    }
    if (!pending_outlines_.empty() && *op != "setOutline" && *op != "outlineGroups" && !FlushWorkbookTabs()) return {};
    if (model_->format == "xlsx" && *op != "tabEdit") {
      if (!result_.tab_actions.empty() && !FlushWorkbookTabs()) return {};
      if (!sheet_order_.empty() && *op != "sheetAdd") {
        for (const char* key : {"sheet", "sourceSheet"}) {
          if (auto* field = req.Find(key)) {
            const auto stable = field->GetIfInt();
            if (!stable) return {};
            const auto pos = std::ranges::find(sheet_order_, *stable);
            if (pos == sheet_order_.end()) return Fail("Unknown worksheet handle.");
            *field = base::Value(static_cast<int>(pos - sheet_order_.begin()));
          }
        }
      }
    }
    if (result_.draft) return Fail("Insert paragraphs in a separate script operation.");
    if (*op == "history") {
      auto redo = req.FindBool("redo");
      if (!redo || (*redo ? !page_.can_redo : !page_.can_undo)) return Fail("History command is unavailable.");
      result_.history_redo = *redo;
      return base::Value(true);
    }
    if (*op == "tabEdit") return EditTab(req);
    if (model_->format == "xlsx") {
      if (*op == "sheetChartFormat" || *op == "sheetSeriesFormat" || *op == "sheetSeriesPoints" ||
          *op == "sheetChartSeries" || *op == "sheetChartData" || *op == "sheetSelectedChart" || *op == "sheetCharts" || *op == "sheetAddChart" || *op == "sheetEditChart") return SheetCharts(req, *op);
      if (*op == "sheetFreeze" || *op == "setSheetFreeze" || *op == "sheetSetListValidation")
        return SheetRulesAndPanes(req, *op);
      if (*op == "sheetView" || *op == "setSheetView") return WorksheetView(req, *op == "setSheetView");
      if (*op == "pivots" || *op == "pivotFields" || *op == "setPivotFilter" || *op == "refreshPivot") {
        const auto sheet = req.FindInt("sheet");
        if (!sheet || *sheet < 0 || !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet))) return {};
        const auto& pivots = model_->worksheet_styles[*sheet].pivots;
        if (*op == "pivots") {
          base::ListValue items;
          for (const auto& pivot : pivots)
            items.Append(base::DictValue().Set("id", pivot.part).Set("name", pivot.name)
                .Set("address", pivot.result.first.Name() + ":" + pivot.result.last.Name()));
          return base::Value(std::move(items));
        }
        const auto* id = req.FindString("id");
        const auto pivot = id ? std::ranges::find(pivots, *id, &WorksheetStyles::PivotTable::part) : pivots.end();
        if (pivot == pivots.end())
          return Fail("The pivot table is no longer on this worksheet.", IDS_CROFFICE_SCRIPT_STALE);
        if (*op == "setPivotFilter") return SetPivotFilter(*sheet, *pivot, req);
        if (*op == "pivotFields") {
          base::ListValue fields;
          for (const auto& field : pivot->fields) {
            base::Value selected, available;
            bool writable = false;
            if (field.role == "filter") {
              const auto page = std::ranges::find(pivot->page_fields, field.index, &WorksheetStyles::PivotTable::PageField::field);
              if (page != pivot->page_fields.end()) {
                base::ListValue items, choices;
                for (const auto& member : page->items) {
                  choices.Append(member.label);
                  if (member.selected) items.Append(member.label);
                }
                available = base::Value(std::move(choices));
                writable = !model_->opening_viewport && !model_->worksheet_styles[*sheet].protected_contents && !model_->sheet_locked[*sheet];
                selected = base::Value(std::move(items));
              } else if (auto found = pivot->unplaced_filter_selections.find(field.index);
                         found != pivot->unplaced_filter_selections.end()) {
                base::ListValue items;
                for (const auto& label : found->second) items.Append(label);
                selected = base::Value(std::move(items));
              }
            }
            fields.Append(base::DictValue().Set("role", field.role).Set("name", field.name).Set("sourceName", field.source_name)
                .Set("aggregation", field.aggregation.empty() ? base::Value() : base::Value(field.aggregation))
                .Set("selectedItems", std::move(selected)).Set("availableItems", std::move(available))
                .Set("canSetFilterItems", writable));
          }
          return base::Value(std::move(fields));
        }
        DocumentEdits action;
        action.refresh_pivots = true;
        action.pivot_sheet = *sheet;
        action.pivot_part = *id;
        if (!FlushWorkbookTabs(false, std::move(action))) return {};
        return base::Value(true);
      }
      if (*op == "namedRange" || *op == "namedRanges" || *op == "recalculate") {
        const auto sheet = req.FindInt("sheet");
        if (req.contains("sheet") && (!sheet || *sheet < 0 ||
            !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet)))) return Fail("Specify a visible worksheet.");
        if (*op == "namedRanges") {
          if (!sheet) return {};
          return ListNamedRanges(*sheet);
        }
        if (*op == "namedRange") {
          const auto* name = req.FindString("name");
          if (!name || !sheet) return {};
          auto target = NamedRangeTarget(*sheet, model_->DefinedRange(*sheet, *name));
          return target ? base::Value(std::move(*target)) : base::Value();
        }
        if (model_->opening_viewport || (sheet && model_->sheet_locked[*sheet])) return Fail("Worksheet calculation is unavailable.");
        const auto generation = model_->calculation_generation();
        if (sheet) model_->RecalculateWorksheet(*sheet);
        else model_->RecalculateWorkbook(true);
        recalculated_ |= !sheet_writes_.empty() || generation != model_->calculation_generation();
        return base::Value(true);
      }
      if (*op == "tableUpdateByKey" || *op == "tableUpsertByKey" || *op == "tableFilters" || *op == "tableSortState" || *op == "tableAppend" || *op == "tableFilter" || *op == "tableClearFilter" ||
          *op == "tableCustomFilter" || *op == "tableTopBottomFilter" || *op == "tableReapplyFilters" ||
          *op == "tableColorFilter" || *op == "tableSort" || *op == "tableReapplySort") return EditTable(req, *op);
      if (*op == "outlineGroups" || *op == "setOutline") {
        // Materialize any earlier data edits before modifying the outline XML.
        if (*op == "setOutline" && pending_outlines_.empty() && !FlushWorkbookTabs()) return {};
        return WorksheetOutline(req, *op == "setOutline");
      }
      if (*op == "autoFitColumns") {
        const auto sheet = req.FindInt("sheet");
        const auto width = req.FindDouble("maxWidth");
        const auto* address = req.FindString("address");
        const auto range = address ? CellRange::Parse(*address) : std::nullopt;
        auto display = [&](const Block& cell) {
          if (model_->worksheet_styles[cell.section].show_formulas) {
            auto formula = model_->FormulaTooltip(cell);
            if (!formula.empty()) return formula;
          }
          return SheetDisplayText(*model_, cell, model_->CalculatedValue(cell));
        };
        if (!sheet || *sheet < 0 || !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet)) ||
            !width || !range || !model_->AutoFitColumns(*sheet, *range, *width, display, result_.track_sizes))
          return Fail("Cannot fit columns in this range.");
        return base::Value(true);
      }
      if (*op == "sizeTrack") return ResizeTracks(req);
      if (*op == "sheetAdd") {
        const auto* name = req.FindString("name");
        if (!name || req.FindInt("sheet") != static_cast<int>(model_->sections.size()))
          return Fail("Invalid new worksheet target.");
        const auto title = base::UTF8ToUTF16(*name);
        if (!OfficeDocument::ValidWorksheetName(title)) return Fail("Invalid Excel worksheet name.", IDS_CROFFICE_SHEET_INVALID_NAME);
        if (!model_->CanAddWorksheet()) return Fail("Workbook structure is protected or unavailable.", IDS_CROFFICE_SCRIPT_READ_ONLY);
        if (!model_->AddWorksheet(title)) return Fail("A worksheet with that name already exists.", IDS_CROFFICE_SHEET_DUPLICATE_NAME);
        result_.added_sheets.push_back(model_->sections.back());
        if (!sheet_order_.empty()) sheet_order_.push_back(static_cast<int>(sheet_order_.size()));
        return base::Value(true);
      }
      if (op->starts_with("excel"))
        return RunExcelRangeOperation(*model_, req, sheet_writes_, result_.sheet_summary, result_.error);
      if (*op == "sheetUsedRange") {
        auto sheet = req.FindInt("sheet");
        if (!sheet || *sheet < 0 || !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet))) return {};
        const bool contents_only = req.FindBool("contentsOnly").value_or(false);
        std::optional<CellRange> used;
        constexpr CellRange entire_sheet{{1, 0}, {1048576, 16383}};
        auto include = [&](const Block& block) {
          const CellAddress at{block.row, block.column};
          if (!used) used = CellRange{at, at};
          used->first.row = std::min(used->first.row, at.row);
          used->first.column = std::min(used->first.column, at.column);
          used->last.row = std::max(used->last.row, at.row);
          used->last.column = std::max(used->last.column, at.column);
        };
        if (contents_only) {
          if (!model_->VisitStoredSheetCells(*sheet, entire_sheet, [&](const Block& block) {
                if (HasExcelRowData(block)) include(block);
                return true;
              })) return Fail("Cannot determine worksheet extent.");
          model_->VisitLookupCells(*sheet, entire_sheet, include);
        } else if (!model_->VisitSheetCells(*sheet, entire_sheet, [&](const Block& block) {
                     if (block.HasStoredFormula() || block.original_cell_style || block.cell_style != 0 ||
                         std::ranges::any_of(block.runs, [](const Run& run) { return !run.text.empty(); })) include(block);
                     return true;
                   })) return Fail("Cannot determine worksheet extent.");
        return used ? base::Value(used->first.Name() + ":" + used->last.Name()) : base::Value();
      }
      if (*op == "sheetMatrix" || *op == "sheetSummary" || *op == "sheetRead" || *op == "sheetReadPage" || *op == "sheetValues" || *op == "sheetFormulas" || *op == "sheetFormat" || *op == "sheetRowFormat" || *op == "sheetRowValues") return SheetRange(req, *op);
      return {};
    }
    if (model_->format == "pptx") {
      const auto section = req.FindInt("section");
      if (*op == "slideCharts" || *op == "slideChartData" || *op == "slideChartValues")
        return SlideChart(req, *op, section);
      if (*op == "speakerNotes") {
        if (!section || *section < 0 || size_t(*section) >= model_->sections.size()) return {};
        base::ListValue paragraphs;
        auto notes = model_->speaker_notes.find(*section);
        if (notes != model_->speaker_notes.end())
          for (const auto& block : *notes->second) paragraphs.Append(block.Text());
        return base::Value(std::move(paragraphs));
      }
      if (*op == "selectedShape")
        return section == static_cast<int>(page_.section) && page_.selected_shape
            ? base::Value(base::DictValue().Set("id", *page_.selected_shape).Set("canMove", live_offsets_.contains(*page_.selected_shape))
                .Set("canFill", model_->shape_fills.contains(*page_.selected_shape))
                .Set("canSetOutline", model_->shape_fills.contains(*page_.selected_shape))
                .Set("canResize", model_->CanResizePicture(*page_.selected_shape))) : base::Value();
      if (*op == "shapes" || *op == "titleShape") return ReadSlideShapes(section, *op == "titleShape");
      if (*op == "setShapeText") return SetShapeText(req);
      if (*op == "shapeFill" || *op == "shapeOutline" || *op == "shapeAlign" || *op == "shapeSize" || *op == "shapeMove") return EditSlideShape(req, *op);
      if (*op == "slideShapes") {
        base::ListValue ids;
        std::set<int> seen;
        for (const auto& [id, block] : blocks_) if (req.FindInt("section") == static_cast<int>(block.section) && seen.insert(block.shape).second) ids.Append(block.shape);
        return base::Value(std::move(ids));
      }
      if (*op == "slideText") {
        auto shape = req.FindInt("shape");
        if (!shape) return {};
        std::u16string text;
        bool found = false;
        for (const auto& [id, block] : blocks_) {
          if (block.shape != *shape || req.FindInt("section") != static_cast<int>(block.section)) continue;
          if (found) text.push_back(u'\n');
          text += block.Text();
          found = true;
        }
        return found ? std::optional(base::Value(text)) : std::nullopt;
      }
      if (*op != "replaceAll") return {};
    }
    if (*op == "resolveComment") {
      const auto* id = req.FindString("id");
      const auto resolved = req.FindBool("resolved");
      if (!id || !resolved || !model_->word_comments.contains(*id)) return Fail("Unknown comment thread.");
      const auto& root = model_->word_comments.at(*id)->front();
      if (!root.can_resolve || model_->original_preview.has_value())
        return Fail("This comment thread is read-only.", IDS_CROFFICE_SCRIPT_READ_ONLY);
      if (*resolved == root.resolved) result_.comment_resolutions.erase(root.paragraph_id);
      else result_.comment_resolutions[root.paragraph_id] = *resolved;
      return base::Value(true);
    }
    if (*op == "formFields") return ReadFormFields();
    if (*op == "setFormField") return SetFormField(req);
    if (*op == "reviewRevision") return ReviewRevision(req);
    if (*op == "revisions") return ReadRevisions();
    if (*op == "comments") return ReadComments(req);
    if (*op == "bookmarks") {
      base::ListValue names;
      for (const auto& [name, start] : model_->bookmarks) names.Append(name);
      return base::Value(std::move(names));
    }
    if (*op == "bookmarkRanges") return BookmarkRanges(req);
    if (*op == "paragraphStyles") {
      base::ListValue styles;
      for (const auto& [id, name] : model_->paragraph_style_names) {
        const int outline = model_->paragraph_style_levels.at(id);
        styles.Append(base::DictValue().Set("id", id).Set("name", name).Set("outlineLevel",
            outline >= 0 && outline < 9 ? base::Value(outline + 1) : base::Value()));
      }
      return base::Value(std::move(styles));
    }
    if (*op == "setStyle") {
      const auto id = req.FindInt("id");
      const auto* style = req.FindString("style");
      if (!id || *id < 0 || (!blocks_.contains(*id) && !story_by_id_.contains(*id)) ||
          !style || !model_->paragraph_style_names.contains(*style)) return Fail("Unknown paragraph or style.");
      auto& block = Get(*id);
      if (!block.editable) return Fail("This paragraph is read-only.", IDS_CROFFICE_SCRIPT_READ_ONLY);
      if (block.style == *style) return base::Value(true);
      if (auto it = story_by_id_.find(*id); it != story_by_id_.end())
        result_.story_styles[it->second.first][block.source_index] = *style;
      else
        result_.paragraph_styles[*id] = *style;
      if (block.outline == block.style_outline) block.outline = model_->paragraph_style_levels.at(*style);
      block.style_outline = model_->paragraph_style_levels.at(*style);
      block.style = *style;
      return base::Value(true);
    }
    if (*op == "refreshToc") {
      const auto* mode = req.FindString("mode");
      if (!model_->can_update_contents || !mode || (*mode != "all" && *mode != "pages"))
        return Fail("An editable table of contents and a valid update mode are required.");
      result_.refresh_toc = result_.refresh_toc.value_or(false) || *mode == "all";
      return base::Value(true);
    }
    if (*op == "insertTableAtSelection") return InsertTable(page_.table_anchor, req);
    if (*op == "createDraft") {
      const auto* items = req.FindList("paragraphs");
      if (!items || !(result_.draft = ReadDraftParagraphs(*items))) return Fail("Invalid draft paragraphs.");
      result_.new_document = true;
      return base::Value(true);
    }
    if (*op == "setStoryText") return SetStoryText(req);
    if (*op == "readParagraphs") return ReadParagraphs(req);
    if (*op == "getPageSetup" || *op == "setPageSetup") return SectionPage(req, *op == "setPageSetup");
    if (*op == "tables" || *op == "currentTable") return Tables(*op == "currentTable");
    if (*op == "insertWordRow" || *op == "appendWordRow" || *op == "appendWordColumn" || *op == "repeatWordHeaders")
      return ResizeWordTable(req, *op);
    if (*op == "tableCells") return EditTableCells(req);
    if (*op == "readWordMatrix") return ReadWordMatrix(req);
    if (*op == "findAll") return Search(req, nullptr);
    if (*op == "replaceAll") {
      const auto* replacement = req.FindString("replacement");
      if (!replacement) return Fail("Search and replacement must be single-line text.");
      return Search(req, replacement);
    }
    if (*op == "page") {
      base::ListValue ranges;
      if (page_stale_) return Fail("An edit crossed the captured page boundary. Run the page operation in a new script.", IDS_CROFFICE_SCRIPT_RANGE);
      for (const auto& [id, parts] : page_.ranges) {
        for (const auto& part : parts) ranges.Append(Target(id, part));
      }
      return base::Value(std::move(ranges));
    }
    if (*op == "story" || *op == "independent") {
      auto part = ResolveStory(req, *op == "independent");
      if (!part) return {};
      base::ListValue ids;
      for (size_t id : StoryIds(*part)) ids.Append(static_cast<int>(id));
      return base::Value(std::move(ids));
    }
    if ((*op == "formatState" || *op == "selection") && !blocks_.contains(cursor_.block))
      return Fail("There is no active paragraph.");
    if (*op == "moveChapterBefore") {
      auto from = req.FindInt("from"), to = req.FindInt("to");
      if (!model_->can_move_chapters || !from || !to || *from < 0 || *to < 0)
        return Fail("Chapter movement is unavailable.", IDS_CROFFICE_NAV_MOVE_FAILED);
      auto source = std::ranges::find(word_order_, size_t(*from));
      auto target = std::ranges::find(word_order_, size_t(*to));
      auto level = [&](size_t id) {
        const auto& block = blocks_.at(id);
        return block.body_paragraph ? block.outline : 9;
      };
      if (source == word_order_.end() || target == word_order_.end() ||
          level(*source) >= 9 || level(*source) != level(*target)) return Fail("Select two sibling chapters.");
      const int depth = level(*source);
      if (std::any_of(std::min(source, target), std::max(source, target),
                      [&](size_t id) { return level(id) < depth; })) return Fail("The chapters have different parents.");
      if (source == target) return base::Value(true);
      const auto after = std::find_if(std::next(source), word_order_.end(), [&](size_t id) { return level(id) <= depth; });
      if (after == target) return base::Value(true);
      const auto first = std::min(target, source);
      const auto middle = source < target ? after : source;
      const auto end = source < target ? target : after;
      result_.chapter_moves.push_back({*first, *middle, end == word_order_.end() ? SIZE_MAX : *end});
      std::rotate(first, middle, end);
      page_stale_ = true;
      return base::Value(true);
    }
    if (*op == "chapterParagraphs") {
      auto ids = ChapterParagraphs(req);
      if (!ids) return Fail("The chapter is no longer available.");
      base::ListValue list;
      for (size_t id : *ids) list.Append(static_cast<int>(id));
      return base::Value(std::move(list));
    }
    if (*op == "chapters" || *op == "bodyIds") {
      base::ListValue list;
      for (size_t id : word_order_) {
        const auto& block = blocks_.at(id);
        if (!block.body_paragraph) continue;
        if (*op == "bodyIds") list.Append(static_cast<int>(id));
        else if (block.outline < 9) list.Append(base::DictValue().Set("id", static_cast<int>(id))
            .Set("title", block.Text()).Set("level", block.outline + 1));
      }
      return base::Value(std::move(list));
    }
    if (*op == "headings") {
      auto level = req.FindInt("level");
      if (!level || *level < 0 || *level > 9) return {};
      base::ListValue ids;
      for (size_t i : word_order_) {
        const auto& block = blocks_.at(i);
        if (block.body_paragraph && block.outline < 9 && (!*level || block.outline + 1 == *level))
          ids.Append(static_cast<int>(i));
      }
      return base::Value(std::move(ids));
    }
    if (*op == "formatState") {
      const auto& block = Get(cursor_.block);
      const gfx::Range range(cursor_.selection.GetMin(), cursor_.selection.GetMax());
      auto state = RangeFont(block, range, range.is_empty() && typing_ ? &*typing_ : nullptr);
      state.Set("editable", block.editable);
      return base::Value(std::move(state));
    }
    if (*op == "selection") {
      base::DictValue out;
      out.Set("start", static_cast<int>(cursor_.selection.GetMin()));
      out.Set("end", static_cast<int>(cursor_.selection.GetMax()));
      out.Set("version", versions_[cursor_.block]);
      return base::Value(std::move(out));
    }
    auto id = req.FindInt("id");
    if (!id || *id < 0) return {};
    if (!blocks_.contains(*id) && !story_by_id_.contains(*id)) return Fail("Unknown paragraph.");
    auto& block = Get(*id);
    auto text = block.Text();
    if (*op == "paragraph") {
      base::DictValue out;
      out.Set("text", text);
      out.Set("editable", block.editable);
      out.Set("styleId", block.style);
      out.Set("outlineLevel", OutlineLevel(block));
      out.Set("alignment", block.alignment == "both" ? "Justified" : block.DisplayAlignment());
      out.Set("paragraphFormat", DescribeParagraph(block, *default_font_));
      out.Set("version", versions_[*id]);
      return base::Value(std::move(out));
    }
    if (*op != "read" && *op != "wordHyperlinks" && !block.editable) return Fail("This paragraph is read-only.", IDS_CROFFICE_SCRIPT_READ_ONLY);
    if (*op == "paragraphFormat") {
      const auto* dict = req.FindDict("format");
      ParagraphPatch patch;
      if (!dict || !ParseParagraph(*dict, patch))
        return Fail("Invalid paragraph format. Check the property names, units and conflicting indent or spacing settings.");
      OfficeDocument::ApplyParagraphPatch(block, patch);
      MarkChanged(*id);
      return base::Value(true);
    }
    if (*op == "align") {
      const auto* value = req.FindString("alignment");
      if (!value) return {};
      auto alignment = block.WordAlignment(*value);
      if (alignment.empty()) return Fail("Alignment must be left, center, right, or justified.");
      if (block.DisplayAlignment() != *value && block.alignment != alignment) {
        block.alignment = std::move(alignment);
        MarkChanged(*id);
      }
      return base::Value(true);
    }
    const auto start = req.FindInt("start"), end = req.FindInt("end");
    if (req.FindInt("version") != versions_[*id]) return Fail("Stale range. Obtain a new range after changing text.", IDS_CROFFICE_SCRIPT_RANGE);
    if (!start || !end || *start < 0 || *end < *start || static_cast<size_t>(*end) > text.size())
      return Fail("The range falls outside this paragraph.");
    for (int p : {*start, *end})
      if (static_cast<size_t>(p) < text.size() && U16_IS_TRAIL(text[p])) return Fail("The range splits a UTF-16 surrogate pair.");
    gfx::Range range(*start, *end);
    const bool at_caret = static_cast<size_t>(*id) == cursor_.block && range.is_empty() &&
                          cursor_.selection == range;
    if (*op == "insertParagraphs") {
      if (*id >= static_cast<int>(original_count_) || !block.body_paragraph || !changed_.empty() ||
          !inserted_.empty() || !changed_stories_.empty() || !result_.word_edits.pages.empty() ||
          result_.history_redo || result_.draft) return Fail("Use insertParagraphs as the only edit.");
      const auto* items = req.FindList("paragraphs");
      if (!items) return {};
      result_.draft = ReadDraftParagraphs(*items);
      if (!result_.draft) return Fail("Invalid draft paragraphs.");
      cursor_ = {static_cast<size_t>(*id), range};
      return base::Value(true);
    }
    if (*op == "insertTable") return InsertTable(*id, req);
    if (*op == "wordSetHyperlink") {
      const auto* name = req.FindString("bookmark");
      if (!name || !model_->bookmarks.contains(*name)) return Fail("Unknown Word bookmark.");
      if (range.is_empty()) return Fail("Select text for the bookmark link.");
      if (model_->track_revisions || block.permission_text_only)
        return Fail("Bookmark links require ordinary editable text with change tracking off.", IDS_CROFFICE_SCRIPT_READ_ONLY);
      bool changed = false;
      size_t offset = 0;
      for (const auto& run : block.runs) {
        const size_t begin = offset;
        offset += run.text.size();
        if (begin >= range.end()) break;
        if (run.text.empty() || offset <= range.start()) continue;
        if (run.IsProtectedField() || run.field_content || !run.field_code.empty())
          return Fail("Cannot change a hyperlink inside a field or protected range.", IDS_CROFFICE_SCRIPT_READ_ONLY);
        changed |= size_t(run.bookmark_link) >= block.link_targets.size() || block.link_targets[run.bookmark_link] != *name;
      }
      if (!changed) return base::Value(true);
      CharacterFormat patch;
      patch.bookmark = std::make_shared<const std::string>(*name);
      for (int i = 0; i < static_cast<int>(block.link_targets.size()); ++i) {
        if (block.link_targets[i] == *name && !block.link_tips.contains(i)) {
          patch.bookmark_index = i;
          break;
        }
      }
      if (patch.bookmark_index < 0) {
        patch.bookmark_index = block.link_targets.size();
        block.link_targets.push_back(*name);
      }
      OfficeDocument::RewriteRanges(block, base::span_from_ref(range), {}, &patch);
      MarkChanged(*id);
      if (track_ranges_ && static_cast<size_t>(*id) < original_count_)
        result_.word_feedback_ranges[*id].push_back(range);
      return base::Value(true);
    }
    if (*op == "wordHyperlinks") {
      base::ListValue links;
      size_t offset = 0;
      for (auto run = block.runs.begin(); run != block.runs.end() && offset < range.end();) {
        const int index = run->bookmark_link;
        const size_t first = offset;
        do { offset += run->text.size(); ++run; } while (run != block.runs.end() && run->bookmark_link == index);
        const size_t begin = std::max<size_t>(first, range.start()), stop = std::min<size_t>(offset, range.end());
        if (begin >= stop || size_t(index) >= block.link_targets.size()) continue;
        const auto& target = block.link_targets[index];
        const bool external = target.starts_with(kExternalLink);
        const auto tip = block.link_tips.find(index);
        links.Append(base::DictValue().Set("start", static_cast<int>(begin)).Set("end", static_cast<int>(stop))
            .Set("text", std::u16string_view(text).substr(begin, stop - begin))
            .Set("type", external ? "external" : "bookmark").Set("target", std::string_view(target).substr(external ? 1 : 0))
            .Set("tooltip", tip == block.link_tips.end() ? std::u16string() : tip->second));
      }
      return base::Value(std::move(links));
    }
    if (*op == "read") {
      base::DictValue out;
      out.Set("text", std::u16string_view(text).substr(*start, range.length()));
      out.Set("font", RangeFont(block, range, at_caret && typing_ ? &*typing_ : nullptr));
      return base::Value(std::move(out));
    }
    if (story_by_id_.contains(*id) && *op == "replace") {
      const auto segments = StoryText(block);
      const bool ordinary = text.empty() || std::ranges::any_of(segments, [&](gfx::Range segment) {
        return range.IsBoundedBy(segment);
      });
      if (!ordinary || (range.is_empty() && block.TypingAt(range.start()).field_content))
        return Fail("This header/footer range crosses a field, break, or positioned tab. Select ordinary text.", IDS_CROFFICE_SCRIPT_READ_ONLY);
    }
    if (*op == "format") {
      if (story_by_id_.contains(*id)) {
        size_t offset = 0;
        for (const auto& run : block.runs) {
          const size_t limit = offset + run.text.size();
          if (run.field_content && !range.is_empty() &&
              ((range.start() > offset && range.start() < limit) ||
               (range.end() > offset && range.end() < limit)))
            return Fail("Select the whole field result to format it.", IDS_CROFFICE_SCRIPT_READ_ONLY);
          offset = limit;
        }
      }
      const auto* dict = req.FindDict("format");
      CharacterFormat patch;
      if (!dict || !ParseFormat(*dict, patch))
        return Fail("Invalid font format. Use #RRGGBB for color, a Word highlight name, and a supported font size.");
      if (range.is_empty()) {
        if (!at_caret) return base::Value(true);
        if (!typing_) typing_.emplace();
        ParseFormat(*dict, *typing_);
      } else {
        OfficeDocument::RewriteRanges(block, base::span_from_ref(range), {}, &patch);
        if (track_ranges_ && static_cast<size_t>(*id) < original_count_)
          result_.word_feedback_ranges[*id].push_back(range);
        MarkChanged(*id);
      }
    } else if (*op == "replace") {
      const auto* value = req.FindString("text");
      if (!value) return {};
      const auto replacement = base::UTF8ToUTF16(*value);
      if (!PlainText(replacement)) return {};
      const bool changed = std::u16string_view(text).substr(*start, range.length()) != replacement;
      const auto page = page_.ranges.find(*id);
      if (!range.is_empty() && !page_stale_ && page != page_.ranges.end() &&
          std::ranges::any_of(page->second, [&](gfx::Range span) { return range.IsBoundedBy(span); }))
        result_.page_replacements = changed ? 1 : 0;
      if (!changed) return base::Value(true);
      if (story_by_id_.contains(*id) && !range.is_empty()) {
        OfficeDocument::RewriteRanges(block, base::span_from_ref(range), replacement, nullptr);
      } else {
        text.replace(*start, range.length(), replacement);
        const gfx::Range after(*start + replacement.size());
        block.runs = block.RunsWithText(range, after, text, at_caret && typing_ ? &*typing_ : nullptr);
      }
      TextChanged(*id, base::span_from_ref(range), replacement.size());
    } else return {};
    return base::Value(true);
  }

  std::vector<size_t> word_order_;
  std::map<size_t, Block> blocks_;
  std::unique_ptr<OfficeDocument> model_;
  const size_t initial_styles_ = model_->cell_styles.size();
  std::map<std::string, std::unique_ptr<OfficeDocument>> chart_books_;
  std::set<std::string> edited_chart_books_;
  std::unique_ptr<OfficeDocument> workbook_;
  std::vector<int> sheet_order_;
  bool recalculated_ = false;
  std::vector<DocumentEdits::SheetAction> pending_outlines_;
  std::map<int, gfx::Vector2d> live_offsets_;
  std::map<int, gfx::Size> initial_picture_sizes_;
  std::map<int, size_t> single_text_paragraphs_;
  WordScriptPage page_;
  std::unique_ptr<gfx::FontList> default_font_;
  bool page_stale_ = false;
  size_t remaining_growth_ = 16u << 20;
  const bool track_ranges_;
  size_t next_id_;
  const size_t original_count_ = next_id_;
  std::map<size_t, std::vector<size_t>> inserted_;
  std::vector<std::pair<size_t, size_t>> appended_cells_;
  std::set<std::pair<size_t, CellAddress>> sheet_writes_;
  std::map<std::string, std::vector<size_t>> story_ids_;
  std::map<size_t, std::pair<std::string, size_t>> story_by_id_;
  std::set<std::string> changed_stories_;
  std::map<size_t, int> versions_;
  Cursor cursor_;
  std::optional<CharacterFormat> typing_;
  std::set<size_t> changed_;
  DocumentScriptResult result_;
};

class ScriptDeadline : public base::Watchdog::Delegate {
 public:
  explicit ScriptDeadline(v8::Isolate& isolate) : isolate_(isolate) {}
  void Alarm() override { isolate_->TerminateExecution(); }

 private:
  const raw_ref<v8::Isolate> isolate_;
};

DocumentScriptResult Execute(AiCommandTiming timing, DocumentScriptSource input, std::string sdk, std::map<size_t, Block> blocks,
                         std::unique_ptr<OfficeDocument> model, WordScriptPage page, Cursor cursor,
                         std::optional<CharacterFormat> typing, std::unique_ptr<gfx::FontList> default_font) {
  const auto setup_start = timing.Mark("script_worker_started");
  absl::Cleanup setup_failed = [&] { timing.Mark("js_setup", setup_start, "failed"); };
  Session session(std::move(blocks), std::move(model), std::move(page), cursor, std::move(typing), std::move(default_font), timing.id != 0);
  std::string source;
  std::string label = "Codex";
  if (auto* path = std::get_if<base::FilePath>(&input)) {
    label = path->BaseName().AsUTF8Unsafe();
    if (!base::ReadFileToStringWithMaxSize(*path, &source, 4 * 1024 * 1024))
      return session.Finish("Could not read the script.");
  } else {
    source = std::move(std::get<std::string>(input));
    if (source.empty() || source.size() > 65536) return session.Finish("Invalid Codex script length.");
  }
  if (sdk.empty()) return session.Finish("Could not read the document SDK.");
  if (!base::IsStringUTF8(source)) return session.Finish("Script must be UTF-8.");

  static std::once_flag init;
  std::call_once(init, [] {
    if (gin::IsolateHolder::Initialized()) return;
#if defined(V8_USE_EXTERNAL_STARTUP_DATA)
    gin::V8Initializer::LoadV8Snapshot();
#endif
    gin::IsolateHolder::Initialize(gin::IsolateHolder::kStrictMode,
        gin::ArrayBufferAllocator::SharedInstance(), nullptr, "--jitless");
  });
  gin::IsolateHolder holder(base::SingleThreadTaskRunner::GetCurrentDefault(),
      gin::IsolateHolder::kSingleThread, gin::IsolateHolder::kDisallowAtomicsWait,
      gin::IsolateHolder::IsolateType::kUtility);
  auto* isolate = holder.isolate();
  ScriptDeadline deadline(*isolate);
  base::Watchdog watchdog(base::Seconds(15), "crOffice document script", true, &deadline);
  watchdog.Arm();

  v8::Isolate::Scope isolate_scope(isolate);
  v8::HandleScope handles(isolate);
  isolate->SetMicrotasksPolicy(v8::MicrotasksPolicy::kExplicit);
  auto context = v8::Context::New(isolate);
  if (std::holds_alternative<std::string>(input)) context->AllowCodeGenerationFromStrings(false);
  v8::Context::Scope context_scope(context);
  v8::TryCatch caught(isolate);
  auto error_text = [&](v8::Local<v8::Value> value) {
    std::string text = "Script failed.";
    v8::Local<v8::String> message;
    if (value.IsEmpty()) return text;
    if (value->ToString(context).ToLocal(&message)) text = gin::V8ToString(isolate, message);
    constexpr std::string_view marker = "croffice-user-script:";
    v8::Local<v8::Value> stack;
    if (text.find(marker) == text.npos && value->IsObject() &&
        v8::TryCatch::StackTrace(context, value).ToLocal(&stack) && stack->IsString()) {
      const auto frames = gin::V8ToString(isolate, stack.As<v8::String>());
      auto at = frames.find(marker);
      if (at != frames.npos) {
        auto end = frames.find_first_not_of("0123456789:", at + marker.size());
        text += "\n" + frames.substr(at, end - at);
      }
    }
    base::ReplaceSubstringsAfterOffset(&text, 0, marker, label + ":");
    return text;
  };
  auto exception = [&] {
    if (caught.HasTerminated()) return std::string("Script timed out.");
    auto detail = error_text(caught.Exception());
    auto message = caught.Message();
    if (!message.IsEmpty() && gin::V8ToString(isolate, message->GetScriptResourceName()) == "croffice-user-script") {
      detail += "\n" + label + ":" +
          base::NumberToString(message->GetLineNumber(context).FromMaybe(1)) + ":" +
          base::NumberToString(message->GetStartColumn(context).FromMaybe(0) + 1);
    }
    return detail;
  };
  auto evaluate = [&](const std::string& code, const char* name, int offset, v8::Local<v8::Value>* out) {
    v8::Local<v8::Script> script;
    v8::ScriptOrigin origin(gin::StringToV8(isolate, name), offset);
    return v8::Script::Compile(context, gin::StringToV8(isolate, code), &origin).ToLocal(&script) &&
           script->Run(context).ToLocal(out);
  };
  v8::Local<v8::Value> factory, user, invoke, ids;
  if (!evaluate(sdk, "croffice-word-api", 0, &factory) || !factory->IsFunction() ||
      !evaluate("(async function(office) {\n" + source + "\n})", "croffice-user-script", -1, &user) ||
      !user->IsFunction()) return session.Finish(exception());
  auto json = base::WriteJson(session.Metadata());
  if (!json || !v8::JSON::Parse(context, gin::StringToV8(isolate, *json)).ToLocal(&ids))
    return session.Finish(exception());
  auto tpl = gin::CreateFunctionTemplate(isolate, base::BindRepeating(&Session::Invoke, base::Unretained(&session)));
  v8::Local<v8::Function> native;
  if (!tpl->GetFunction(context).ToLocal(&native)) return session.Finish(exception());
  v8::Local<v8::Value> inputs[] = {native, ids, v8::Integer::NewFromUnsigned(isolate, cursor.block)};
  if (!factory.As<v8::Function>()->Call(context, v8::Undefined(isolate), 3, inputs).ToLocal(&invoke) ||
      !invoke->IsFunction()) return session.Finish(exception());
  v8::Local<v8::Value> value;
  std::move(setup_failed).Cancel();
  const auto js_start = timing.Mark("js_setup", setup_start);
  auto finish_js = [&](std::string error) {
    const auto end = timing.Mark("js_run", js_start, error.empty() ? "ok" : "failed");
    auto result = session.Finish(std::move(error));
    result.js_finished = end;
    return result;
  };
  if (!invoke.As<v8::Function>()->Call(context, v8::Undefined(isolate), 1, &user).ToLocal(&value) ||
      !value->IsPromise()) return finish_js(exception());
  isolate->PerformMicrotaskCheckpoint();
  auto promise = value.As<v8::Promise>();
  if (isolate->IsExecutionTerminating() || caught.HasTerminated()) return finish_js("Script timed out.");
  if (promise->State() == v8::Promise::kRejected)
    return finish_js(error_text(promise->Result()));
  if (promise->State() != v8::Promise::kFulfilled) return finish_js("Script did not complete.");
  return finish_js({});
}

}  // namespace

void RunDocumentScript(DocumentScriptSource input, const OfficeDocument& document, WordScriptPage page, Cursor cursor,
                   std::optional<CharacterFormat> typing, base::OnceCallback<void(DocumentScriptResult)> reply,
                   AiCommandTiming timing) {
  const auto snapshot_start = timing.Mark("snapshot_started");
  // Copy paragraph state for the worker. The live document and its package stay on the UI sequence.
  std::map<size_t, Block> snapshot;
  std::unique_ptr<OfficeDocument> model;
  page.can_undo |= document.can_undo();
  page.can_redo |= document.can_redo();
  if (document.format == "xlsx") {
    model = document.SheetScriptSnapshot();
    model->snapshot = document.snapshot;
  } else if (document.format == "pptx") {
    model = std::make_unique<OfficeDocument>();
    model->format = document.format;
    model->sections = document.sections;
    model->slide_shapes = document.slide_shapes;
    model->snapshot = document.snapshot;
    for (const auto& [section, objects] : document.slide_geometry)
      for (const auto& object : objects)
        if (object.chart && model->slide_shapes.contains(object.shape))
          page.charts.emplace(object.shape, object.chart);
    model->shape_offsets = document.shape_offsets;
    model->picture_sizes = document.picture_sizes;
    model->picture_edits = document.picture_edits;
    if (!document.picture_edits.empty()) model->slide_transforms = document.slide_transforms;
    model->shape_fills = document.shape_fills;
    model->shape_parent_group = document.shape_parent_group;
    model->paper_width = document.paper_width;
    model->paper_height = document.paper_height;
    for (const auto& block : document.blocks) {
      const auto fitted = document.fitted_slide_sizes.find(block.shape);
      if (fitted == document.fitted_slide_sizes.end() || !model->slide_shapes.contains(block.shape)) continue;
      auto bounds = document.slide_transforms.at(block.shape).MapRect(gfx::RectF(gfx::SizeF(fitted->second)));
      bounds.Offset(document.SlideResizeShift(block, fitted->second));
      // slide_transforms includes live movement. The session adds that movement
      // to every shape when reading or aligning it, including group offsets.
      bounds.Offset(-gfx::Vector2dF(document.SlideOffset(block.shape, document.shape_offsets)));
      model->slide_shapes.at(block.shape).bounds = bounds;
    }
    for (const auto& [shape, size] : document.picture_sizes) {
      const auto original = document.picture_edits.at(shape).original;
      auto info = model->slide_shapes.find(shape);
      if (size == original || info == model->slide_shapes.end()) continue;
      auto bounds = document.PictureTransform(shape, 0).MapRect(gfx::RectF(gfx::SizeF(original)));
      bounds.Offset(-gfx::Vector2dF(document.SlideOffset(shape, document.shape_offsets)));
      info->second.bounds = bounds;
    }
    model->can_manage_slides = document.can_manage_slides;
    model->hidden_slides = document.hidden_slides;
    model->slide_names = document.slide_names;
    model->speaker_notes = document.speaker_notes;
    for (size_t i = 0; i < document.blocks.size(); ++i) {
      const auto& block = document.blocks[i];
      if (block.slide_fixed || block.shape < 0) continue;
      auto& copy = snapshot[i];
      copy.section = block.section;
      copy.shape = block.shape;
      copy.editable = block.editable;
      copy.runs = block.runs;
    }
  } else {
    page.title = document.TitleParagraph(cursor);
    for (size_t i = 0; i < document.blocks.size(); ++i) {
      const auto& source = document.blocks[i];
      auto& copy = snapshot[i];
      static_cast<ParagraphFormat&>(copy) = source;
      copy.word_grid = source.word_grid;
      copy.paragraph_patch = source.paragraph_patch;
      copy.position_tabs = source.position_tabs;
      copy.runs = source.runs;
      copy.link_targets = source.link_targets;
      copy.link_tips = source.link_tips;
      copy.body_paragraph = source.body_paragraph;
      copy.floating_text = source.floating_text;
      copy.shape = source.shape;
      copy.endnote_paragraph = source.endnote_paragraph;
      copy.editable = source.editable;
      copy.permission_text_only = source.permission_text_only;
      copy.section = source.section;
      copy.ends_section = source.ends_section;
      copy.source_index = source.source_index;
      copy.table_id = source.table_id;
      copy.formula_table = source.formula_table;
      copy.table_columns = source.table_columns;
      copy.inserted_table = source.inserted_table;
      copy.row = source.row;
      copy.column = source.column;
      copy.grid_span = source.grid_span;
      copy.cell_fill = source.cell_fill;
      copy.edited_cell_fill = source.edited_cell_fill;
      copy.merge_anchor = source.merge_anchor;
    }
    model = std::make_unique<OfficeDocument>();
    model->format = document.format;
    model->bookmark_columns = document.bookmark_columns;
    for (const auto& [name, start] : document.bookmarks) {
      const auto end = document.bookmark_ends.find(name);
      if (end == document.bookmark_ends.end()) continue;
      model->bookmarks.emplace(name, Bookmark{document.BookmarkBlock(start), start.first_run});
      model->bookmark_ends.emplace(name, Bookmark{document.BookmarkBlock(end->second), end->second.first_run});
    }
    model->word_revisions = document.word_revisions;
    for (auto& change : model->word_revisions)
      if (change.block != SIZE_MAX) change.block = document.BookmarkBlock({change.block, change.first_run});
    model->checkboxes = document.checkboxes;
    for (auto& field : model->checkboxes) field.original = field.current;
    model->filling_forms = document.filling_forms;
    model->mapped_forms = document.mapped_forms;
    model->opening_viewport = document.opening_viewport;
    model->word_comments = document.word_comments;
    model->original_preview = document.original_preview;
    model->comment_ranges = document.comment_ranges;
    for (auto& [id, anchor] : model->comment_ranges) {
      for (auto* endpoint : {&anchor.start, &anchor.end})
        if (*endpoint) (*endpoint)->block = document.BookmarkBlock(**endpoint);
    }
    for (size_t i = 0; !model->word_comments.empty() && i < document.blocks.size(); ++i) {
      const auto& block = document.blocks[i];
      for (const auto& picture : block.pictures) {
        if (!picture.comment || !model->word_comments.contains(picture.comment_id) ||
            model->comment_ranges.contains(picture.comment_id)) continue;
        const size_t origin = picture.before_run < block.runs.size() ? block.runs[picture.before_run].origin : SIZE_MAX;
        const Bookmark point{i, origin};
        model->comment_ranges.emplace(picture.comment_id, OfficeDocument::CommentRange{point, point});
      }
    }
    model->word_sections = document.word_sections;
    model->word_stories = document.word_stories;
    model->even_headers = document.even_headers;
    model->default_word_paragraph = document.default_word_paragraph;
    model->can_update_contents = document.can_update_contents;
    model->can_move_chapters = document.can_move_chapters;
    model->track_revisions = document.track_revisions;
    model->paragraph_style_names = document.paragraph_style_names;
    model->paragraph_style_levels = document.paragraph_style_levels;
  }
  // ResourceBundle's font cache belongs to the UI sequence.
  const auto& font = views::Textfield::GetDefaultFontList();
  std::vector<std::string> families;
  for (const auto& face : font.GetFonts()) families.push_back(face.GetFontName());
  auto default_font = std::make_unique<gfx::FontList>(families, font.GetFontStyle(), font.GetFontSize(), font.GetFontWeight());
  auto sdk = ui::ResourceBundle::GetSharedInstance().LoadDataResourceString(IDR_CROFFICE_WORD_SCRIPT);
  timing.Mark("snapshot_ready", snapshot_start);
  base::ThreadPool::CreateSingleThreadTaskRunner({base::MayBlock(), base::TaskPriority::USER_VISIBLE})
      ->PostTaskAndReplyWithResult(FROM_HERE, base::BindOnce(&Execute, timing, std::move(input), std::move(sdk),
          std::move(snapshot), std::move(model), std::move(page), cursor, std::move(typing), std::move(default_font)), std::move(reply));
}

}  // namespace croffice
