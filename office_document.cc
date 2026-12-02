#include "crOffice/office_document.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <numbers>
#include "ui/gfx/text_utils.h"
#include "ui/gfx/font_list.h"
#include "base/strings/string_util.h"
#include <utility>

#include "base/i18n/case_conversion.h"
#include "base/numerics/safe_conversions.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "third_party/icu/source/common/unicode/uchar.h"
#include "third_party/icu/source/common/unicode/utf16.h"
#include "third_party/icu/source/i18n/unicode/unum.h"

namespace croffice {
std::array<SkPoint, 10> SlideGeometry::StarPoints(float width, float height, float adjustment) {
  std::array<SkPoint, 10> points;
  for (size_t i = 0; i < points.size(); ++i) {
    const double angle = (i / 5. - .5) * std::numbers::pi;
    const double radius = i % 2 ? 2 * std::clamp(adjustment, 0.f, .5f) : 1.;
    points[i] = {float(width * (.5 + radius * std::cos(angle) * .525731)),
                 float(height * (.5 + radius * std::sin(angle) * .5) / .904508)};
  }
  return points;
}

namespace {

bool IsTrailSurrogate(char16_t c) {
  return c >= 0xdc00 && c <= 0xdfff;
}

std::u16string BulletNumber(int value, const std::string& type) {
  if (type == "arabicDbPlain") {
    auto number = base::NumberToString16(value);
    for (auto& ch : number) ch = u'０' + (ch - u'0');
    return number;
  }
  if (type == "circleNumDbPlain" && value > 0 && value <= 50) {
    const char16_t digit = value <= 20 ? u'①' + value - 1 :
                           value <= 35 ? u'㉑' + value - 21 : u'㊱' + value - 36;
    return std::u16string(1, digit);
  }
  if (type == "ea1ChsPlain") {
    constexpr std::u16string_view digits = u"零一二三四五六七八九";
    constexpr std::u16string_view units = u" 十百千";
    const auto decimal = base::NumberToString16(value);
    std::u16string result;
    bool zero = false, group = false;
    for (size_t i = 0; i < decimal.size(); ++i) {
      const int n = decimal[i] - u'0';
      const size_t power = decimal.size() - i - 1;
      if (n) {
        if (zero) result += digits[0];
        if (n != 1 || power % 4 != 1 || !result.empty()) result += digits[n];
        if (power % 4) result += units[power % 4];
        group = true;
      }
      zero = !n;
      if (power % 4 == 0 && power && group) {
        result += power == 4 ? u'万' : u'亿';
        group = false;
      }
    }
    return result;
  }
  const std::string_view format = type.starts_with("romanUc") ? "upperRoman" : type.starts_with("romanLc") ? "lowerRoman" :
                      type.starts_with("alphaUc") ? "upperLetter" : type.starts_with("alphaLc") ? "lowerLetter" : "decimal";
  auto number = WordNumber(value, format);
  if (type.ends_with("ParenBoth")) return u"(" + number + u")";
  if (type.ends_with("ParenR")) return number + u")";
  if (type.ends_with("Period")) return number + u".";
  return number;
}

}  // namespace

std::u16string WordNumber(int64_t number, std::string_view format, const std::string& language) {
  if (format == "ordinal") {
    UErrorCode status = U_ZERO_ERROR;
    auto* formatter = unum_open(UNUM_ORDINAL, nullptr, 0, language.empty() ? "en" : language.c_str(), nullptr, &status);
    std::array<UChar, 128> buffer;
    int length = U_SUCCESS(status) ? unum_formatInt64(formatter, number, buffer.data(), buffer.size(), nullptr, &status) : 0;
    unum_close(formatter);
    if (U_SUCCESS(status) && length > 0) return std::u16string(buffer.data(), length);
    const int tens = std::abs(static_cast<int>(number % 100));
    const int unit = tens % 10;
    return base::NumberToString16(number) + (tens >= 11 && tens <= 13 ? u"th" :
        unit == 1 ? u"st" : unit == 2 ? u"nd" : unit == 3 ? u"rd" : u"th");
  }
  if (format == "none") return {};
  constexpr std::u16string_view stems = u"甲乙丙丁戊己庚辛壬癸";
  if (format == "ideographTraditional" && number >= 1 && number <= static_cast<int64_t>(stems.size()))
    return std::u16string(1, stems[number - 1]);
  if ((format == "upperRoman" || format == "lowerRoman") && number > 0 && number < 4000) {
    std::u16string roman;
    for (auto [value, digits] : {std::pair{1000, u"M"}, {900, u"CM"}, {500, u"D"}, {400, u"CD"},
         {100, u"C"}, {90, u"XC"}, {50, u"L"}, {40, u"XL"}, {10, u"X"}, {9, u"IX"},
         {5, u"V"}, {4, u"IV"}, {1, u"I"}}) {
      while (number >= value) { roman += digits; number -= value; }
    }
    if (format == "lowerRoman")
      for (auto& ch : roman) ch += u'a' - u'A';
    return roman;
  }
  if ((format == "upperLetter" || format == "lowerLetter") && number > 0 && number <= 780) {
    return std::u16string((number - 1) / 26 + 1,
                          (format == "upperLetter" ? u'A' : u'a') + (number - 1) % 26);
  }
  auto digits = base::NumberToString16(number);
  if (format == "decimalZero" && number < 10) digits.insert(digits.begin(), u'0');
  return digits;
}

OfficeDocument::OfficeDocument() = default;
OfficeDocument::~OfficeDocument() = default;

std::string_view Run::UnderlineName(Underline value) {
  switch (value) {
    case Underline::kSingle: return "single";
    case Underline::kDouble: return "double";
    case Underline::kWords: return "words";
    case Underline::kNone: return "none";
  }
}

std::optional<Run::Underline> Run::ParseUnderline(std::string_view value) {
  for (auto style : {Underline::kSingle, Underline::kDouble, Underline::kWords, Underline::kNone})
    if (UnderlineName(style) == value) return style;
  return {};
}

bool Run::UsesComplexStyle(int32_t character) const {
  if (complex_script || rtl) return true;
  if (character < 0x590) return false;
  const auto direction = u_charDirection(character);
  return direction == U_RIGHT_TO_LEFT || direction == U_RIGHT_TO_LEFT_ARABIC ||
         direction == U_ARABIC_NUMBER ||
         (character >= 0x590 && character <= 0x8ff);
}

bool CharacterFormat::Apply(Run& run, std::u16string_view text) const {
  bool changed = false;
  if (underline && (run.underline != *underline || run.slide_underline != Run::LinePattern::kSolid)) {
    run.underline = *underline;
    run.slide_underline = Run::LinePattern::kSolid;
    run.heavy_underline = false;
    changed = true;
  }
  if (strike && (run.strike != *strike || run.double_strike)) { run.double_strike = false; run.strike = *strike; changed = true; }
  if (baseline && run.baseline != *baseline) { run.baseline = *baseline; changed = true; }
  if (highlight && run.highlight != *highlight) { run.highlight = *highlight; changed = true; }
  if (rgb && run.rgb != rgb) { run.rgb = rgb; changed = true; }
  if (bold || italic) {
    // DrawingML has one bold/italic attribute for all scripts in a run.
    bool latin = run.drawing_text, complex = run.drawing_text;
    for (int32_t pos = 0; pos < static_cast<int32_t>(text.size()) && !(latin && complex);) {
      UChar32 cp;
      U16_NEXT(text, pos, static_cast<int32_t>(text.size()), cp);
      if (run.UsesComplexStyle(cp)) complex = true;
      else latin = true;
    }
    auto set = [&](std::optional<bool> value, bool& slot) {
      if (value && *value != slot) { slot = *value; changed = true; }
    };
    if (latin) { set(bold, run.bold); set(italic, run.italic); }
    if (complex) { set(bold, run.complex_bold); set(italic, run.complex_italic); }
  }
  if (family && (run.family != *family || run.high_ansi_family != *family ||
                 run.east_asian_family != *family || run.complex_family != *family)) {
    run.family = run.high_ansi_family = run.east_asian_family = run.complex_family = *family;
    changed = true;
  }
  if (half_points && (run.half_points != *half_points || run.complex_half_points != *half_points)) {
    run.half_points = run.complex_half_points = *half_points;
    run.size = (*half_points * 2 + 1) / 3;
    changed = true;
  }
  return changed;
}

std::string ParagraphFormat::WordAlignment(std::string_view display) const {
  if (display == "left") return bidi ? "end" : "start";
  if (display == "right") return bidi ? "start" : "end";
  if (display == "justified" || display == "Justified") return "both";
  return display == "center" ? "center" : "";
}

std::string_view ParagraphFormat::DisplayAlignment() const {
  if (alignment.empty() || alignment == "start" || alignment == "left") return bidi ? "right" : "left";
  if (alignment == "end" || alignment == "right") return bidi ? "left" : "right";
  return alignment == "both" ? "justified" : std::string_view(alignment);
}

std::u16string Block::Text() const {
  std::u16string text;
  for (const auto& run : runs)
    text += run.text;
  return text;
}

const Run& Block::TypingAt(size_t offset) const {
  const Run* last = mark.properties == Run::Properties::kLeaf && !runs.empty() ? &runs.front() : &mark;
  for (const auto& run : runs) {
    if (run.text.empty()) continue;
    last = &run;
    if (offset <= run.text.size()) break;
    offset -= run.text.size();
  }
  return *last;
}

namespace {
struct TextChange { size_t first, old_end, new_end; };

TextChange ChangedText(std::u16string_view old, std::u16string_view text, size_t caret_limit) {
  size_t start = 0;
  const size_t limit = std::min({caret_limit, old.size(), text.size()});
  while (start < limit && old[start] == text[start])
    ++start;
  size_t end = old.size();
  size_t next_end = text.size();
  while (end > start && next_end > start && old[end - 1] == text[next_end - 1]) {
    --end;
    --next_end;
  }
  // An IME or a deletion of surrounding text can edit away from the caret.
  // Keep the original styles on the unchanged text between those positions.
  while (start < end && start < next_end && old[start] == text[start])
    ++start;
  if (start && start < old.size() && IsTrailSurrogate(old[start]))
    --start;
  if (end < old.size() && IsTrailSurrogate(old[end])) {
    ++end;
    ++next_end;
  }

  return {start, end, next_end};
}
}  // namespace

std::vector<Run> Block::RunsWithText(gfx::Range before, gfx::Range after, std::u16string_view text, const CharacterFormat* typing) const {
  const auto old = Text();
  if (old == text) return runs;

  const auto [start, end, next_end] = ChangedText(old, text, std::min(before.GetMin(), after.GetMin()));
  std::vector<Run> next;
  next.reserve(runs.size());
  const auto insertion = text.substr(start, next_end - start);
  size_t offset = 0;
  bool inserted = false;
  for (const auto& source : runs) {
    Run run = source;
    const size_t length = run.text.size();
    size_t left = std::clamp(start, offset, offset + length) - offset;
    size_t right = std::clamp(end, offset, offset + length) - offset;
    // At a boundary, a replacement belongs to the first selected run.
    const bool owner = !inserted && start >= offset &&
        (start < offset + length || (start == old.size() && &source == &runs.back()) ||
         (start == end && start == offset + length && length));
    const bool use_mark = old.empty() && mark.properties != Run::Properties::kLeaf;
    Run added;
    bool style_changed = false;
    if (owner && !insertion.empty() && (typing || use_mark || run.source_break || !run.symbol_font.empty())) {
      added = use_mark ? mark : source;
      style_changed = typing && typing->Apply(added, insertion);
    }
    if (owner && !insertion.empty() && (run.source_break || !run.symbol_font.empty() || style_changed || use_mark)) {
      if (left) {
        next.push_back(source);
        next.back().text.resize(left);
      }
      added.symbol_font.clear();
      added.origin = source.origin;
      added.source_break = added.hard_page_break = added.column_break = false;
      added.text = insertion;
      next.push_back(std::move(added));
      if (right < length) {
        next.push_back(source);
        next.back().text.erase(0, right);
      }
    } else {
      if (right > left) run.source_break = run.hard_page_break = run.column_break = false;
      run.text.replace(left, right - left, owner ? insertion : std::u16string_view());
      next.push_back(std::move(run));
    }
    inserted |= owner;
    offset += length;
  }
  if (!next.empty() && !runs.front().phonetics.empty()) {
    auto& spans = next.front().phonetics;
    std::erase_if(spans, [&](const PhoneticSpan& span) { return span.end > start && span.start < end; });
    for (auto& span : spans) {
      if (span.start >= end) {
        span.start = span.start - end + next_end;
        span.end = span.end - end + next_end;
      }
    }
  }
  return next;
}

void OfficeDocument::Edit(Cursor before, gfx::Range after, std::u16string_view text, const CharacterFormat* typing) {
  auto& block = blocks.at(before.block);
  if (!block.editable) return;
  if (format == "xlsx") {
    if (IsLookupChild(block.section, {block.row, block.column}) || !FitsExcelEntry(text)) return;
    const auto* rule = worksheet_styles[block.section].Validation({block.row, block.column});
    if (rule && rule->alert == CellValidation::Alert::kStop && !AcceptsCellInput(*rule, block, text)) return;
  }
  std::u16string rounded_input;
  std::optional<CellInputType> entered_type;
  const bool sheet_edit = format == "xlsx" && text != CellEntryText(block);
  if (format == "xlsx" && !sheet_edit) return;
  const bool quoted = sheet_edit && text.starts_with(u'\'');
  if (quoted) {
    entered_type = CellInputType::kText;
    text.remove_prefix(1);
    after = gfx::Range(after.start() ? after.start() - 1 : 0, after.end() ? after.end() - 1 : 0);
  } else if (auto percent = sheet_edit ? EnteredPercentage(block, text) : std::nullopt) {
    entered_type = CellInputType::kNumber;
    rounded_input = base::NumberToString16(DisplayPrecision(block.cell_style, *percent));
    text = rounded_input;
    after = gfx::Range(std::min<size_t>(after.start(), text.size()), std::min<size_t>(after.end(), text.size()));
  } else if (sheet_edit && (!full_precision || text.contains(u'/'))) {
    auto input = block.runs.front();
    input.input_type.reset();
    const bool fraction = text.contains(u'/');
    if (fraction || NumericCellInput(block, input)) {
      if (auto value = ParseCellNumber(block.cell_style, base::UTF16ToUTF8(text))) {
        if (fraction) entered_type = CellInputType::kNumber;
        const double rounded = DisplayPrecision(block.cell_style, *value);
        if (rounded != *value) {
          rounded_input = base::NumberToString16(rounded);
          text = rounded_input;
          after = gfx::Range(std::min<size_t>(after.start(), text.size()), std::min<size_t>(after.end(), text.size()));
        }
      }
    }
  }
  auto next = block.RunsWithText(before.selection, after, text, typing);
  if (sheet_edit) {
    next.front().quote_prefix = quoted == cell_styles[block.cell_style].quote_prefix ? std::nullopt : std::optional(quoted);
    if (!quoted && BooleanCellInput(block, text)) entered_type = CellInputType::kBoolean;
    if (!entered_type && HasQuotePrefix(block)) {
      const int id = cell_styles[block.cell_style].number_format;
      auto custom = number_formats.find(id);
      if (!text.empty() && (id == 49 || (custom != number_formats.end() && custom->second == "@")))
        entered_type = CellInputType::kText;
    }
    if (!entered_type && (HasQuotePrefix(block) || (block.boolean_cell && !block.original_formula_value))) {
      if (text.empty()) entered_type = CellInputType::kBlank;
      else if (text.starts_with(u'=')) entered_type = CellInputType::kFormula;
      else entered_type = ParseCellNumber(block.cell_style, base::UTF16ToUTF8(text)) ? CellInputType::kNumber : CellInputType::kText;
    }
    next.front().input_type = entered_type;
  }
  if (format == "xlsx" && !quoted && text.empty() && (block.sheet_value == SheetValue::kText || !block.Text().empty()))
    next.front().cleared_cell = true;
  if (next == block.runs) return;
  auto previous = std::exchange(block.runs, std::move(next));
  Record({before, {before.block, after}, std::move(previous), block.runs});
  if (manual_calculation) {
    if (auto cmd = EnteredFormula(block)) {
      auto key = std::pair(block.source_index, cmd->Formula());
      held_calculations_.erase(key);
      if (auto value = Evaluate(block.section, *cmd))
        held_calculations_.emplace(std::move(key), HeldCalculation{*value, CellValueRevision()});
    }
  }
}

void OfficeDocument::SetAlignment(Cursor cursor, std::string alignment) {
  Block& block = blocks.at(cursor.block);
  if ((format != "docx" && format != "pptx") || !block.editable || block.DisplayAlignment() == alignment) return;
  if (format == "docx") alignment = block.WordAlignment(alignment);
  else if (alignment == "justified") alignment = "both";
  else if (alignment != "left" && alignment != "right" && alignment != "center") return;
  if (alignment.empty()) return;
  Change change{cursor, cursor, {}, {}};
  change.alignment.emplace(block.alignment, alignment);
  block.alignment = std::move(alignment);
  Record(std::move(change));
}

void OfficeDocument::ApplyFormat(Cursor cursor, const CharacterFormat& properties) {
  const gfx::Range range(cursor.selection.GetMin(), cursor.selection.GetMax());
  if (!range.is_empty()) ApplyFormat(cursor, properties, base::span_from_ref(range));
}

void OfficeDocument::ApplyFormat(Cursor cursor, const CharacterFormat& properties,
                                 base::span<const gfx::Range> ranges) {
  Block& block = blocks.at(cursor.block);
  if ((format != "docx" && format != "pptx") || !block.editable || ranges.empty()) return;
  Change change{cursor, cursor, block.runs, {}};
  RewriteRanges(block, ranges, {}, &properties);
  if (change.previous == block.runs) return;
  change.next = block.runs;
  Record(std::move(change));
}

int WordTableCell::TableWidth(int available, int natural_twips, int width, int percent) {
  if (percent) return std::max(1, available * percent / 5000);
  if (width) return width;
  return natural_twips ? std::clamp(base::ClampRound(natural_twips / 15.), 1, available) : available;
}

int WordTableOrigin(int available, int width, int indent, bool rtl, WordTableAlignment alignment) {
  const int free = available - width;
  if (alignment == WordTableAlignment::kCenter) return free / 2;
  if (alignment == WordTableAlignment::kEnd) return rtl ? 0 : free;
  return rtl ? free - indent : indent;
}

gfx::Rect WordTableCell::Bounds(int column_width) const {
  gfx::Rect outer = parent ? parent->Bounds(column_width) : gfx::Rect(column_width, 1);
  const int table = TableWidth(outer.width(), natural_twips, width, percent);
  const int left_edge = base::ClampRound(double(table) * first / total);
  const int right_edge = base::ClampRound(double(table) * last / total);
  const int origin = outer.x() + WordTableOrigin(outer.width(), table, indent, rtl, alignment);
  const int x = origin + (rtl ? table - right_edge + trailing : left_edge + leading);
  return gfx::Rect(x, 0, std::max(1, right_edge - left_edge - leading - trailing), 1);
}

std::u16string_view WordListNumber::ReferenceText(WordReferenceNumber mode, const WordListNumber* source) const {
  if (mode == WordReferenceNumber::kCurrent) return current;
  std::u16string_view text = full;
  if (mode == WordReferenceNumber::kRelative && source && source->list_id == list_id && source->story == story) {
    size_t i = 0;
    while (i + 1 < counters.size() && i < source->counters.size() && source->counters[i] == counters[i]) ++i;
    if (i) text.remove_prefix(std::min(text.size(), offsets[i]));
  }
  return text;
}

void OfficeDocument::NumberParagraphs() {
  // Keep full numbering context for REF/STYLEREF targets and relative sources.
  std::set<size_t> number_context;
  std::set<std::string> paragraph_targets, character_targets;
  auto collect = [&](const Block& block, size_t index) {
    for (const auto& run : block.runs) {
      if (run.caption && run.caption->numbering != WordReferenceNumber::kText) {
        (run.caption->character_style ? character_targets : paragraph_targets).insert(run.caption->target);
        if (run.caption->numbering == WordReferenceNumber::kRelative) number_context.insert(index);
      }
      if (!run.text_reference || run.reference_number == Run::ReferenceNumber::kText) continue;
      if (run.reference_number == Run::ReferenceNumber::kRelative) number_context.insert(index);
      auto bookmark = bookmarks.find(run.field_target);
      if (bookmark != bookmarks.end()) number_context.insert(BookmarkBlock(bookmark->second));
    }
  };
  for (size_t i = 0; i < blocks.size(); ++i) collect(blocks[i], i);
  for (const auto& [part, story] : word_stories) for (const auto& block : story) collect(block, SIZE_MAX);
  std::map<std::pair<int, int>, size_t> last_sections;
  // Endnotes and text boxes have their own list counters.
  std::map<std::pair<int, int>, std::array<std::optional<int64_t>, 9>> counters;
  for (size_t index = 0; index < blocks.size(); ++index) {
    auto& block = blocks[index];
    block.paragraph_number.clear();
    block.list_number.reset();
    auto level = list_levels.find({block.num_id, block.level});
    if (level == list_levels.end()) continue;
    const auto& definition = level->second;
    const auto key = std::pair(block.floating_text ? block.shape : block.endnote_paragraph ? -2 : -1, block.num_id);
    auto& values = counters[key];
    if (definition.restart_after_section) {
      auto [last, inserted] = last_sections.try_emplace(key, block.section);
      if (!inserted && last->second != block.section) {
        values = {};
        last->second = block.section;
      }
    }
    auto& current = values[block.level];
    current = current ? *current + 1 : definition.start;
    for (int i = block.level + 1; i < 9; ++i) {
      auto deeper = list_levels.find({block.num_id, i});
      if (deeper != list_levels.end() && deeper->second.restart == block.level + 1)
        values[i].reset();
    }
    const auto& language = block.list_marker.language.empty() ? block.mark.language : block.list_marker.language;
    auto& marker = block.list_marker.text;
    marker.clear();
    if (definition.format == "none") continue;
    size_t first_number = marker.npos, end_number = 0;
    for (size_t i = 0; i < definition.pattern.size(); ++i) {
      char16_t ch = definition.pattern[i];
      if (ch != u'%' || i + 1 >= definition.pattern.size() ||
          definition.pattern[i + 1] < u'1' || definition.pattern[i + 1] > u'9') {
        marker += ch;
        continue;
      }
      int part = definition.pattern[++i] - u'1';
      auto ref = list_levels.find({block.num_id, part});
      if (part <= block.level && ref != list_levels.end()) {
        if (first_number == marker.npos) first_number = marker.size();
        marker += WordNumber(values[part].value_or(ref->second.start),
                             definition.legal ? "decimal" : ref->second.format, language);
        end_number = marker.size();
      }
    }
    if (first_number == marker.npos) continue;
    block.paragraph_number = marker.substr(first_number, end_number - first_number);
    if (!number_context.contains(index) && !paragraph_targets.contains(block.style) &&
        (character_targets.empty() || std::ranges::none_of(block.runs, [&](const Run& run) {
          return character_targets.contains(run.character_style);
        }))) continue;
    auto number = std::make_shared<WordListNumber>();
    number->list_id = block.num_id;
    number->story = block.floating_text ? block.shape : block.endnote_paragraph ? -2 : -1;
    auto strip_periods = [](std::u16string& text) {
      while (!text.empty() && text.back() == u'.') text.pop_back();
    };
    number->current = marker;
    strip_periods(number->current);
    // Use each level's own format and the delimiters in its level text.
    // The current level may explicitly include one or more ancestor levels.
    for (int depth = 0; depth <= block.level; ++depth) {
      auto def = list_levels.find({block.num_id, depth});
      if (def == list_levels.end()) {
        number->offsets.push_back(number->full.size());
        number->counters.push_back(0);
        continue;
      }
      const auto& pattern = def->second.pattern;
      size_t last = pattern.npos;
      for (size_t j = 0; j + 1 < pattern.size(); ++j) {
        if (pattern[j] != u'%' || pattern[j+1] < u'1' || pattern[j+1] > u'9') continue;
        const int n = pattern[j+1] - u'1';
        if (n > depth) continue;
        auto spec = list_levels.find({block.num_id, n});
        if (spec == list_levels.end()) continue;
        if (last == pattern.npos) {
          if (n < static_cast<int>(number->offsets.size())) number->full.resize(number->offsets[n]);
          else if (!number->full.empty()) number->full += u'.';
        } else number->full.append(pattern, last, j - last);
        number->offsets.resize(n + 1);
        number->offsets[n] = number->full.size();
        if (last == pattern.npos) number->full.append(pattern, 0, j);
        number->full += WordNumber(values[n].value_or(spec->second.start), def->second.legal ? "decimal" : spec->second.format, language);
        last = ++j + 1;
      }
      if (last != pattern.npos) {
        number->full.append(pattern, last, pattern.size() - last);
        strip_periods(number->full);
      }
      number->offsets.resize(depth + 1, number->full.size());
      number->counters.push_back(values[depth].value_or(def->second.start));
    }
    block.list_number = std::move(number);
  }
  RefreshCaptionFields();
}

std::optional<std::u16string> OfficeDocument::StyleReference(const Run& run, size_t first, size_t end,
                                                              size_t first_offset, size_t last_offset, bool header,
                                                              const WordListNumber* source) const {
  auto it = referenced_paragraphs.find(run.caption->target);
  if (it == referenced_paragraphs.end() || it->second.empty()) return {};
  const auto& matches = it->second;
  auto match = std::partition_point(matches.begin(), matches.end(), [&](const StyleSpan& span) {
    return span.block < first || (span.block == first && span.end <= first_offset);
  });
  auto after = std::partition_point(match, matches.end(), [&](const StyleSpan& span) {
    return span.block < end && (span.block + 1 < end || span.begin < last_offset);
  });
  if (match != after) {
    if (header && run.caption->last_on_page) match = std::prev(after);
  } else if (match != matches.begin()) --match;
  if (match == matches.end()) return {};
  const auto& block = blocks[match->block];
  if (run.caption->number_only && block.paragraph_number.empty()) return {};
  if (run.caption_continuation && run.text.empty()) return std::u16string();
  std::u16string value;
  if (run.caption->numbering != WordReferenceNumber::kText) {
    if (!block.list_number) return {};
    value = block.list_number->ReferenceText(run.caption->numbering, source);
  } else if (run.caption->number_only) value = block.paragraph_number;
  else {
    value = block.Text();
    if (run.caption->character_style) value = value.substr(match->begin, match->end - match->begin);
  }
  auto boundary = [&](size_t offset) {
    offset = std::min(offset, value.size());
    if (offset && offset < value.size() && U16_IS_LEAD(value[offset - 1]) && U16_IS_TRAIL(value[offset])) --offset;
    return offset;
  };
  const size_t begin = boundary(run.reference_offset);
  const size_t end_offset = run.reference_offset + run.text.size();
  return value.substr(begin, end_offset == run.caption->cached_length ? value.npos : boundary(end_offset) - begin);
}

void OfficeDocument::RefreshCaptionFields() {
  referenced_paragraphs.clear();
  bool uses_character_styles = false;
  auto collect = [&](const Block& block) {
    for (const auto& run : block.runs)
      if (run.caption && run.caption->style_ref) {
        uses_character_styles |= run.caption->character_style;
        referenced_paragraphs.try_emplace(run.caption->target);
      }
  };
  for (const auto& [part, story] : word_stories)
    for (const auto& block : story) collect(block);
  for (const auto& block : blocks) collect(block);
  if (!referenced_paragraphs.empty()) {
    for (size_t i = 0; i < blocks.size(); ++i) {
      const auto& block = blocks[i];
      if (block.floating_text || block.endnote_paragraph) continue;
      if (auto it = referenced_paragraphs.find(block.style); it != referenced_paragraphs.end())
        it->second.push_back({i, 0, SIZE_MAX});
      if (!uses_character_styles) continue;
      size_t offset = 0;
      for (const auto& item : block.runs) {
        auto found = referenced_paragraphs.find(item.character_style);
        if (!item.text.empty() && !item.character_style.empty() && found != referenced_paragraphs.end()) {
          auto& spans = found->second;
          if (!spans.empty() && spans.back().block == i && spans.back().end == offset) spans.back().end += item.text.size();
          else spans.push_back({i, offset, offset + item.text.size()});
        }
        offset += item.text.size();
      }
    }
  }
  struct Sequence { int64_t value = 0; size_t last = 0; };
  std::map<std::pair<int, std::string>, Sequence> sequences;
  std::array<size_t, 9> headings{};
  for (size_t i = 0; i < blocks.size(); ++i) {
    auto& block = blocks[i];
    const bool body = !block.floating_text && !block.endnote_paragraph;
    if (body && block.heading_style && block.outline < 9)
      std::fill(headings.begin() + block.outline, headings.end(), i + 1);
    size_t position = 0;
    for (auto& run : block.runs) {
      const size_t field_position = position;
      position += run.text.size();
      if (!run.caption) continue;
      const auto& field = *run.caption;
      std::optional<std::u16string> value;
      if (field.style_ref) {
        if (!field.locked && body) {
          value = field.character_style ? StyleReference(run, i, i + 1, field_position, field_position, false, block.list_number.get()) :
                                          StyleReference(run, i, i + 1, 0, SIZE_MAX, false, block.list_number.get());
        }
      } else if (run.caption_continuation) {
        value = std::u16string();
      } else {
        auto& seq = sequences[{body ? -1 : block.floating_text ? block.shape : -2, field.target}];
        if (body && field.heading && headings[field.heading - 1] > seq.last) seq.value = 0;
        seq.last = i + 1;
        if (field.reset) seq.value = *field.reset;
        else if (!field.repeat) ++seq.value;
        value = field.hide ? std::u16string() : WordNumber(seq.value, field.format);
      }
      if (field.locked) continue;
      run.sequence_result = value.value_or(run.text);
      // This is derived display data. Source run comparisons still track user edits.
      if (run.origin < block.original.size() && block.original[run.origin].caption == run.caption)
        block.original[run.origin].sequence_result = run.sequence_result;
    }
  }
}

void OfficeDocument::NumberSlideParagraphs() {
  struct Counter { std::string scheme; int value = 0; };
  std::array<Counter, 9> numbers;
  size_t body = SIZE_MAX;
  for (auto& block : blocks) {
    if (body != block.slide_body) { numbers = {}; body = block.slide_body; }
    for (size_t i = block.level + 1; i < numbers.size(); ++i) numbers[i] = {};
    auto& counter = numbers[block.level];
    if (block.slide_numbering.empty()) { counter = {}; continue; }
    if (block.slide_restart || counter.scheme != block.slide_numbering)
      counter = {block.slide_numbering, block.slide_start};
    else ++counter.value;
    block.list_marker.text = BulletNumber(counter.value, counter.scheme);
  }
}

void OfficeDocument::ReplaceParagraphs(size_t first, size_t count, const std::vector<Block>& paragraphs) {
  auto at = blocks.erase(blocks.begin() + first, blocks.begin() + first + count);
  blocks.insert(at, paragraphs.begin(), paragraphs.end());
  if (format == "docx") NumberParagraphs();
  if (format == "pptx") NumberSlideParagraphs();
}

Cursor OfficeDocument::Split(Cursor cursor, std::u16string_view pasted, const CharacterFormat* typing) {
  const size_t boundaries = pasted.empty() ? 1 : std::ranges::count(pasted, u'\n');
  if (!boundaries || boundaries > kMaxDocumentBlocks - blocks.size()) return cursor;
  const auto& source = blocks.at(cursor.block);
  if ((format != "docx" && format != "pptx") || !source.editable) return cursor;
  Block left = source, right = source;
  left.ends_section = false;
  left.runs.clear();
  right.runs.clear();
  right.original.clear();
  right.slide_restart = false;
  const auto begin = cursor.selection.GetMin(), end = cursor.selection.GetMax();
  size_t offset = 0;
  for (const auto& run : source.runs) {
    size_t left_end = std::clamp(begin, offset, offset + run.text.size()) - offset;
    size_t right_start = std::clamp(end, offset, offset + run.text.size()) - offset;
    if (left_end || offset < end || (offset == 0 && left.runs.empty())) {
      left.runs.push_back(run);
      left.runs.back().text.resize(left_end);
    }
    if (right_start < run.text.size() || (run.text.empty() && offset >= end)) {
      right.runs.push_back(run);
      right.runs.back().text.erase(0, right_start);
    }
    offset += run.text.size();
  }
  if (right.runs.empty()) {
    right.runs.push_back(format == "pptx" ? source.TypingAt(end) : source.mark);
    right.runs.back().text.clear();
    right.runs.back().origin = source.runs.back().origin;
  }
  if (end == offset && source.style != source.next_style) {
    auto next = paragraph_styles.find(source.next_style);
    if (next != paragraph_styles.end()) {
      static_cast<ParagraphFormat&>(right) = next->second;
      right.paragraph_patch.clear();
      right.original_alignment = right.alignment;
      for (auto& run : right.runs) {
        const size_t origin = run.origin;
        run = right.mark;
        run.origin = origin;
      }
    }
  }
  Change change{cursor, {cursor.block + 1, gfx::Range(0)}, {}, {}};
  change.first_block = cursor.block;
  change.old_paragraphs = {source};
  if (pasted.empty()) {
    change.new_paragraphs = {std::move(left), std::move(right)};
  } else {
    // The clipboard's line separators denote paragraph boundaries. Keep the
    // whole paste as one change, including any overwritten selection.
    size_t newline = pasted.find(u'\n');
    auto append = [&](Block& paragraph, std::u16string_view value, size_t at) {
      if (value.empty()) return;
      auto text = paragraph.Text();
      text.insert(at, value);
      paragraph.runs = paragraph.RunsWithText(gfx::Range(at), gfx::Range(at + value.size()), text, typing);
    };
    append(left, pasted.substr(0, newline), begin);
    change.new_paragraphs.push_back(std::move(left));
    pasted.remove_prefix(newline + 1);
    auto tail = std::exchange(right.runs, {});
    while ((newline = pasted.find(u'\n')) != pasted.npos) {
      Block middle = right;
      middle.ends_section = false;
      middle.runs.push_back(right.mark);
      middle.runs.front().origin = tail.front().origin;
      append(middle, pasted.substr(0, newline), 0);
      change.new_paragraphs.push_back(std::move(middle));
      pasted.remove_prefix(newline + 1);
    }
    right.runs = std::move(tail);
    append(right, pasted, 0);
    change.after = {cursor.block + change.new_paragraphs.size(), gfx::Range(pasted.size())};
    change.new_paragraphs.push_back(std::move(right));
  }
  const Cursor after = change.after;
  ReplaceParagraphs(cursor.block, 1, change.new_paragraphs);
  Record(std::move(change));
  return after;
}

bool Block::SameParagraphSource(const Block& other) const {
  return source_index == other.source_index && inserted_table == other.inserted_table &&
         row == other.row && column == other.column;
}

namespace {
bool TableFits(const Block& anchor, size_t block_count, size_t sections, int rows, int columns) {
  return anchor.editable && anchor.body_paragraph && rows > 0 && columns > 0 && columns <= 63 &&
      block_count < kMaxDocumentBlocks && size_t(rows) <= (kMaxDocumentBlocks - block_count) / columns &&
      anchor.section + anchor.ends_section < sections;
}
}  // namespace

bool OfficeDocument::CanInsertTable(size_t index, int rows, int columns) const {
  return format == "docx" && index < blocks.size() && TableFits(blocks[index], blocks.size(), word_sections.size(), rows, columns);
}

Cursor OfficeDocument::InsertTable(Cursor cursor, int rows, int columns) {
  if (cursor.block >= blocks.size()) return cursor;
  const auto& anchor = blocks[cursor.block];
  Change change{cursor, {cursor.block + 1, gfx::Range(0)}, {}, {}};
  change.first_block = cursor.block + 1;
  change.new_paragraphs = TableCells(anchor, blocks.size(), rows, columns, next_table_id_ + 1);
  if (change.new_paragraphs.empty()) return cursor;
  ++next_table_id_;
  const Cursor after = change.after;
  ReplaceParagraphs(change.first_block, 0, change.new_paragraphs);
  Record(std::move(change));
  return after;
}

std::vector<Block> OfficeDocument::TableCells(const Block& anchor, size_t block_count, int rows, int columns, uint64_t id) const {
  if (format != "docx" || !TableFits(anchor, block_count, word_sections.size(), rows, columns)) return {};
  std::vector<Block> cells;
  cells.reserve(static_cast<size_t>(rows) * columns);
  for (int row = 0; row < rows; ++row) {
    for (int col = 0; col < columns; ++col) {
      auto& cell = cells.emplace_back();
      static_cast<ParagraphFormat&>(cell) = default_word_paragraph;
      cell.source_index = anchor.source_index;
      cell.section = anchor.section + (anchor.ends_section ? 1 : 0);
      cell.inserted_table = id;
      cell.row = row;
      cell.column = col;
      const auto& section = word_sections[cell.section];
      cell.word_grid = section.GridFor(true);
      cell.table_width = section.paper_width - section.margin_left - section.margin_right;
      cell.grid_start = col;
      cell.grid_end = col + 1;
      cell.grid_total = columns;
      cell.cell_edges.fill({CellBorder::kSingle, 6, 0x808080});
      cell.cell_margins = gfx::Insets::VH(2, 4);
      cell.original_alignment = cell.alignment;
      cell.runs.push_back(cell.mark);
    }
  }
  return cells;
}

Cursor OfficeDocument::Join(Cursor cursor, size_t right) {
  if ((format != "docx" && format != "pptx") || !right || right >= blocks.size() || !blocks[right - 1].editable ||
      !blocks[right].editable || !blocks[right - 1].SameParagraphSource(blocks[right])) return cursor;
  const auto& left = blocks[right - 1];
  Cursor after{right - 1, gfx::Range(left.Text().size())};
  Change change{cursor, after, {}, {}};
  change.first_block = right - 1;
  change.old_paragraphs = {left, blocks[right]};
  Block joined = left;
  joined.ends_section = blocks[right].ends_section;
  for (const auto& run : blocks[right].runs) {
    joined.runs.push_back(run);
    if (left.style == blocks[right].style || run.properties != Run::Properties::kParagraphStyle) continue;
    // Text whose only format came from the removed paragraph style now
    // inherits the surviving style. Keep the direct bold/italic overrides.
    const Run& inherited = paragraph_styles.at(left.style).mark;
    Run& merged = joined.runs.back();
    merged = inherited;
    merged.text = run.text;
    merged.origin = run.origin;
    const auto& old_mark = blocks[right].mark;
    if (run.family != old_mark.family || run.high_ansi_family != old_mark.high_ansi_family ||
        run.complex_family != old_mark.complex_family || run.east_asian_family != old_mark.east_asian_family) {
      merged.family = run.family;
      merged.high_ansi_family = run.high_ansi_family;
      merged.east_asian_family = run.east_asian_family;
      merged.complex_family = run.complex_family;
    }
    if (run.half_points != old_mark.half_points || run.complex_half_points != old_mark.complex_half_points) {
      merged.half_points = run.half_points;
      merged.complex_half_points = run.complex_half_points;
      merged.size = run.size;
    }
    if (run.bold != old_mark.bold) merged.bold = run.bold;
    if (run.italic != old_mark.italic) merged.italic = run.italic;
    if (run.complex_bold != old_mark.complex_bold) merged.complex_bold = run.complex_bold;
    if (run.complex_italic != old_mark.complex_italic) merged.complex_italic = run.complex_italic;
  }
  change.new_paragraphs.push_back(std::move(joined));
  ReplaceParagraphs(right - 1, 2, change.new_paragraphs);
  Record(std::move(change));
  return after;
}

bool OfficeDocument::StructuralHistory(bool redo) const {
  if (redo ? !can_redo() : !can_undo()) return false;
  const auto& change = history_[redo ? position_ : position_ - 1];
  return change.story_part.empty() && (!change.previous_auto_widths.empty() || change.resized_track || change.sheet_structure || !change.script_cells.empty() || !change.inserted.empty() || !change.new_paragraphs.empty());
}

std::string OfficeDocument::StoryHistory(bool redo) const {
  if (redo ? !can_redo() : !can_undo()) return {};
  return history_[redo ? position_ : position_ - 1].story_part;
}

void OfficeDocument::RewriteRanges(Block& block, base::span<const gfx::Range> matches,
                                   std::u16string_view replacement, const CharacterFormat* format) {
  if (matches.empty()) return;
  // Each source leaf retains at least one run, even after deleting all of its
  // text. The writer uses those origins to preserve surrounding XML.
  auto match = matches.begin();
  size_t offset = 0;
  size_t tab = 0;
  std::vector<Run> result;
  for (size_t i = 0; i < block.runs.size(); ++i) {
    while (tab < block.position_tabs.size() && block.position_tabs[tab].before_run == i)
      block.position_tabs[tab++].before_run = result.size();
    const auto& source = block.runs[i];
    const size_t end = offset + source.text.size();
    const bool last = i + 1 == block.runs.size();
    if (match == matches.end() || (match->start() >= end && !last)) {
      result.push_back(source);
      offset = end;
      continue;
    }
    auto text = std::u16string_view(source.text);
    Run plain = source;
    plain.text.clear();
    const size_t first = result.size();
    bool formatted = false;
    auto append = [&](std::u16string_view part, bool apply) {
      if (part.empty()) return;
      if (!format && !source.source_break && source.symbol_font.empty() && result.size() > first) {
        result.back().text += part;
      } else {
        auto& run = result.emplace_back(plain);
        run.text = part;
        if (apply && format) formatted |= format->Apply(run, part);
        if (apply && !format) {
          run.symbol_font.clear();
          run.source_break = run.hard_page_break = run.column_break = false;
        }
      }
    };
    size_t pos = offset;
    while (match != matches.end() && (match->start() < end || (last && match->start() == end))) {
      const size_t begin = std::max<size_t>(pos, match->start());
      append(text.substr(pos - offset, begin - pos), false);
      pos = std::min<size_t>(end, match->end());
      if (format) append(text.substr(begin - offset, pos - begin), true);
      else if (match->start() >= offset) append(replacement, true);
      if (match->end() > end) break;
      ++match;
    }
    append(text.substr(pos - offset), false);
    if (format && !formatted) {
      result.resize(first);
      result.push_back(source);
    } else if (first == result.size()) result.push_back(std::move(plain));
    offset = end;
  }
  while (tab < block.position_tabs.size()) block.position_tabs[tab++].before_run = result.size();
  block.runs = std::move(result);
}

gfx::Range OfficeDocument::ReplaceText(Cursor cursor, base::span<const gfx::Range> matches,
                                       std::u16string_view replacement, const CharacterFormat* typing) {
  auto& block = blocks.at(cursor.block);
  if (!block.editable || matches.empty()) return cursor.selection;
  size_t removed = 0;
  for (const auto& match : matches) removed += match.length();
  gfx::Range caret(matches.back().end() - removed + replacement.size() * matches.size());
  Change change{cursor, {cursor.block, caret}, block.runs, {}};
  if (matches.size() == 1) {
    auto text = block.Text();
    const auto range = matches.front();
    text.replace(range.start(), range.length(), replacement);
    block.runs = block.RunsWithText(range, caret, text, typing);
  } else {
    RewriteRanges(block, matches, replacement, nullptr);
  }
  if (change.previous != block.runs) {
    change.next = block.runs;
    Record(std::move(change));
  }
  return caret;
}

Block OfficeDocument::EmptyStoryParagraph() const {
  Block block;
  static_cast<ParagraphFormat&>(block) = default_word_paragraph;
  block.mark.properties = Run::Properties::kMark;
  block.runs.push_back(block.mark);
  block.editable = !block.mark.hidden;
  block.original = block.runs;
  block.original_alignment = block.alignment;
  return block;
}

void OfficeDocument::BindStory(const std::string& part, const StorySetup& setup, bool create) {
  auto& section = word_sections.at(setup.section);
  auto& target = setup.header ? section.headers : section.footers;
  auto bind = [](auto& refs, const std::string& kind, const std::string& name) {
    if (name.empty()) refs.erase(kind);
    else refs[kind] = name;
  };
  bind(target, setup.kind, create ? part : setup.previous);
  if (setup.enable_first) {
    section.title_page = create;
    bind(setup.header ? section.footers : section.headers, "first",
         create ? setup.companion : setup.previous_companion);
  }
  if (create) {
    new_stories_[part] = setup;
    if (!setup.source.empty()) word_stories[part] = word_stories.at(setup.source);
    else word_stories[part] = {EmptyStoryParagraph()};
  } else {
    new_stories_.erase(part);
    word_stories.erase(part);
  }
}

void OfficeDocument::CommitStory(const std::string& part, const std::optional<StorySetup>& setup,
                                 std::vector<Block> changed) {
  if (changed.empty()) return;
  Change change{};
  change.story_part = part;
  change.setup = setup;
  if (setup) BindStory(part, *setup, true);
  auto& story = word_stories.at(part);
  for (const auto& next : changed) {
    auto& block = story.at(next.source_index);
    change.old_paragraphs.push_back(std::move(block));
    block = next;
  }
  change.new_paragraphs = std::move(changed);
  Record(std::move(change));
}

size_t OfficeDocument::BookmarkBlock(const Bookmark& bookmark) const {
  auto it = std::ranges::lower_bound(blocks, bookmark.block, {}, &Block::source_index);
  for (auto next = it; next != blocks.end() && next->source_index == bookmark.block; ++next) {
    if (next->inserted_table) continue;
    it = next;
    if (it->runs.back().origin >= bookmark.first_run) break;
  }
  if (it != blocks.end() && it->merge_anchor)
    it = std::ranges::lower_bound(blocks, *it->merge_anchor, {}, &Block::source_index);
  return it - blocks.begin();
}

std::optional<std::u16string> OfficeDocument::BookmarkText(const std::string& name) const {
  auto start = bookmarks.find(name), end = bookmark_ends.find(name);
  if (start == bookmarks.end() || end == bookmark_ends.end()) return {};
  const size_t first = BookmarkBlock(start->second), last = BookmarkBlock(end->second);
  if (first > last || first >= blocks.size()) return {};
  std::u16string text;
  for (size_t i = first; i <= last && i < blocks.size(); ++i) {
    if (blocks[i].floating_text != blocks[first].floating_text ||
        (blocks[i].floating_text && blocks[i].shape != blocks[first].shape) ||
        blocks[i].endnote_paragraph != blocks[first].endnote_paragraph) continue;
    if (i != first) text += u'\n';
    for (const auto& run : blocks[i].runs) {
      if (i == first && run.origin < start->second.first_run) continue;
      if (i == last && run.origin >= end->second.first_run) break;
      text += run.sequence_result ? *run.sequence_result : run.text;
    }
  }
  return text;
}

void OfficeDocument::ApplyParagraphPatch(Block& updated, const ParagraphPatch& patch) {
  using P = ParagraphProperty;
  for (const auto& [key, value] : patch) {
    const int pixels = (value + (value >= 0 ? 7 : -7)) / 15;
    switch (key) {
      case P::kBefore:
        updated.before_lines = 0;
        updated.auto_before = false;
        updated.space_before = pixels;
        break;
      case P::kAfter:
        updated.after_lines = 0;
        updated.auto_after = false;
        updated.space_after = pixels;
        break;
      case P::kLeft:
      case P::kRight:
      case P::kLeftChars:
      case P::kRightChars: {
        const bool right = key == P::kRight || key == P::kRightChars;
        auto& side = updated.word_side_indents[updated.bidi][right];
        if (key == P::kLeft || key == P::kRight) {
          updated.paragraph_patch.erase(right ? P::kRightChars : P::kLeftChars);
          side.chars.reset();
          side.pixels = pixels;
          (right ? updated.right_indent : updated.left_indent) = pixels;
        } else if (value) side.chars = value;
        else side.chars.reset();
        break;
      }
      case P::kFirstTwips:
        updated.paragraph_patch.erase(P::kFirstChars);
        updated.first_indent_chars.reset();
        updated.first_indent = pixels;
        break;
      case P::kFirstChars:
        updated.paragraph_patch.erase(P::kFirstTwips);
        updated.first_indent_chars = value;
        updated.first_indent = 0;
        break;
      case P::kMultiple:
      case P::kExact:
        updated.paragraph_patch.erase(key == P::kExact ? P::kMultiple : P::kExact);
        updated.line_rule = key == P::kExact ? ParagraphFormat::LineRule::kExact : ParagraphFormat::LineRule::kAuto;
        updated.line = value;
        break;
      case P::kContextualSpacing: updated.contextual_spacing = value; break;
      case P::kPageBreak: updated.page_break = value; break;
      case P::kKeepNext: updated.keep_next = value; break;
    }
    updated.paragraph_patch[key] = value;
  }
}

void OfficeDocument::FormatParagraph(Cursor cursor, const ParagraphPatch& patch) {
  const auto& source = blocks.at(cursor.block);
  if (format != "docx" || !source.editable || patch.empty()) return;
  Block updated = source;
  ApplyParagraphPatch(updated, patch);
  if (source.paragraph_patch == updated.paragraph_patch) return;
  Change change{cursor, cursor, {}, {}};
  change.first_block = cursor.block;
  change.old_paragraphs = {source};
  change.new_paragraphs = {updated};
  blocks[cursor.block] = std::move(updated);
  Record(std::move(change));
}

std::optional<PageGeometry> PageSetup::Resolve(PageGeometry page) const {
  if (paper) {
    page.width = *paper == Paper::kA4 ? 11906 : 12240;
    page.height = *paper == Paper::kA4 ? 16838 : 15840;
  }
  if (landscape) page.landscape = *landscape;
  if ((paper || landscape) && (page.width > page.height) != page.landscape)
    std::swap(page.width, page.height);
  if (left) page.left = *left;
  if (right) page.right = *right;
  if (top) page.top = *top;
  if (bottom) page.bottom = *bottom;
  if (header) page.header = *header;
  if (footer) page.footer = *footer;
  if (page.left + page.right >= page.width || std::abs(page.top) + std::abs(page.bottom) >= page.height ||
      page.header >= page.height || page.footer >= page.height) return {};
  return page;
}

gfx::Vector2d WordShapeAnchor::Offset(const WordSection& page, gfx::Rect paragraph, int64_t number, bool table_cell) const {
  if (table_cell && layout_in_cell) {
    auto align = [number](const std::string& value, int space) {
      if (value == "center") return space / 2;
      if (value == "right" || value == "bottom" || (value == "outside" && number % 2) ||
          (value == "inside" && !(number % 2))) return space;
      return 0;
    };
    return {paragraph.x() + align(cell_x_align, paragraph.width() - cell_drawing.width()),
            paragraph.y() + align(cell_y_align, paragraph.height() - cell_drawing.height())};
  }
  int x = 0, y = 0;
  if (horizontal == Origin::kMargin) x = page.LeftMargin(number);
  if (horizontal == Origin::kColumn) {
    const int mirror = page.LeftMargin(number) - page.margin_left;
    int nearest = INT_MAX;
    for (int i = 0; i < page.ColumnCount(); ++i) {
      auto bounds = page.ColumnBounds(i);
      bounds.Offset(mirror, 0);
      int distance = std::max({0, bounds.x() - paragraph.x(), paragraph.x() - bounds.right()});
      if (distance < nearest) { x = bounds.x(); nearest = distance; }
    }
  }
  if (vertical == Origin::kMargin) y = page.margin_top;
  if (vertical == Origin::kParagraph) y = paragraph.y();
  const int top = relative_to_margin ? page.margin_top : 0;
  const int bottom = relative_to_margin ? page.margin_bottom : 0;
  return {center_x ? page.paper_width / 2 : x, center_y ? (page.paper_height + top - bottom) / 2 : y};
}

gfx::Rect WordSection::ColumnBounds(int index) const {
  const int count = ColumnCount();
  index = std::clamp(index, 0, count - 1);
  if (rtl_columns) index = count - 1 - index;
  const int available = std::max(1, paper_width - margin_left - margin_right);
  if (columns.empty()) {
    int gap = count <= 1 ? 0 : std::min(column_gap, std::max(0, (available - count) / (count - 1)));
    int remaining = std::max(count, available - gap * (count - 1));
    int left = remaining * index / count;
    int right = remaining * (index + 1) / count;
    return {margin_left + left + gap * index, margin_top, right - left, paper_height - margin_top - margin_bottom};
  }
  int x = 0;
  for (int i = 0; i < index; ++i) x += columns[i].width + columns[i].space;
  return {margin_left + x, margin_top, columns[index].width, paper_height - margin_top - margin_bottom};
}

void WordSection::SetGeometry(PageGeometry page) {
  geometry = page;
  auto pixels = [](int twips) { return (std::max(0, twips) + 7) / 15; };
  paper_width = std::clamp(pixels(page.width), 128, 3200);
  paper_height = std::clamp(pixels(page.height), 128, 4800);
  margin_left = std::min(pixels(page.left + (!gutter_top && !gutter_right ? gutter_twips : 0)), paper_width - 1);
  margin_right = std::min(pixels(page.right + (!gutter_top && gutter_right ? gutter_twips : 0)), paper_width - 1);
  margin_top = std::min(pixels(std::abs(page.top) + (gutter_top ? gutter_twips : 0)), paper_height - 1);
  margin_bottom = std::min(pixels(std::abs(page.bottom)), paper_height - 1);
  header_distance = std::min(pixels(page.header), paper_height);
  footer_distance = std::min(pixels(page.footer), paper_height);
}

bool OfficeDocument::CanSetPage(size_t section, const PageSetup& setup) const {
  if (section >= word_sections.size()) return false;
  auto can_apply = [&](const WordSection& item) {
    const auto page = setup.Resolve(item.geometry);
    return item.setup_editable && page && (item.gutter_top ?
        std::abs(page->top) + std::abs(page->bottom) + item.gutter_twips < page->height :
        page->left + page->right + item.gutter_twips < page->width);
  };
  return setup.entire_document ? std::ranges::all_of(word_sections, can_apply) : can_apply(word_sections[section]);
}

void OfficeDocument::SetPage(size_t section, const PageSetup& setup) {
  if (!CanSetPage(section, setup)) return;
  Change change{{0, gfx::Range(0)}, {0, gfx::Range(0)}, {}, {}};
  size_t first = setup.entire_document ? 0 : section;
  size_t end = setup.entire_document ? word_sections.size() : section + 1;
  for (size_t i = first; i < end; ++i) {
    auto& item = word_sections[i];
    const auto next = *setup.Resolve(item.geometry);
    if (next == item.geometry) continue;
    change.pages[i] = {item.geometry, next};
    item.SetGeometry(next);
  }
  if (change.pages.empty()) return;
  paper_width = std::ranges::max_element(word_sections, {}, &WordSection::paper_width)->paper_width;
  Record(std::move(change));
}

bool OfficeDocument::PageHistory(bool redo) const {
  if (redo ? !can_redo() : !can_undo()) return false;
  return !history_[redo ? position_ : position_ - 1].pages.empty();
}

void OfficeDocument::ScriptParagraph::Swap(Block& block) {
  runs.swap(block.runs);
  std::swap(format, static_cast<ParagraphFormat&>(block));
  patch.swap(block.paragraph_patch);
  tabs.swap(block.position_tabs);
}

bool OfficeDocument::CommitScriptEdits(Cursor before, Cursor after, std::map<size_t, Block> paragraphs, ScriptWordEdits edits) {
  if (format != "docx" || before.block >= blocks.size() || after.block != before.block) return false;
  Change change{before, after, {}, {}};
  auto same = [](const Block& old, const Block& updated) {
    return old.runs == updated.runs && old.alignment == updated.alignment &&
           old.position_tabs == updated.position_tabs && old.paragraph_patch == updated.paragraph_patch;
  };
  auto& stories = edits.stories;
  std::erase_if(stories.parts, [&](const auto& entry) {
    auto it = word_stories.find(entry.first);
    return it != word_stories.end() && std::ranges::equal(it->second, entry.second, same);
  });
  change.script_stories = std::move(stories);
  for (auto& [index, updated] : paragraphs) {
    if (index >= blocks.size() || !blocks[index].editable) return false;
    if (!same(blocks[index], updated))
      change.script.emplace(index, ScriptParagraph{std::move(updated.runs), std::move(static_cast<ParagraphFormat&>(updated)),
                                                  std::move(updated.paragraph_patch),
                                                  std::move(updated.position_tabs)});
  }
  for (const auto& [section, page] : edits.pages) {
    if (section >= word_sections.size() || !word_sections[section].setup_editable) return false;
    if (page != word_sections[section].geometry) change.pages[section] = {word_sections[section].geometry, page};
  }
  change.inserted = std::move(edits.inserted);
  for (auto& [anchor, cells] : change.inserted) {
    if (anchor >= blocks.size() || !blocks[anchor].body_paragraph || !blocks[anchor].editable) return false;
    uint64_t previous = 0;
    for (auto& cell : cells) {
      if (previous != cell.inserted_table) {
        previous = cell.inserted_table;
        ++next_table_id_;
      }
      cell.inserted_table = next_table_id_;
    }
    if (anchor < before.block) change.after.block += cells.size();
  }
  if (change.IsScript() || !change.pages.empty()) {
    SwapScript(change, true);
    Record(std::move(change));
  }
  return true;
}

bool OfficeDocument::ScriptHistory(bool redo) const {
  if (redo ? !can_redo() : !can_undo()) return false;
  return history_[redo ? position_ : position_ - 1].IsScript();
}

void OfficeDocument::SwapScript(Change& edit, bool forward) {
  if (!forward) {
    for (const auto& [anchor, cells] : edit.inserted)
      blocks.erase(blocks.begin() + anchor + 1, blocks.begin() + anchor + 1 + cells.size());
  }
  for (const auto& [section, page] : edit.pages)
    word_sections[section].SetGeometry(forward ? page.second : page.first);
  if (!edit.pages.empty())
    paper_width = std::ranges::max_element(word_sections, {}, &WordSection::paper_width)->paper_width;
  auto& stories = edit.script_stories;
  if (stories.enable_even_headers) even_headers = forward;
  if (forward)
    for (const auto& [part, setup] : stories.bindings) BindStory(part, setup, true);
  for (auto& [part, paragraphs] : stories.parts) paragraphs.swap(word_stories.at(part));
  for (auto& [index, state] : edit.script) state.Swap(blocks[index]);
  if (forward) {
    for (auto it = edit.inserted.rbegin(); it != edit.inserted.rend(); ++it)
      blocks.insert(blocks.begin() + it->first + 1, it->second.begin(), it->second.end());
  }
  if (!edit.inserted.empty()) NumberParagraphs();
  if (!forward)
    for (auto it = stories.bindings.rbegin(); it != stories.bindings.rend(); ++it)
      BindStory(it->first, it->second, false);
}

SheetRowGeometry::SheetRowGeometry() : spans_{{1, 0, 20, 15., false}} {}
SheetRowGeometry::SheetRowGeometry(const SheetRowGeometry&) = default;
SheetRowGeometry& SheetRowGeometry::operator=(const SheetRowGeometry&) = default;
SheetRowGeometry::SheetRowGeometry(SheetRowGeometry&&) noexcept = default;
SheetRowGeometry& SheetRowGeometry::operator=(SheetRowGeometry&&) noexcept = default;
SheetRowGeometry::~SheetRowGeometry() = default;

void SheetRowGeometry::AppendSpan(int first, double points, bool hidden) {
  if (spans_.back().Matches(points, hidden)) return;
  const int top = spans_.back().Offset(first);
  Span span{first, top, hidden ? 0 : base::ClampRound(points * 4 / 3), points, hidden};
  if (first == spans_.back().first) spans_.back() = span;
  else spans_.push_back(span);
}

size_t SheetRowGeometry::SpanAt(int row) const {
  return std::ranges::upper_bound(spans_, row, {}, &Span::first) - spans_.begin() - 1;
}

int SheetRowGeometry::Offset(int row) const {
  return spans_[SpanAt(row)].Offset(row);
}

int SheetRowGeometry::RowAtOffset(int y) const {
  if (y < 0) return 1;
  // Hidden spans share a top with the next visible span. upper_bound selects
  // that visible span, or the trailing hidden span at the end of the sheet.
  const auto& span = *std::prev(std::ranges::upper_bound(spans_, y, {}, &Span::top));
  if (!span.pixels) return kLastRow + 1;
  return span.first + std::min(kLastRow + 1 - span.first, (y - span.top) / span.pixels);
}

bool SheetRowGeometry::Hidden(int row) const {
  return spans_[SpanAt(row)].hidden;
}

void SheetRowGeometry::VisitVisibleRows(int top, int bottom, base::FunctionRef<void(int, int, int)> visit) const {
  if (bottom <= std::max(0, top)) return;
  int row = RowAtOffset(std::max(0, top));
  for (size_t i = SpanAt(row); i < spans_.size() && spans_[i].top < bottom; ++i) {
    const auto& span = spans_[i];
    const int end = i + 1 < spans_.size() ? spans_[i + 1].first : kLastRow + 1;
    if (span.pixels) {
      for (int y = span.Offset(row); row < end && y < bottom; ++row, y += span.pixels)
        visit(row, y, y + span.pixels);
    }
    row = end;
  }
}

size_t SheetRowGeometry::SplitAt(int row) {
  if (row == kLastRow + 1) return spans_.size();
  size_t i = SpanAt(row);
  Span span = spans_[i];
  if (span.first == row) return i;
  span.top = span.Offset(row);
  span.first = row;
  spans_.insert(spans_.begin() + i + 1, span);
  return i + 1;
}

double SheetRowGeometry::SetHeight(int row, double points) {
  const double previous = spans_[SpanAt(row)].points;
  if (points == previous) return previous;
  const size_t i = SplitAt(row);
  const size_t next = SplitAt(row + 1);
  auto& span = spans_[i];
  const int pixels = span.hidden ? 0 : base::ClampRound(points * 4 / 3);
  const int delta = pixels - span.pixels;
  span.points = points;
  span.pixels = pixels;
  if (delta) {
    for (size_t j = next; j < spans_.size(); ++j) spans_[j].top += delta;
  }
  if (next < spans_.size() && spans_[next].Matches(points, span.hidden))
    spans_.erase(spans_.begin() + next);
  if (i && spans_[i - 1].Matches(points, span.hidden)) spans_.erase(spans_.begin() + i);
  return previous;
}

void OfficeDocument::AppendWorksheet(const std::u16string& name) {
  const size_t index = sections.size();
  // Formula parsing binds sheet names and ranges, but never reads cell values.
  // Table and defined-name changes are loaded into a fresh OfficeDocument.
  conditional_syntax_.clear();
  conditional_expressions_.Clear();
  formula_syntax_.Clear();
  parsed_formulas_.Clear();
  sheet_by_name.emplace(base::i18n::FoldCase(name), index);
  sections.push_back(name);
  visible_sheets.push_back(index);
  worksheet_styles.emplace_back();
  reserved_cells.emplace_back();
  sheet_locked.push_back(false);
  ++added_worksheets_;
}

std::optional<size_t> OfficeDocument::ChapterPeer(size_t heading, bool forward) const {
  if (!can_move_chapters || heading >= blocks.size()) return {};
  const auto& block = blocks[heading];
  if (!block.body_paragraph || block.outline >= 9) return {};
  for (size_t n = heading; forward ? n + 1 < blocks.size() : n > 0;) {
    n = forward ? n + 1 : n - 1;
    if (!blocks[n].body_paragraph || blocks[n].outline > block.outline) continue;
    if (blocks[n].outline == block.outline) return n;
    break;
  }
  return {};
}

bool OfficeDocument::CanMoveChapter(size_t heading, size_t target) const {
  if (heading == target || target >= blocks.size() || heading >= blocks.size() ||
      !can_move_chapters || !blocks[heading].body_paragraph || !blocks[target].body_paragraph ||
      blocks[heading].outline >= 9 || blocks[target].outline != blocks[heading].outline) return false;
  for (size_t i = std::min(heading, target) + 1; i < std::max(heading, target); ++i)
    if (blocks[i].body_paragraph && blocks[i].outline < blocks[heading].outline) return false;
  return true;
}

bool OfficeDocument::AddWorksheet() {
  if (!CanAddWorksheet()) return false;
  Change change{};
  size_t suffix = sections.size() + 1;
  for (;;) {
    change.added_worksheet = u"Sheet" + base::NumberToString16(suffix++);
    const auto key = base::i18n::FoldCase(change.added_worksheet);
    if (!sheet_by_name.contains(key) && !other_tab_names.contains(key)) break;
  }
  AppendWorksheet(change.added_worksheet);
  Record(std::move(change));
  return true;
}

bool OfficeDocument::WorksheetHistory(bool redo) const {
  if (redo ? !can_redo() : !can_undo()) return false;
  return !history_[redo ? position_ : position_ - 1].added_worksheet.empty();
}

bool OfficeDocument::CanFormatSheetCell(size_t section) const {
  return format == "xlsx" && section < worksheet_styles.size() &&
         !sheet_locked[section] && worksheet_styles[section].format_cells_allowed;
}

namespace {
CellStyleEdit EditedCellStyle(size_t original, const CellStyle& base, const CellStyle& style) {
  CellStyleEdit edit{original};
  if (base.number_format != style.number_format || base.explicit_number_format != style.explicit_number_format) edit.number = style.number_format;
  if (base.appearance.bold != style.appearance.bold) edit.font.bold = style.appearance.bold;
  if (base.appearance.italic != style.appearance.italic) edit.font.italic = style.appearance.italic;
  if (base.underline != style.underline || base.explicit_underline != style.explicit_underline)
    edit.font.underline = style.underline;
  if (base.font_name != style.font_name || base.explicit_family != style.explicit_family) edit.font.family = style.font_name;
  if (base.font_points != style.font_points || base.explicit_size != style.explicit_size) edit.font.points = style.font_points;
  if (base.appearance.foreground != style.appearance.foreground || base.explicit_font_color != style.explicit_font_color) edit.font.color = style.appearance.foreground;
  if (base.appearance.fill != style.appearance.fill) edit.fill = style.appearance.fill;
  if (base.wrap_text != style.wrap_text || base.explicit_wrap != style.explicit_wrap) edit.wrap = style.wrap_text;
  if (base.horizontal != style.horizontal) edit.horizontal = style.horizontal;
  if (base.vertical != style.vertical) edit.vertical = style.vertical;
  return edit;
}
}  // namespace

void OfficeDocument::SetCellNumberFormat(Cursor cursor, int format_id) {
  switch (format_id) {
    case 0: SetCellFormat(cursor, CellFormatCommand::kGeneral); break;
    case 2: SetCellFormat(cursor, CellFormatCommand::kDecimal); break;
    case 9: SetCellFormat(cursor, CellFormatCommand::kPercent); break;
    case 14: SetCellFormat(cursor, CellFormatCommand::kDate); break;
  }
}

void OfficeDocument::SetCellFormat(Cursor cursor, CellFormatCommand command, const CharacterFormat& font) {
  auto& cell = blocks.at(cursor.block);
  if (!CanFormatSheetCell(cell.section)) return;
  auto style = cell_styles.at(cell.cell_style);
  using C = CellFormatCommand;
  switch (command) {
    case C::kBold: style.appearance.bold = !style.appearance.bold.value_or(
        worksheet_styles[cell.section].TableStyleAt({cell.row, cell.column}).bold.value_or(false)); break;
    case C::kItalic: style.appearance.italic = !style.appearance.italic.value_or(
        worksheet_styles[cell.section].TableStyleAt({cell.row, cell.column}).italic.value_or(false)); break;
    case C::kUnderline:
      style.underline = (style.explicit_underline ? style.underline :
          worksheet_styles[cell.section].TableStyleAt({cell.row, cell.column}).underline.value_or(style.underline)) ==
          SheetUnderline::kNone ? SheetUnderline::kSingle : SheetUnderline::kNone;
      style.explicit_underline = true;
      break;
    case C::kLeft: style.horizontal = "left"; break;
    case C::kCenter: style.horizontal = "center"; break;
    case C::kRight: style.horizontal = "right"; break;
    case C::kTop: style.vertical = "top"; break;
    case C::kMiddle: style.vertical = "center"; break;
    case C::kBottom: style.vertical = "bottom"; break;
    case C::kWrap:
      style.wrap_text = !(style.explicit_wrap ? style.wrap_text :
          worksheet_styles[cell.section].TableStyleAt({cell.row, cell.column}).wrap.value_or(style.wrap_text));
      style.explicit_wrap = true;
      break;
    case C::kFont:
      style.explicit_family |= font.family.has_value();
      style.explicit_size |= font.half_points.has_value();
      if (font.family) style.font_name = *font.family;
      if (font.half_points) {
        style.font_points = *font.half_points / 2.;
        style.font_size = (*font.half_points * 2 + 1) / 3;
      }
      if (font.rgb) {
        style.appearance.foreground = *font.rgb;
        style.explicit_font_color = true;
      }
      break;
    case C::kFill:
      if (font.rgb) style.appearance.fill = *font.rgb;
      break;
    case C::kCurrency:
    case C::kIncreaseDecimals:
    case C::kDecreaseDecimals: {
      const auto number = ToolbarNumberFormat(cell, command);
      if (!number) return;
      style.number_format = *number;
      style.explicit_number_format = true;
      break;
    }
    case C::kGeneral: style.number_format = 0; break;
    case C::kPercent: style.number_format = 9; break;
    case C::kDecimal: style.number_format = 2; break;
    case C::kDate: style.number_format = 14; break;
  }
  if (command == C::kGeneral || command == C::kPercent || command == C::kDecimal || command == C::kDate)
    style.explicit_number_format = true;
  const size_t original = cell.original_cell_style.value_or(cell.cell_style);
  const auto edit = EditedCellStyle(original, cell_styles[original], style);
  size_t next = original;
  if (edit != CellStyleEdit{original}) {
    auto [it, added] = derived_cell_styles_.try_emplace(edit, cell_styles.size());
    if (added) cell_styles.push_back(std::move(style));
    next = it->second;
  }
  if (next == cell.cell_style) return;
  Change change{cursor, cursor, {}, {}};
  cell.original_cell_style = original;
  change.previous_cell_style = std::exchange(cell.cell_style, next);
  Record(std::move(change));
}

bool OfficeDocument::CanResizeTrack(SheetTrack track) const {
  if (track.sheet >= worksheet_styles.size() || sheet_locked.at(track.sheet)) return false;
  const auto& styles = worksheet_styles[track.sheet];
  return track.axis == SheetAxis::kRow ? track.index >= 1 && track.index <= 1048576 && styles.format_rows_allowed :
      track.index >= 0 && track.index < 16384 && styles.format_columns_allowed;
}

void OfficeDocument::SwapTrackSize(Change& change) {
  const auto track = *change.resized_track;
  auto& styles = worksheet_styles[track.sheet];
  auto& sizes = track.axis == SheetAxis::kRow ? styles.resized_rows : styles.resized_columns;
  const auto it = sizes.find(track.index);
  const bool overridden = it != sizes.end();
  double current = overridden ? it->second : 0.;
  if (track.axis == SheetAxis::kRow)
    current = styles.row_geometry.SetHeight(track.index, change.previous_size);
  if (change.previous_size_overridden) sizes[track.index] = change.previous_size;
  else if (overridden) sizes.erase(it);
  change.previous_size = current;
  change.previous_size_overridden = overridden;
}

bool OfficeDocument::ResizeTrack(SheetTrack track, double size) {
  if (!CanResizeTrack(track) || !std::isfinite(size) || size <= 0 ||
      size > (track.axis == SheetAxis::kRow ? 409.5 : 255.)) return false;
  Change change{};
  change.resized_track = track;
  change.previous_size = size;
  change.previous_size_overridden = true;
  SwapTrackSize(change);
  if (change.previous_size_overridden && change.previous_size == size) return false;
  Record(std::move(change));
  return true;
}

gfx::Vector2d OfficeDocument::SlideOffset(int shape, const std::map<int, gfx::Vector2d>& offsets) const {
  gfx::Vector2d result;
  while (true) {
    if (auto it = offsets.find(shape); it != offsets.end()) result += it->second;
    auto group = shape_parent_group.find(shape);
    if (group == shape_parent_group.end()) return result;
    shape = group->second;
  }
}

gfx::Vector2dF OfficeDocument::SlideResizeShift(const Block& block, gfx::Size fitted) const {
  auto basis = slide_resize_bases.find(block.shape);
  if (basis == slide_resize_bases.end()) return {};
  const int dx = fitted.width() - block.bounds.width(), dy = fitted.height() - block.bounds.height();
  return {dx * basis->second.x.x() + dy * basis->second.y.x(), dx * basis->second.x.y() + dy * basis->second.y.y()};
}

gfx::PointF OfficeDocument::SlideEndpoint(const SlideConnection& connection, bool start) const {
  int shape = start ? connection.start_shape : connection.end_shape;
  auto size = fitted_slide_sizes.find(shape);
  auto resolver = slide_sites.find(shape);
  if (size != fitted_slide_sizes.end() && resolver != slide_sites.end()) {
    auto point = resolver->second(start ? connection.start_site : connection.end_site, size->second);
    if (point) return *point;
  }
  return start ? connection.start : connection.end;
}

bool OfficeDocument::MovesWith(int member, int owner) const {
  if (member == owner) return true;
  auto group = group_first_shape.find(owner);
  return group != group_first_shape.end() && group->second <= member && member < owner;
}

void OfficeDocument::SwapShapeOffset(Change& change) {
  auto& [shape, offset] = *change.shape_offset;
  auto& current = shape_offsets.at(shape);
  const auto delta = offset - current;
  auto group = group_first_shape.find(shape);
  int first = group == group_first_shape.end() ? shape : group->second;
  for (int id = first; id <= shape; ++id)
    slide_transforms.at(id).PostTranslate(delta.x(), delta.y());
  std::swap(current, offset);
}

void OfficeDocument::SetShapeOffset(int shape, gfx::Vector2d offset) {
  auto found = shape_offsets.find(shape);
  if (found == shape_offsets.end() || found->second == offset) return;
  Change change{};
  change.shape_offset.emplace(shape, offset);
  SwapShapeOffset(change);
  Record(std::move(change));
}

void OfficeDocument::SetConnectorBend(int shape, int adjustment) {
  auto it = connector_bends.find(shape);
  if (it == connector_bends.end() || it->second == adjustment) return;
  Change change{};
  change.connector_bend.emplace(shape, std::exchange(it->second, adjustment));
  Record(std::move(change));
}

void OfficeDocument::SetShapeFill(int shape, uint32_t rgb) {
  auto fill = shape_fills.find(shape);
  if (fill == shape_fills.end() || fill->second == rgb) return;
  Change change{};
  change.shape_fill.emplace(shape, std::exchange(fill->second, rgb));
  Record(std::move(change));
}

bool OfficeDocument::SetCheckbox(size_t id, WordCheckboxValue value, size_t common_prefix_limit) {
  if (id >= checkboxes.size() || opening_viewport) return false;
  auto& field = checkboxes[id];
  if (value == field.current || !field.Allows(value, filling_forms)) return false;
  Change change{};
  if (field.choices && field.choices->text_input && !field.current.run_ends.empty()) {
    const auto [begin, old_end, new_end] = ChangedText(field.current.text, value.text, common_prefix_limit);
    value.run_ends = field.current.run_ends;
    // Insertions at a boundary inherit the preceding run. A replacement
    // beginning there inherits the first run containing selected text.
    for (auto& end : value.run_ends) {
      if (end < begin || (end == begin && old_end != begin)) continue;
      end = end < old_end ? new_end : new_end + (end - old_end);
    }
    value.run_ends.back() = value.text.size();
  }
  change.checkbox.emplace(id, std::exchange(field.current, value));
  Record(std::move(change));
  return true;
}

std::optional<size_t> OfficeDocument::CheckboxHistory(bool redo) const {
  if (redo ? !can_redo() : !can_undo()) return {};
  const auto& field = history_[redo ? position_ : position_ - 1].checkbox;
  return field ? std::optional(field->first) : std::nullopt;
}

void OfficeDocument::GrowBestFitColumn(const Block& cell, Change& change) {
  auto& styles = worksheet_styles[cell.section];
  const SheetTrack track{cell.section, SheetAxis::kColumn, cell.column};
  if (!styles.IsBestFit(cell.column) || !CanResizeTrack(track) || cell.grid_span > 1 ||
      !CellNumber(cell) || styles.Hidden({cell.row, cell.column})) return;
  const int normal = std::max(1, base::ClampRound(normal_font_points * 4 / 3));
  gfx::FontList base_font({normal_font}, gfx::Font::NORMAL, normal, gfx::Font::Weight::NORMAL);
  int digit = 1;
  for (char16_t ch : std::u16string_view(u"0123456789"))
    digit = std::max(digit, gfx::GetStringWidth(std::u16string_view(&ch, 1), base_font));
  const auto& style = cell_styles[cell.cell_style];
  gfx::FontList font({style.font_name.empty() ? normal_font : style.font_name},
      style.appearance.italic.value_or(false) ? gfx::Font::ITALIC : gfx::Font::NORMAL, style.font_size ? style.font_size : normal,
      style.appearance.bold.value_or(false) ? gfx::Font::Weight::BOLD : gfx::Font::Weight::NORMAL);
  const double required = std::min(255., std::ceil((gfx::GetStringWidth(CellDisplay(cell), font) + 5.) * 256 / digit) / 256);
  auto range = styles.column_widths.lower_bound(cell.column);
  const auto original = range != styles.column_widths.end() && range->second.first <= cell.column ?
      range->second.second : styles.default_column_width.value_or(styles.base_column_width + 5. / digit);
  auto it = styles.auto_widths.find(cell.column);
  const double previous = it == styles.auto_widths.end() ? 0 : it->second;
  if (required <= std::max(original, previous)) return;
  change.previous_auto_widths.try_emplace(track, previous);
  styles.auto_widths[cell.column] = required;
}

void OfficeDocument::SwapAutoWidths(Change& change) {
  for (auto& [track, previous] : change.previous_auto_widths) {
    auto& widths = worksheet_styles[track.sheet].auto_widths;
    double current = widths.contains(track.index) ? widths.at(track.index) : 0;
    if (previous) widths[track.index] = previous;
    else widths.erase(track.index);
    previous = current;
  }
}

void OfficeDocument::Record(Change change) {
  if (format == "xlsx" && !change.resized_track && change.added_worksheet.empty() && change.script_cells.empty()) {
    const auto& cell = blocks.at(change.after.block);
    if (change.previous != change.next) GrowBestFitColumn(cell, change);
    change.sheet_cell.emplace(cell.section, CellAddress{cell.row, cell.column});
    if (transient_blank_ == change.sheet_cell) transient_blank_.reset();
  }
  change.revision = ++next_revision_;
  change.cell_value_revision = change.resized_track ? CellValueRevision() : change.revision;
  history_.erase(history_.begin() + position_, history_.end());
  history_.push_back(std::move(change));
  ++position_;
}

std::optional<Cursor> OfficeDocument::Undo() {
  if (!can_undo())
    return {};
  auto& edit = history_[--position_];
  SwapAutoWidths(edit);
  if (edit.shape_offset) {
    SwapShapeOffset(edit);
    return {};
  }
  if (edit.connector_bend) {
    std::swap(connector_bends.at(edit.connector_bend->first), edit.connector_bend->second);
    return {};
  }
  if (edit.shape_fill) {
    std::swap(shape_fills.at(edit.shape_fill->first), edit.shape_fill->second);
    return {};
  }
  if (edit.checkbox) {
    std::swap(checkboxes[edit.checkbox->first].current, edit.checkbox->second);
    return {};
  }
  if (!edit.added_worksheet.empty()) {
    const size_t sheet = sections.size() - 1;
    const size_t first = CellPosition(sheet, {1, 0});
    edit.new_paragraphs.assign(std::make_move_iterator(blocks.begin() + first), std::make_move_iterator(blocks.end()));
    blocks.resize(first);
    if (transient_blank_ && transient_blank_->first == sheet) transient_blank_.reset();
    conditional_syntax_.clear();
    conditional_expressions_.Clear();
    formula_syntax_.Clear();
    parsed_formulas_.Clear();
    sheet_by_name.erase(base::i18n::FoldCase(sections.back()));
    sections.pop_back();
    visible_sheets.pop_back();
    worksheet_styles.pop_back();
    reserved_cells.pop_back();
    sheet_locked.pop_back();
    --added_worksheets_;
    return {};
  }
  if (edit.sheet_cell)
    edit.before.block = edit.after.block = edit.first_block = CellPosition(edit.sheet_cell->first, edit.sheet_cell->second);
  if (edit.previous_cell_style) {
    std::swap(blocks[edit.before.block].cell_style, *edit.previous_cell_style);
    return edit.before;
  }
  if (edit.resized_track) {
    SwapTrackSize(edit);
    return {};
  }
  if (!edit.script_cells.empty()) {
    SwapSheetCells(edit.script_cells);
  } else if (edit.IsScript()) {
    SwapScript(edit, false);
  } else if (!edit.pages.empty()) {
    for (const auto& [i, page] : edit.pages) word_sections[i].SetGeometry(page.first);
    paper_width = std::ranges::max_element(word_sections, {}, &WordSection::paper_width)->paper_width;
  } else if (edit.setup) {
    BindStory(edit.story_part, *edit.setup, false);
  } else if (!edit.story_part.empty()) {
    for (const auto& block : edit.old_paragraphs)
      word_stories.at(edit.story_part).at(block.source_index) = block;
  } else if (edit.sheet_structure || !edit.new_paragraphs.empty())
    ReplaceParagraphs(edit.first_block, edit.new_paragraphs.size(), edit.old_paragraphs);
  else if (edit.alignment)
    blocks[edit.before.block].alignment = edit.alignment->first;
  else
    blocks[edit.before.block].runs = edit.previous;
  return edit.before;
}

std::optional<Cursor> OfficeDocument::Redo() {
  if (!can_redo())
    return {};
  auto& edit = history_[position_++];
  SwapAutoWidths(edit);
  if (edit.shape_offset) {
    SwapShapeOffset(edit);
    return {};
  }
  if (edit.connector_bend) {
    std::swap(connector_bends.at(edit.connector_bend->first), edit.connector_bend->second);
    return {};
  }
  if (edit.shape_fill) {
    std::swap(shape_fills.at(edit.shape_fill->first), edit.shape_fill->second);
    return {};
  }
  if (edit.checkbox) {
    std::swap(checkboxes[edit.checkbox->first].current, edit.checkbox->second);
    return {};
  }
  if (!edit.added_worksheet.empty()) {
    AppendWorksheet(edit.added_worksheet);
    blocks.insert(blocks.end(), std::make_move_iterator(edit.new_paragraphs.begin()),
                  std::make_move_iterator(edit.new_paragraphs.end()));
    edit.new_paragraphs.clear();
    return {};
  }
  if (edit.sheet_cell)
    edit.before.block = edit.after.block = edit.first_block = CellPosition(edit.sheet_cell->first, edit.sheet_cell->second);
  if (transient_blank_ && transient_blank_ == edit.sheet_cell) transient_blank_.reset();
  if (edit.previous_cell_style) {
    std::swap(blocks[edit.before.block].cell_style, *edit.previous_cell_style);
    return edit.before;
  }
  if (edit.resized_track) {
    SwapTrackSize(edit);
    return {};
  }
  if (!edit.script_cells.empty()) {
    SwapSheetCells(edit.script_cells);
  } else if (edit.IsScript()) {
    SwapScript(edit, true);
  } else if (!edit.pages.empty()) {
    for (const auto& [i, page] : edit.pages) word_sections[i].SetGeometry(page.second);
    paper_width = std::ranges::max_element(word_sections, {}, &WordSection::paper_width)->paper_width;
  } else if (!edit.story_part.empty()) {
    if (edit.setup) BindStory(edit.story_part, *edit.setup, true);
    for (const auto& block : edit.new_paragraphs)
      word_stories.at(edit.story_part).at(block.source_index) = block;
  } else if (edit.sheet_structure || !edit.new_paragraphs.empty())
    ReplaceParagraphs(edit.first_block, edit.sheet_cell && edit.first_block < blocks.size() &&
        blocks[edit.first_block].section == edit.sheet_cell->first &&
        CellAddress{blocks[edit.first_block].row, blocks[edit.first_block].column} == edit.sheet_cell->second ?
        1 : edit.old_paragraphs.size(), edit.new_paragraphs);
  else if (edit.alignment)
    blocks[edit.after.block].alignment = edit.alignment->second;
  else
    blocks[edit.after.block].runs = edit.next;
  return edit.after;
}

DocumentEdits OfficeDocument::Changes() const {
  DocumentEdits changes;
  for (const auto& [shape, offset] : shape_offsets)
    if (!offset.IsZero()) changes.shape_offsets.emplace(shape, offset);
  for (const auto& [shape, bend] : connector_bends)
    if (bend) changes.connector_bends.emplace(shape, *bend);
  for (const auto& [shape, rgb] : shape_fills)
    if (rgb) changes.shape_fills.emplace(shape, *rgb);
  changes.added_worksheets = added_worksheets_;
  for (size_t i = 0; i < checkboxes.size(); ++i)
    if (checkboxes[i].current != checkboxes[i].original) changes.checkboxes.emplace(i, checkboxes[i].current);
  changes.enable_even_headers = even_headers && !original_even_headers;
  changes.new_stories = new_stories_;
  for (size_t sheet = 0; sheet < worksheet_styles.size(); ++sheet) {
    const auto& styles = worksheet_styles[sheet];
    if ((styles.selection_changed || styles.zoom_edited) && !sheet_locked[sheet] && !opening_viewport)
      changes.sheet_selections.try_emplace(sheet, styles.active_cell, styles.split_pane, styles.leading_origin,
          styles.pane_origin, styles.zoom_edited ? std::optional(styles.zoom_percent) : std::nullopt, styles.selection_changed);
    for (auto [row, height] : worksheet_styles[sheet].resized_rows)
      changes.track_sizes.emplace(SheetTrack{sheet, SheetAxis::kRow, row}, height);
    for (auto [column, width] : worksheet_styles[sheet].auto_widths) {
      if (worksheet_styles[sheet].resized_columns.contains(column)) continue;
      SheetTrack track{sheet, SheetAxis::kColumn, column};
      changes.track_sizes.emplace(track, width);
      changes.automatic_column_sizes.insert(track);
    }
    for (auto [column, width] : worksheet_styles[sheet].resized_columns)
      changes.track_sizes.emplace(SheetTrack{sheet, SheetAxis::kColumn, column}, width);
  }
  for (size_t i = 0; i < word_sections.size(); ++i)
    if (word_sections[i].geometry != word_sections[i].original_geometry) changes.pages[i] = word_sections[i].geometry;
  // Detached stories stay in memory for undo. Only live bindings have XML
  // paragraphs to update in the saved document.
  std::set<std::string> bound_parts;
  for (const auto& section : word_sections) {
    for (const auto& [slot, part] : section.headers) bound_parts.insert(part);
    for (const auto& [slot, part] : section.footers) bound_parts.insert(part);
  }
  for (const auto& [part, story] : word_stories) {
    if (!bound_parts.contains(part)) continue;
    for (const auto& block : story) {
      if (block.runs == block.original && block.alignment == block.original_alignment && block.paragraph_patch.empty()) continue;
      auto& edit = changes.stories[part][block.source_index];
      edit.runs = block.runs;
      edit.paragraphs.push_back({block.alignment == block.original_alignment ? "" : block.alignment, block.paragraph_patch, block.bidi});
    }
  }
  auto& edits = changes.blocks;
  for (size_t i = 0; i < blocks.size(); ++i) {
    const Block& first = blocks[i];
    if (first.original_cell_style && first.cell_style != *first.original_cell_style) {
      auto edit = EditedCellStyle(*first.original_cell_style, cell_styles[*first.original_cell_style], cell_styles[first.cell_style]);
      if (edit.number && *edit.number >= 164 && number_formats.contains(*edit.number))
        changes.number_formats.try_emplace(*edit.number, number_formats.at(*edit.number));
      changes.cell_formats[{first.section, {first.row, first.column}}] = std::move(edit);
    }
    if (format == "xlsx" && !first.runs.empty() && first.runs.front().quote_prefix) {
      auto& edit = changes.cell_formats.try_emplace(std::pair{first.section, CellAddress{first.row, first.column}},
          CellStyleEdit{first.original_cell_style.value_or(first.cell_style)}).first->second;
      edit.quote_prefix = first.runs.front().quote_prefix;
    }
    if (auto command = EnteredFormula(first)) {
      edits[first.source_index].sheet_formula = SheetFormula{first.section, *command, CalculatedValue(first), CellValueRevision()};
      continue;
    }
    if (first.sheet_formula) {
      auto& formula = edits[first.source_index].sheet_formula;
      formula = first.sheet_formula;
      if (auto* held = HeldResult(first, formula->command)) formula->cached_result = *held;
      else if (!manual_calculation && formula->revision != CellValueRevision())
        formula->cached_result = Evaluate(formula->sheet, formula->command);
      continue;
    }
    const bool split = i + 1 < blocks.size() && blocks[i + 1].source_index == first.source_index;
    if (!split && first.paragraph_patch.empty() && first.alignment == first.original_alignment && first.runs == first.original) continue;
    if (format == "xlsx" && first.source_index >= kMaxDocumentBlocks && first.Text().empty() && first.runs.front().input_type != CellInputType::kText &&
        !worksheet_styles[first.section].scalars->contains({first.row, first.column})) continue;
    auto& edit = edits[first.source_index];
    if (format == "xlsx" && first.source_index >= kMaxDocumentBlocks)
      edit.new_cell.emplace(first.section, CellAddress{first.row, first.column});
    edit.runs = first.runs;
    auto append_properties = [&](const Block& paragraph) {
      if (format == "docx" || format == "pptx")
        edit.paragraphs.push_back({paragraph.alignment == paragraph.original_alignment ? "" : paragraph.alignment,
                                   paragraph.paragraph_patch, paragraph.bidi});
    };
    append_properties(first);
    const Block* previous = &first;
    while (i + 1 < blocks.size() && blocks[i + 1].source_index == first.source_index) {
      const Block& right = blocks[++i];
      if (right.inserted_table) {
        if (blocks[i - 1].inserted_table != right.inserted_table)
          edit.tables.push_back({edit.paragraphs.size() - 1, {}});
        edit.tables.back().paragraphs.push_back(right);
        continue;
      }
      Run boundary;
      boundary.origin = edit.runs.back().origin;
      boundary.split_style = right.style == previous->style ? "" : right.style;
      edit.runs.push_back(std::move(boundary));
      edit.runs.insert(edit.runs.end(), right.runs.begin(), right.runs.end());
      append_properties(right);
      previous = &right;
    }
  }
  if (format == "xlsx" && (!edits.empty() || !held_calculations_.empty() || calculation_generation_ != saved_calculation_generation_)) {
    RefreshLookupArrays();
    RefreshStoredFormulaCaches(edits);
    changes.lookup_arrays = lookup_arrays_;
  }
  return changes;
}

bool OfficeDocument::HasUnsavedSheetSelection() const {
  if (opening_viewport) return false;
  for (size_t sheet = 0; sheet < worksheet_styles.size(); ++sheet) {
    const auto& styles = worksheet_styles[sheet];
    if (!sheet_locked[sheet] && styles.saved_zoom_percent != styles.zoom_percent) return true;
    if (!sheet_locked[sheet] && styles.selection_changed && (styles.saved_single_selection != styles.active_cell || styles.saved_split_pane != styles.split_pane))
      return true;
  }
  return false;
}

void OfficeDocument::MarkSaved(base::FilePath destination, std::string new_digest, uint64_t revision, uint64_t generation) {
  saved_calculation_generation_ = generation;
  path = std::move(destination);
  digest = std::move(new_digest);
  saved_revision_ = revision;
}

}  // namespace croffice
