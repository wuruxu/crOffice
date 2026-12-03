#include "crOffice/script/word_script.h"

#include "crOffice/script/excel_range.h"

#include "ui/views/controls/textfield/textfield.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <set>
#include <tuple>
#include <utility>

#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/memory/raw_ref.h"
#include "base/i18n/break_iterator.h"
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

bool PlainText(std::u16string_view text) {
  return std::ranges::none_of(text, [](char16_t c) {
    return c < 0x20 || c == 0xfffe || c == 0xffff;
  });
}

bool ParseFormat(const base::DictValue& values, CharacterFormat& format) {
  if (values.empty()) return false;
  for (const auto [key, value] : values) {
    if (key == "bold" && value.is_bool()) format.bold = value.GetBool();
    else if (key == "italic" && value.is_bool()) format.italic = value.GetBool();
    else if (key == "strike" && value.is_bool()) format.strike = value.GetBool();
    else if (key == "underline" && value.is_string()) {
      format.underline = Run::ParseUnderline(value.GetString());
      if (!format.underline) return false;
    } else if (key == "color" && value.is_string()) {
      const auto& color = value.GetString();
      unsigned rgb;
      if (color.size() != 7 || color.front() != '#' ||
          !std::ranges::all_of(std::string_view(color).substr(1), base::IsHexDigit<char>) ||
          !base::HexStringToUInt(std::string_view(color).substr(1), &rgb)) return false;
      format.rgb = rgb;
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
          Cursor cursor, std::optional<CharacterFormat> typing, std::unique_ptr<gfx::FontList> default_font)
      : blocks_(std::move(blocks)), model_(std::move(model)), page_(std::move(page)), default_font_(std::move(default_font)),
        next_id_(blocks_.empty() ? 0 : blocks_.rbegin()->first + 1), cursor_(cursor), typing_(std::move(typing)) {}

  std::string Invoke(std::string input, bool write) {
    auto req = base::JSONReader::ReadDict(input, base::JSON_PARSE_RFC);
    if (!req) return R"({"error":"Invalid request."})";
    const auto previous_count = result_.page_replacements;
    if (write) {
      result_.page_replacements.reset();
      result_.sheet_summary.clear();
    }
    auto value = result_.error.empty() ? Dispatch(*req) : std::nullopt;
    if (write) {
      // Report a page total only if every queued write was a replacement there.
      if (has_writes_ && !previous_count) result_.page_replacements.reset();
      if (result_.page_replacements) *result_.page_replacements += previous_count.value_or(0);
      has_writes_ = true;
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
    for (auto i : model_->visible_sheets) {
      base::DictValue sheet;
      sheet.Set("index", static_cast<int>(i));
      sheet.Set("name", model_->sections.at(i));
      sheets.Append(std::move(sheet));
    }
    out.Set("sheets", std::move(sheets));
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
      for (const auto& part : changed_stories_)
        result_.word_edits.stories.parts.emplace(part, std::move(model_->word_stories.at(part)));
      result_.cursor = cursor_;
      result_.typing = std::move(typing_);
      for (const auto& [anchor, ids] : inserted_) {
        auto& cells = result_.word_edits.inserted[anchor];
        for (auto id : ids) cells.push_back(std::move(blocks_.at(id)));
      }
      for (size_t id : changed_)
        if (id < original_count_) result_.paragraphs.emplace(id, std::move(blocks_.at(id)));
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
    bool whole_word = false;
    if (options) {
      for (const auto [key, value] : *options) {
        if (key == "wholeWord" && value.is_bool()) whole_word = value.GetBool();
        else if (key == "occurrence" && value.is_string()) occurrence = value.GetString();
        else return Fail("Unknown replacement option.");
      }
      if (occurrence != "all" && occurrence != "first" && occurrence != "even" && occurrence != "odd")
        return Fail("Unknown occurrence filter.");
    }
    size_t matched = 0, replaced = 0;
    Ranges targets;
    auto whole = [&](size_t id) {
      size_t length = 0;
      for (const auto& run : Get(id).runs) length += run.text.size();
      targets[id].emplace_back(0, length);
    };
    if (model_->format == "pptx") {
      if (!replacement_arg) return {};
      const auto shape = scope->is_dict() ? scope->GetDict().FindInt("shape") : std::nullopt;
      if (!shape && !(scope->is_string() && scope->GetString() == "slide")) return {};
      for (const auto& [id, block] : blocks_)
        if (!shape || block.shape == *shape) whole(id);
    } else if (scope->is_string() && scope->GetString() == "body") {
      for (const auto& [id, block] : blocks_) if (block.body_paragraph) whole(id);
    } else if (scope->is_string() && scope->GetString() == "page") {
      if (page_stale_) return Fail("An edit crossed the captured page boundary. Run the page operation in a new script.", IDS_CROFFICE_SCRIPT_RANGE);
      targets = page_.ranges;
      if (replacement_arg) result_.page_replacements = 0;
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
    for (const auto& [id, ranges] : targets) {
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
        for (size_t pos = 0; (pos = segment.find(needle, pos)) != segment.npos; pos += needle.size()) {
          const size_t start = begin + pos, stop = start + needle.size();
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
      } else if (needle != replacement) {
        if (!block.editable) return Fail("A match is in a read-only paragraph.", IDS_CROFFICE_SCRIPT_READ_ONLY);
        if (replacement.size() > needle.size()) {
          const size_t growth = replacement.size() - needle.size();
          if (matches.size() > remaining_growth_ / growth) return Fail("The replacement exceeds the script text limit.");
          remaining_growth_ -= matches.size() * growth;
        }
        OfficeDocument::RewriteRanges(block, matches, replacement, nullptr);
        TextChanged(id, matches, replacement.size());
        replaced += matches.size();
        if (result_.page_replacements) *result_.page_replacements += matches.size();
      }
    }
    if (!replacement_arg) return base::Value(std::move(found));
    base::DictValue summary;
    summary.Set("matched", static_cast<double>(matched));
    summary.Set("replaced", static_cast<double>(replaced));
    if (scope->is_string() && scope->GetString() == "page") summary.Set("pageNumber", static_cast<int>(page_.number));
    return base::Value(std::move(summary));
  }

  std::optional<base::Value> ReadParagraphs(const base::DictValue& req) {
    const auto* fields = req.FindList("fields");
    int skip = req.FindInt("offset").value_or(0);
    int remaining = req.FindInt("limit").value_or(static_cast<int>(kMaxDocumentBlocks));
    if (!fields || skip < 0 || remaining < 0) return {};
    for (const auto& field : *fields)
      if (!field.is_string() || (field.GetString() != "text" && field.GetString() != "editable" &&
          field.GetString() != "alignment" && field.GetString() != "paragraphFormat")) return {};
    base::ListValue rows;
    for (const auto& [id, block] : blocks_) {
      if (!remaining) break;
      if (!block.body_paragraph) continue;
      if (skip) { --skip; continue; }
      --remaining;
      base::DictValue row;
      for (const auto& field : *fields) {
        const auto& name = field.GetString();
        if (name == "text") row.Set(name, block.Text());
        else if (name == "editable") row.Set(name, block.editable);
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

  base::Value Tables() const {
    base::ListValue tables;
    std::map<std::tuple<bool, uint64_t, int>, size_t> indices;
    auto append = [&](size_t id) {
      const auto& cell = blocks_.at(id);
      if (cell.table_id < 0 && !cell.inserted_table) return;
      // Newly staged table IDs live in a separate namespace from committed IDs.
      auto [it, fresh] = indices.try_emplace(
          std::tuple{id >= original_count_, cell.inserted_table, cell.table_id}, tables.size());
      if (fresh) tables.Append(base::ListValue());
      base::DictValue entry;
      entry.Set("id", static_cast<int>(id));
      entry.Set("row", cell.row);
      entry.Set("column", cell.column);
      entry.Set("span", cell.grid_span);
      entry.Set("source", static_cast<int>(cell.source_index));
      if (cell.merge_anchor) entry.Set("anchor", static_cast<int>(*cell.merge_anchor));
      tables[it->second].GetList().Append(std::move(entry));
    };
    for (size_t i = 0; i < original_count_; ++i) {
      append(i);
      if (auto it = inserted_.find(i); it != inserted_.end())
        for (auto id : it->second) append(id);
    }
    return base::Value(std::move(tables));
  }

  std::optional<base::Value> SummarizeRange(size_t sheet, CellRange range, const base::ListValue* metrics) {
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

  std::optional<base::Value> SheetRange(const base::DictValue& req, const std::string& op) {
    const auto sheet = req.FindInt("sheet");
    const auto* address = req.FindString("address");
    const auto range = address ? CellRange::Parse(*address) : std::nullopt;
    if (!sheet || *sheet < 0 || !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet)) || !range)
      return Fail("Specify a visible worksheet and an A1 cell or rectangular range.");
    if (op == "sheetSummary") return SummarizeRange(*sheet, *range, req.FindList("metrics"));
    const int height = range->last.row - range->first.row + 1, width = range->last.column - range->first.column + 1;
    if (height > 65536 / width) return Fail("Read or write at most 65536 cells per range.");
    if (op == "sheetRead") {
      const auto* fields = req.FindList("fields");
      if (!fields || fields->empty()) return {};
      base::DictValue out;
      for (const auto& field : *fields) {
        if (!field.is_string()) return {};
        const auto& name = field.GetString();
        if (name != "values" && name != "text" && name != "formulas") return {};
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
      const bool complete = model_->VisitSheetCells(*sheet, *range, [&](const Block& cell) {
        const int r = cell.row - range->first.row, c = cell.column - range->first.column;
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
              if (!raw.empty() || cell.runs.front().input_type == CellInputType::kText ||
                  (cell.string_cache && !cell.runs.front().input_type)) value = base::Value(raw);
            }
          }
        }
        return payload <= (16u << 20);
      });
      if (!complete) return Fail("Read this range in smaller chunks.");
      return base::Value(std::move(out));
    }
    if (op == "sheetFormat") {
      const auto* patch = req.FindDict("format");
      if (!patch || patch->empty()) return {};
      CharacterFormat font;
      std::optional<uint32_t> fill;
      CellStyleEdit layout{};
      for (const auto [key, value] : *patch) {
        if (key == "underline" && value.is_string()) {
          const auto& mode = value.GetString();
          if (mode == "none") layout.font.underline = SheetUnderline::kNone;
          else if (mode == "single") layout.font.underline = SheetUnderline::kSingle;
          else if (mode == "double") layout.font.underline = SheetUnderline::kDouble;
          else if (mode == "singleAccounting") layout.font.underline = SheetUnderline::kSingleAccounting;
          else if (mode == "doubleAccounting") layout.font.underline = SheetUnderline::kDoubleAccounting;
          else return Fail("Invalid underline style.");
        } else if (key == "verticalAlignment" && value.is_string()) {
          layout.vertical = value.GetString();
          if (layout.vertical != "top" && layout.vertical != "center" && layout.vertical != "bottom" &&
              layout.vertical != "justify" && layout.vertical != "distributed") return Fail("Invalid vertical alignment.");
        } else if (key == "size") {
          const auto points = value.GetIfDouble();
          if (!points || *points < 1 || *points > 409) return Fail("Font size must be between 1 and 409 points.");
          layout.font.points = *points;
        } else if (key == "bold" || key == "italic" || key == "color" || key == "name") {
          if (!ParseFormat(base::DictValue().Set(key, value.Clone()), font)) return {};
        } else if (key == "fill") {
          CharacterFormat color;
          if (!ParseFormat(base::DictValue().Set("color", value.Clone()), color)) return {};
          fill = color.rgb;
        } else if (key == "horizontalAlignment" && value.is_string()) {
          layout.horizontal = value.GetString();
          if (layout.horizontal != "general" && layout.horizontal != "left" &&
              layout.horizontal != "center" && layout.horizontal != "right" && layout.horizontal != "fill" &&
              layout.horizontal != "justify" && layout.horizontal != "distributed" &&
              layout.horizontal != "centerContinuous") return Fail("Unsupported horizontal alignment.");
        } else if (key == "wrapText" && value.is_bool()) {
          layout.wrap = value.GetBool();
        } else if (key == "numberFormat" && value.is_string()) {
          const auto& code = value.GetString();
          if (!PlainText(base::UTF8ToUTF16(code)) || !(layout.number = model_->InternNumberFormat(code)))
            return Fail("Invalid number format.");
        } else return {};
      }
      for (int i = 0; i < range->CellCount(); ++i) {
        const auto at = range->AddressAt(i);
        bool changed = false;
        if (!model_->SetScriptCellFormat(*sheet, at, font, fill, changed, layout))
          return Fail("Cannot format " + at.Name() + ". Check sheet protection, merged cells and cell limits.");
        if (changed) sheet_writes_.emplace(*sheet, at);
      }
      return base::Value(true);
    }
    const auto* matrix = req.FindList("matrix");
    if (!matrix || matrix->size() != size_t(height)) return Fail("The matrix height must match the range.");
    for (int r = 0; r < height; ++r) {
      const auto* row = (*matrix)[r].GetIfList();
      if (!row || row->size() != size_t(width)) return Fail("The matrix width must match the range.");
      for (int c = 0; c < width; ++c) {
        const auto& value = (*row)[c];
        std::u16string text;
        CellInputType type = CellInputType::kBlank;
        if (op == "sheetFormulas") {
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
        const CellAddress at{range->first.row + r, range->first.column + c};
        bool changed = false;
        if (!model_->SetScriptCell(*sheet, at, std::move(text), type, changed))
          return Fail("Cannot write " + at.Name() + ". Check protection, merged cells, validation and cell limits.");
        if (changed) sheet_writes_.emplace(*sheet, at);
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

  std::optional<base::Value> Dispatch(const base::DictValue& req) {
    const auto* op = req.FindString("op");
    if (!op) return Fail("Missing operation name.");
    if (result_.draft) return Fail("Insert paragraphs in a separate script operation.");
    if (*op == "history") {
      auto redo = req.FindBool("redo");
      if (!redo || (*redo ? !page_.can_redo : !page_.can_undo)) return Fail("History command is unavailable.");
      result_.history_redo = *redo;
      return base::Value(true);
    }
    if (model_->format == "xlsx") {
      if (op->starts_with("excel"))
        return RunExcelRangeOperation(*model_, req, sheet_writes_, result_.sheet_summary, result_.error);
      if (*op == "sheetUsedRange") {
        auto sheet = req.FindInt("sheet");
        if (!sheet || *sheet < 0 || !std::ranges::binary_search(model_->visible_sheets, size_t(*sheet))) return {};
        std::optional<CellRange> used;
        if (!model_->VisitSheetCells(*sheet, {{1, 0}, {1048576, 16383}}, [&](const Block& block) {
              if (!block.HasStoredFormula() && !block.original_cell_style && block.cell_style == 0 &&
                  std::ranges::all_of(block.runs, [](const Run& run) { return run.text.empty(); })) return true;
              const CellAddress at{block.row, block.column};
              if (!used) used = CellRange{at, at};
              used->first.row = std::min(used->first.row, at.row);
              used->first.column = std::min(used->first.column, at.column);
              used->last.row = std::max(used->last.row, at.row);
              used->last.column = std::max(used->last.column, at.column);
              return true;
            })) return Fail("Cannot determine worksheet extent.");
        return used ? base::Value(used->first.Name() + ":" + used->last.Name()) : base::Value();
      }
      if (*op == "sheetSummary" || *op == "sheetRead" || *op == "sheetValues" || *op == "sheetFormulas" || *op == "sheetFormat") return SheetRange(req, *op);
      return {};
    }
    if (model_->format == "pptx") {
      if (*op == "slideShapes") {
        base::ListValue ids;
        std::set<int> seen;
        for (const auto& [id, block] : blocks_) if (seen.insert(block.shape).second) ids.Append(block.shape);
        return base::Value(std::move(ids));
      }
      if (*op == "slideText") {
        auto shape = req.FindInt("shape");
        if (!shape) return {};
        std::u16string text;
        bool found = false;
        for (const auto& [id, block] : blocks_) {
          if (block.shape != *shape) continue;
          if (found) text.push_back(u'\n');
          text += block.Text();
          found = true;
        }
        return found ? std::optional(base::Value(text)) : std::nullopt;
      }
      if (*op != "replaceAll") return {};
    }
    if (*op == "createDraft") {
      const auto* items = req.FindList("paragraphs");
      if (!items || !(result_.draft = ReadDraftParagraphs(*items))) return Fail("Invalid draft paragraphs.");
      result_.new_document = true;
      return base::Value(true);
    }
    if (*op == "setStoryText") return SetStoryText(req);
    if (*op == "readParagraphs") return ReadParagraphs(req);
    if (*op == "getPageSetup" || *op == "setPageSetup") return SectionPage(req, *op == "setPageSetup");
    if (*op == "tables") return Tables();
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
    if (*op == "headings") {
      auto level = req.FindInt("level");
      if (!level || *level < 0 || *level > 9) return {};
      base::ListValue ids;
      for (const auto& [i, block] : blocks_)
        if (block.body_paragraph && block.outline < 9 && (!*level || block.outline + 1 == *level))
          ids.Append(static_cast<int>(i));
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
      out.Set("alignment", block.alignment == "both" ? "Justified" : block.DisplayAlignment());
      out.Set("paragraphFormat", DescribeParagraph(block, *default_font_));
      out.Set("version", versions_[*id]);
      return base::Value(std::move(out));
    }
    if (*op != "read" && !block.editable) return Fail("This paragraph is read-only.", IDS_CROFFICE_SCRIPT_READ_ONLY);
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
    if (*op == "insertTable") {
      const auto rows = req.FindInt("rows"), cols = req.FindInt("columns");
      if (!rows || !cols) return {};
      auto cells = model_->TableCells(block, blocks_.size(), *rows, *cols, next_id_ + 1);
      if (cells.empty()) return Fail("Insert a table after an editable body paragraph with valid dimensions.");
      std::vector<size_t> ids;
      for (auto& cell : cells) {
        ids.push_back(next_id_);
        blocks_.emplace(next_id_++, std::move(cell));
      }
      auto& after = inserted_[*id];
      after.insert(after.begin(), ids.begin(), ids.end());
      page_stale_ = true;
      return base::Value(true);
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

  std::map<size_t, Block> blocks_;
  std::unique_ptr<OfficeDocument> model_;
  const size_t initial_styles_ = model_->cell_styles.size();
  WordScriptPage page_;
  std::unique_ptr<gfx::FontList> default_font_;
  bool has_writes_ = false;
  bool page_stale_ = false;
  size_t remaining_growth_ = 16u << 20;
  size_t next_id_;
  const size_t original_count_ = next_id_;
  std::map<size_t, std::vector<size_t>> inserted_;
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
  Session session(std::move(blocks), std::move(model), std::move(page), cursor, std::move(typing), std::move(default_font));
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
  page.can_undo = document.can_undo();
  page.can_redo = document.can_redo();
  if (document.format == "xlsx") {
    model = document.SheetScriptSnapshot();
  } else if (document.format == "pptx") {
    model = std::make_unique<OfficeDocument>();
    model->format = document.format;
    for (size_t i = 0; i < document.blocks.size(); ++i) {
      const auto& block = document.blocks[i];
      if (block.section != page.section || block.slide_fixed || block.shape < 0) continue;
      auto& copy = snapshot[i];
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
      copy.body_paragraph = source.body_paragraph;
      copy.editable = source.editable;
      copy.section = source.section;
      copy.ends_section = source.ends_section;
      copy.source_index = source.source_index;
      copy.table_id = source.table_id;
      copy.inserted_table = source.inserted_table;
      copy.row = source.row;
      copy.column = source.column;
      copy.grid_span = source.grid_span;
      copy.merge_anchor = source.merge_anchor;
    }
    model = std::make_unique<OfficeDocument>();
    model->format = document.format;
    model->word_sections = document.word_sections;
    model->word_stories = document.word_stories;
    model->even_headers = document.even_headers;
    model->default_word_paragraph = document.default_word_paragraph;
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
