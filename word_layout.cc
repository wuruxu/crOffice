#include "crOffice/word_layout.h"

#include "crOffice/grit/croffice_strings.h"
#include "ui/base/l10n/l10n_util.h"

#include "crOffice/engine/word_fonts.h"
#include "ui/gfx/platform_font.h"

#include "ui/gfx/canvas.h"

#include <algorithm>
#include <utility>
#include <array>
#include <cmath>

#include <pango/pangocairo.h>

#include "base/compiler_specific.h"
#include "base/containers/span.h"
#include "base/i18n/break_iterator.h"
#include "base/no_destructor.h"
#include "base/numerics/clamped_math.h"
#include "base/numerics/safe_conversions.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "libcr/document_text_layout.h"
#include "libcr/document_hyphenation.h"
#include "libcr/document_text_weight.h"
#include "third_party/icu/source/common/unicode/uchar.h"
#include "third_party/icu/source/common/unicode/uscript.h"
#include "third_party/icu/source/common/unicode/utf16.h"
#include "ui/gfx/color_utils.h"
#include "ui/gfx/text_utils.h"
#include "ui/views/controls/textfield/textfield.h"

namespace croffice {
namespace {

int BlockFontSize(const Block& block, const gfx::FontList* fallback = nullptr) {
  const int size = block.TypingAt(0).size;
  const int natural = size > 0 ? size : (fallback ? *fallback : views::Textfield::GetDefaultFontList()).GetFontSize();
  return std::max(1, base::ClampRound(natural * block.slide_font_scale));
}

// Project the filled polygon throughout the whole line band. Its projection is
// the union of one horizontal cross-section and all edges clipped to the band.
std::vector<std::pair<int, int>> WrapIntervals(const FloatingPicture& pic, gfx::Rect box,
                                                int y, int height) {
  const double top = y - pic.distance.bottom(), bottom = y + height + pic.distance.top();
  const double middle = (top + bottom) / 2;
  std::vector<double> crossings;
  std::vector<std::pair<int, int>> spans;
  auto add = [&](double x1, double x2) {
    int left = base::ClampFloor(std::min(x1, x2) - pic.distance.left());
    int right = base::ClampCeil(std::max(x1, x2) + pic.distance.right());
    if (right > left) spans.emplace_back(left, right);
  };
  auto a = pic.contour.back();
  for (auto b : pic.contour) {
    double x1 = box.x() + double(a.x()) * box.width(), y1 = box.y() + double(a.y()) * box.height();
    double x2 = box.x() + double(b.x()) * box.width(), y2 = box.y() + double(b.y()) * box.height();
    a = b;
    if (y2 < y1) { std::swap(y1, y2); std::swap(x1, x2); }
    if (y2 <= top || y1 >= bottom) continue;
    if (y2 == y1) { add(x1, x2); continue; }
    auto x_at = [&](double v) { return x1 + (x2 - x1) * ((v - y1) / (y2 - y1)); };
    add(x_at(std::max(top, y1)), x_at(std::min(bottom, y2)));
    if (y1 <= middle && middle < y2) crossings.push_back(x_at(middle));
  }
  std::ranges::sort(crossings);
  for (size_t i = 1; i < crossings.size(); i += 2) add(crossings[i - 1], crossings[i]);
  return spans;
}

int RawFirstIndent(const Block& block) {
  if (block.first_indent_chars)
    return base::ClampRound(*block.first_indent_chars * BlockFontSize(block) / 100.0);
  return block.first_indent;
}

}  // namespace

int WordMirrorOffset(const Block& block, size_t page) {
  if (!block.mirror_indents || block.row >= 0 || page % 2) return 0;
  return WordSideIndent(block, true) - WordSideIndent(block, false);
}

// The right margin falls on the last whole character cell in the text area.
int WordGridTextWidth(int width, float pitch) {
  if (pitch < 1 || width < pitch) return width;
  return std::min(width, base::ClampRound(std::floor((width + .499) / pitch) * pitch));
}

int WordSideIndent(const Block& block, bool right, const gfx::FontList* fallback) {
  const auto& chars = block.word_side_indents[block.bidi][right].chars;
  if (chars) return base::ClampRound(*chars * BlockFontSize(block, fallback) / 100.0);
  return right ? block.right_indent : block.left_indent;
}

const std::vector<std::u16string>& InstalledWordFontFamilies() {
  static const base::NoDestructor<std::vector<std::u16string>> names([] {
    std::vector<std::u16string> result;
    auto* font_map = pango_cairo_font_map_get_default();
    if (!font_map) return result;
    PangoFontFamily** families = nullptr;
    int count = 0;
    pango_font_map_list_families(font_map, &families, &count);
    // SAFETY: Pango returns an array of count borrowed families. Only the
    // array must be freed after copying their names.
    for (auto* family : UNSAFE_BUFFERS(base::span(families, static_cast<size_t>(count)))) {
      const char* name = pango_font_family_get_name(family);
      if (name && *name) result.push_back(base::UTF8ToUTF16(name));
    }
    g_free(families);
    std::ranges::sort(result);
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
  }());
  return *names;
}

std::vector<gfx::Range> WordRtlRanges(const Run& run, std::u16string_view text, int32_t before, int32_t after) {
  std::vector<gfx::Range> ranges;
  if (!run.rtl || run.drawing_text) return ranges;
  const bool hebrew = base::StartsWith(run.bidi_language.empty() ? run.language : run.bidi_language,
                                       "he", base::CompareCase::INSENSITIVE_ASCII);
  auto number = [](int32_t c) { return c >= 0 && u_charDirection(c) == U_EUROPEAN_NUMBER; };
  for (int32_t i = 0, n = text.size(); i < n;) {
    const int32_t start = i;
    int32_t cp;
    U16_NEXT(text, i, n, cp);
    const auto direction = u_charDirection(cp);
    bool rtl = direction == U_WHITE_SPACE_NEUTRAL || direction == U_OTHER_NEUTRAL ||
               direction == U_DIR_NON_SPACING_MARK;
    if (direction == U_EUROPEAN_NUMBER_SEPARATOR) {
      int32_t at = i, next = after;
      if (at < n) U16_NEXT(text, at, n, next);
      rtl = !(hebrew && number(before) && number(next));
    }
    if (rtl) {
      if (!ranges.empty() && ranges.back().end() == static_cast<size_t>(start)) ranges.back().set_end(i);
      else ranges.emplace_back(start, i);
    }
    before = cp;
  }
  return ranges;
}

float WordUnderlineDescent(const Block& block, const Run& run, int32_t cp, int pixels) {
  if (!block.space_for_underline || block.text_alignment == ParagraphFormat::TextAlignment::kBaseline || run.underline == Run::Underline::kNone ||
      (run.underline == Run::Underline::kWords && u_isUWhiteSpace(cp))) return 0;
  const int script = u_getIntPropertyValue(cp, UCHAR_SCRIPT);
  const int width = u_getIntPropertyValue(cp, UCHAR_EAST_ASIAN_WIDTH);
  const bool kana = script == USCRIPT_HIRAGANA || script == USCRIPT_KATAKANA;
  if (!kana && script != USCRIPT_HAN && script != USCRIPT_HANGUL && script != USCRIPT_BOPOMOFO &&
      width != U_EA_FULLWIDTH && width != U_EA_HALFWIDTH) return 0;
  const auto& lang = run.east_asian_language.empty() ? run.language : run.east_asian_language;
  const bool japanese = lang.empty() ? kana : base::StartsWith(lang, "ja", base::CompareCase::INSENSITIVE_ASCII);
  return std::max(.03f * pixels, (japanese ? 31.f : 40.f) / 15);
}

// MS-OI29500 2.1.88 specifies Word's slots by Unicode range, including
// language-dependent Latin exceptions and a single slot for surrogate pairs.
const std::string& WordFontFamily(const Run& run, UChar32 cp) {
  if (!run.symbol_font.empty()) return run.symbol_font;
  if (run.complex_script || run.rtl || (run.drawing_text && run.UsesComplexStyle(cp)))
    return run.complex_family;
  if (run.family == run.high_ansi_family &&
      base::EqualsCaseInsensitiveASCII(run.east_asian_family, "Times New Roman")) return run.family;
  auto in = [cp](int lo, int hi) { return cp >= lo && cp <= hi; };
  if (cp < 128 || in(0x590, 0x7bf) || in(0xfb1d, 0xfdff) || in(0xfe70, 0xfefe))
    return run.family;
  if (in(0x1100, 0x11ff) || in(0x2f00, 0x2fdf) || in(0x2ff0, 0x319f) ||
      in(0x3200, 0x4dbf) || in(0x4e00, 0x9faf) || in(0xa000, 0xa4cf) ||
      in(0xac00, 0xd7af) || in(0xf900, 0xfaff) || in(0xfe30, 0xfe6f) ||
      in(0xff00, 0xffef) || cp > 0xffff)
    return run.east_asian_family;
  if (run.east_asian_hint) {
    if (in(0x2b0, 0x3cf) || in(0x400, 0x4ff) || in(0x2000, 0x27bf) ||
        in(0x2e80, 0x2eff) || in(0xe000, 0xf8ff) || in(0xfb00, 0xfb1c) ||
        cp == 0xa1 || cp == 0xa4 || in(0xa7, 0xa8) || cp == 0xaa || cp == 0xad ||
        in(0xaf, 0xb4) || in(0xb6, 0xba) || in(0xbc, 0xbf) || cp == 0xd7 || cp == 0xf7)
      return run.east_asian_family;
    if ((run.chinese_language || run.chinese_charset) && in(0x100, 0x2af)) return run.east_asian_family;
    if (run.chinese_language && (in(0xe0, 0xe1) || in(0xe8, 0xea) || in(0xec, 0xed) ||
        in(0xf2, 0xf3) || in(0xf9, 0xfa) || cp == 0xfc || in(0x1e00, 0x1eff)))
      return run.east_asian_family;
  }
  return run.high_ansi_family;
}

namespace {
std::unique_ptr<gfx::RenderText> MakeText(const Block& block);

int FirstIndent(const Block& block) {
  if (!block.HasWordMarker()) return RawFirstIndent(block);
  const auto marker = WordMarkerBounds(block);
  if (block.list_suffix == "nothing" || block.list_suffix == "space")
    return marker.right() - WordSideIndent(block, false);
  const int indent = WordSideIndent(block, false);
  std::optional<int> stop;
  if (!block.ignore_numbering_indent && RawFirstIndent(block) < 0 && indent >= marker.right())
    stop = indent;
  auto next = block.tabs.lower_bound(marker.right() * 15);
  if (next != block.tabs.end()) {
    const int pos = std::lround(next->first / 15.);
    if (!stop || pos < *stop) stop = pos;
  }
  if (stop) return *stop - indent;
  const int interval = block.default_tab > 0 ? block.default_tab : 48;
  return (static_cast<int>(std::floor(marker.right() / double(interval))) + 1) * interval - indent;
}

int ParagraphTextLeft(const Block& block) {
  return WordSideIndent(block, false) + std::min(0, FirstIndent(block));
}

using HorizontalSpans = std::vector<std::pair<int, int>>;

HorizontalSpans AvailableSpans(int left, int right, HorizontalSpans exclusions) {
  std::ranges::sort(exclusions);
  HorizontalSpans spans;
  for (const auto& [start, end] : exclusions) {
    if (left < std::min(start, right)) spans.emplace_back(left, std::min(start, right));
    left = std::max(left, end);
  }
  if (left < right) spans.emplace_back(left, right);
  return spans;
}

// A narrower grid must still accommodate each cell's unbreakable text and
// inline objects at their normal size, including the form fields in a DOCX.
bool FitsConstrainedCell(const Block& block, int available) {
  if (available <= 0) return false;
  for (const auto& object : block.pictures) {
    const int width = InlineObjectSize(object).width();
    if (width > available) return false;
  }
  if (block.Text().empty()) return true;
  auto text = MakeText(block);
  text->SetWordWrapBehavior(gfx::IGNORE_LONG_WORDS);
  text->SetDisplayRect(gfx::Rect(0, 0, available, 100000));
  return text->GetContentWidth() <= available;
}

}  // namespace

gfx::FontList FormFont(const WordFormChoices& choices, size_t selection) {
  const auto& family = choices.fonts[choices.dropdown ? 0 : selection];
  if (!family.empty()) return gfx::FontList({family}, gfx::Font::NORMAL, choices.size, gfx::Font::Weight::NORMAL);
  const auto& standard = views::Textfield::GetDefaultFontList();
  return standard.DeriveWithSizeDelta(choices.size - standard.GetFontSize());
}

gfx::Size InlineObjectSize(const InlinePicture& object, int* baseline) {
  if (object.matrix) return LayoutWordMatrix(*object.matrix, nullptr, {}, baseline);
  if (!object.form_choices)
    return {object.size.width() + object.effect_extent.width(), object.size.height() + object.effect_extent.height()};
  const auto& choices = *object.form_choices;
  int width = 1, height = 1;
  const auto font = FormFont(choices, 0);
  for (size_t i = 0; i < choices.labels.size(); ++i) {
    const auto face = !choices.dropdown && i ? FormFont(choices, i) : font;
    if (choices.multiline) {
      auto lines = base::SplitStringPiece(choices.labels[i], u"\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL);
      for (auto line : lines) width = std::max(width, gfx::GetStringWidth(line, face));
      height = std::max(height, base::ClampMul(face.GetHeight(), base::saturated_cast<int>(std::max<size_t>(2, lines.size()))).RawValue());
    } else {
      width = std::max(width, gfx::GetStringWidth(choices.labels[i], face));
      height = std::max(height, face.GetHeight());
    }
  }
  if (choices.text_input) width = std::max(width + 4, gfx::GetStringWidth(u"00000", font));
  if (baseline) *baseline = font.GetBaseline();
  return {width + ((choices.dropdown || choices.date_picker) ? choices.size : 0), height};
}

gfx::FontList BlockFont(const Block& block, const gfx::FontList* fallback) {
  const auto& first = block.TypingAt(0);
  const auto& standard = fallback ? *fallback : views::Textfield::GetDefaultFontList();
  const int size = BlockFontSize(block, &standard);
  if (block.embedded_fonts) {
    if (auto face = block.embedded_fonts->Match(first.family, first.bold, first.italic))
      return gfx::FontList(gfx::Font(gfx::PlatformFont::CreateFromSkTypeface(std::move(face), size, std::nullopt)));
  }
  if (!first.family.empty())
    return gfx::FontList({block.embedded_fonts ? block.embedded_fonts->ResolveFamily(first.family) : first.family}, gfx::Font::NORMAL, size, gfx::Font::Weight::NORMAL);
  return standard.DeriveWithSizeDelta(size - standard.GetFontSize());
}

std::map<size_t, float> WordTabWidths(const Block& block, base::span<const Run> runs,
                                      const std::map<size_t, int>& image_widths, TabLeaders* leaders) {
  if (leaders) leaders->clear();
  if ((!block.default_tab && block.tabs.empty()) ||
      std::ranges::none_of(runs, [](const Run& r) { return r.text.contains(u'\t'); })) return {};
  using Tab = ParagraphFormat::TabStop;
  std::map<size_t, float> widths;
  float pen = WordSideIndent(block, false) + FirstIndent(block);
  float field_width = 0;
  std::optional<float> decimal, after_digits;
  bool digits_ended = false;
  std::optional<size_t> pending;
  const int interval = std::max(1, block.default_tab);
  auto flush = [&] {
    if (pending) {
      const auto stop = block.tabs.upper_bound(base::ClampFloor(pen * 15));
      float target = (std::floor(pen / interval) + 1) * interval;
      if (stop != block.tabs.end()) {
        target = stop->first / 15.f;
        if (leaders && stop->second.leader != Tab::Leader::kNone) leaders->emplace(*pending, stop->second.leader);
        if (stop->second.alignment == Tab::kCenter) target -= field_width / 2;
        if (stop->second.alignment == Tab::kEnd) target -= field_width;
        if (stop->second.alignment == Tab::kDecimal) target -= decimal.value_or(after_digits.value_or(field_width));
      } else if (pen < WordSideIndent(block, false)) {
        target = WordSideIndent(block, false);
      }
      const float advance = std::max(0.f, target - pen);
      widths.emplace(*pending, advance);
      pen += advance;
    }
    pen += field_width;
    field_width = 0;
    decimal.reset();
    after_digits.reset();
    digits_ended = false;
  };
  size_t offset = 0;
  const auto fallback = BlockFont(block);
  for (size_t i = 0; i < runs.size(); ++i) {
    auto picture = image_widths.find(i);
    if (picture != image_widths.end()) field_width += picture->second;
    const auto& run = runs[i];
    const std::u16string_view text(run.text);
    Block fragment;
    fragment.word_grid = block.word_grid;
    fragment.kinsoku = block.kinsoku;
    fragment.break_latin_words = block.break_latin_words;
    fragment.relax_east_asian_breaks = block.relax_east_asian_breaks;
    fragment.hang_punctuation = block.hang_punctuation;
    fragment.compress_start_punctuation = block.compress_start_punctuation;
    fragment.auto_space_latin = block.auto_space_latin;
    fragment.auto_space_digits = block.auto_space_digits;
    fragment.compression = block.compression;
    fragment.balance_space_width = block.balance_space_width;
    fragment.embedded_fonts = block.embedded_fonts;
    fragment.yen_for_backslash = block.yen_for_backslash;
    fragment.page_rgb = block.page_rgb;
    fragment.slide_font_scale = block.slide_font_scale;
    fragment.bidi = block.bidi;
    fragment.slide_rtl = block.slide_rtl;
    fragment.mark.drawing_text = block.mark.drawing_text;
    fragment.space_for_underline = block.space_for_underline;
    fragment.text_alignment = block.text_alignment;
    fragment.split_page_break_mark = block.split_page_break_mark;
    fragment.trim_underlined_spaces = block.trim_underlined_spaces;
    fragment.justify_soft_breaks = block.justify_soft_breaks;
    fragment.runs.push_back(run);
    auto shaped = gfx::RenderText::CreateRenderText();
    shaped->SetCursorEnabled(false);
    shaped->SetFontList(fallback);
    for (size_t start = 0; start < text.size();) {
      size_t end = text.find_first_of(u"\t\n", start);
      if (end == text.npos) end = text.size();
      const auto part = text.substr(start, end - start);
      if (!part.empty()) {
        auto measure = [&](size_t count) {
          if (!count) return field_width;
          fragment.runs.front().text.assign(part.substr(0, count));
          shaped->SetText(fragment.runs.front().text);
          StyleRuns(shaped.get(), fragment, fragment.runs);
          return field_width + shaped->GetStringSizeF().width();
        };
        const auto separator = part.find(block.decimal_symbol);
        if (!decimal && separator != part.npos) decimal = measure(separator);
        if (!digits_ended) {
          size_t j = 0;
          if (!after_digits) while (j < part.size() && !u_isdigit(part[j])) ++j;
          size_t first = j;
          while (j < part.size() && u_isdigit(part[j])) ++j;
          if (j > first) after_digits = measure(j);
          if (after_digits && j < part.size()) digits_ended = true;
        }
        field_width = measure(part.size());
      }
      if (end == text.size()) break;
      flush();
      if (text[end] == u'\t') pending = offset + end;
      else { pen = WordSideIndent(block, false); pending.reset(); }
      start = end + 1;
    }
    offset += text.size();
  }
  if (auto p = image_widths.find(runs.size()); p != image_widths.end()) field_width += p->second;
  flush();
  return widths;
}

gfx::RenderText::CellSpacing WordCellSpacing(const Block& block, const Run& run, int32_t cp, int32_t next, int font_size,
                                            std::map<std::string_view, bool>& fixed_pitch) {
  using Fit = gfx::RenderText::CellSpacing;
  if (u_iscntrl(cp)) return {};
  if (run.fit_text && block.bidi == run.rtl) {
    const auto dir = u_charDirection(cp);
    if (block.bidi ? dir != U_LEFT_TO_RIGHT : dir != U_RIGHT_TO_LEFT && dir != U_RIGHT_TO_LEFT_ARABIC)
      return {Fit::kFitWidth, run.fit_text->second / 15.f, 0, run.fit_text->first};
  }
  const auto& grid = block.word_grid;
  float tracking = run.tracking;
  if (block.balance_space_width && (cp == 0x20 || cp == 0x3000)) {
    const auto& slot = WordFontFamily(run, cp);
    const auto& name = slot.empty() ? run.family : slot;
    auto [cached, inserted] = fixed_pitch.try_emplace(name);
    if (inserted) {
      const bool complex = run.UsesComplexStyle(cp);
      const bool bold = complex ? run.complex_bold : run.bold;
      const bool italic = complex ? run.complex_italic : run.italic;
      auto face = block.embedded_fonts ? block.embedded_fonts->Match(name, bold, italic) : nullptr;
      if (!face) {
        const auto& resolved = block.embedded_fonts ? block.embedded_fonts->ResolveFamily(name) : name;
        const auto& fallback = views::Textfield::GetDefaultFontList();
        auto font = resolved.empty() ? fallback.GetPrimaryFont() : gfx::FontList({resolved},
            italic ? gfx::Font::ITALIC : gfx::Font::NORMAL, font_size,
            bold ? gfx::Font::Weight::BOLD : gfx::Font::Weight::NORMAL).GetPrimaryFont();
        face = font.platform_font()->GetNativeSkTypeface();
      }
      cached->second = face && face->isFixedPitch();
    }
    if (cached->second)
      return {Fit::kCell, std::max(1.f, font_size * (cp == 0x20 ? .5f : 1.f) + tracking), 0};
  }
  if ((block.auto_space_latin || block.auto_space_digits) && next >= 0) {
    auto east = [](int32_t c) {
      const int script = u_getIntPropertyValue(c, UCHAR_SCRIPT);
      return script == USCRIPT_HAN || script == USCRIPT_HANGUL || script == USCRIPT_HIRAGANA ||
             script == USCRIPT_KATAKANA || script == USCRIPT_BOPOMOFO || c == 0x30fc;
    };
    const int32_t western = east(cp) ? next : east(next) ? cp : -1;
    if (western >= 0 && u_getIntPropertyValue(western, UCHAR_EAST_ASIAN_WIDTH) != U_EA_FULLWIDTH &&
        ((block.auto_space_digits && u_isdigit(western)) ||
         (block.auto_space_latin && u_getIntPropertyValue(western, UCHAR_SCRIPT) == USCRIPT_LATIN)))
      tracking += font_size * .25f;
  }
  const bool character_grid = run.snap_to_grid && grid.characters != WordGrid::Characters::kNone;
  const bool matching_punctuation = character_grid && next >= 0 && u_ispunct(cp) && u_ispunct(next) &&
      u_getIntPropertyValue(cp, UCHAR_LINE_BREAK) == u_getIntPropertyValue(next, UCHAR_LINE_BREAK);
  if (block.compression != ParagraphFormat::Compression::kNone &&
      (!character_grid || (!grid.preserve_punctuation &&
       (grid.characters == WordGrid::Characters::kSpacing || matching_punctuation)))) {
    const int width = u_getIntPropertyValue(cp, UCHAR_EAST_ASIAN_WIDTH);
    const int script = u_getIntPropertyValue(cp, UCHAR_SCRIPT);
    const bool kana = block.compression == ParagraphFormat::Compression::kPunctuationAndKana &&
                      (script == USCRIPT_HIRAGANA || script == USCRIPT_KATAKANA);
    if ((width == U_EA_WIDE || width == U_EA_FULLWIDTH) && (u_ispunct(cp) || kana))
      return {Fit::kTrimSideBearings, font_size * .5f, tracking + (run.snap_to_grid ? grid.spacing : 0)};
  }
  if (grid.characters == WordGrid::Characters::kNone || !run.snap_to_grid)
    return tracking ? Fit{Fit::kTracking, tracking} : Fit{};
  if (grid.characters == WordGrid::Characters::kSpacing && grid.preserve_punctuation && u_ispunct(cp)) {
    const int width = u_getIntPropertyValue(cp, UCHAR_EAST_ASIAN_WIDTH);
    if (width == U_EA_WIDE || width == U_EA_FULLWIDTH) return {Fit::kCell, grid.character_pitch, tracking};
  }
  if (grid.characters == WordGrid::Characters::kSpacing)
    return grid.spacing + tracking ? Fit{Fit::kTracking, grid.spacing + tracking} : Fit{};
  const auto width = u_getIntPropertyValue(cp, UCHAR_EAST_ASIAN_WIDTH);
  const bool east_asian = width == U_EA_WIDE || width == U_EA_FULLWIDTH ||
                          &WordFontFamily(run, cp) == &run.east_asian_family;
  return {east_asian ? Fit::kCell : run.UsesComplexStyle(cp) ? Fit::kStartGroup : Fit::kCenterGroup,
          grid.character_pitch, tracking};
}

void DrawUnderlinePattern(gfx::Canvas& canvas, gfx::Rect box, Run::LinePattern style, bool heavy, SkColor color,
                          const cc::PaintFlags* brush) {
  cc::PaintFlags solid;
  solid.setColor(color);
  solid.setStrokeWidth(1);
  const auto& flags = brush ? *brush : solid;
  using Pattern = Run::LinePattern;
  const int unit = std::max(1, box.height() / 16);
  const int weight = heavy ? 2 * unit : unit;
  const int bottom = box.bottom() - weight;
  if (style == Pattern::kWavy || style == Pattern::kDoubleWave) {
    const int waves = style == Pattern::kDoubleWave ? 2 : 1;
    for (int wave = 0; wave < waves; ++wave) {
      const int baseline = bottom - wave * 3 * unit;
      for (int x = box.x(), y = baseline; x < box.right(); x += 2 * unit) {
        int next = y == baseline ? baseline - 2 * unit : baseline;
        int dx = std::min(2 * unit, box.right() - x);
        for (int stroke = 0; stroke < weight; ++stroke)
          canvas.DrawLine(gfx::Point(x, y + stroke), gfx::Point(x + dx, y + stroke + (next - y) * dx / (2 * unit)), flags);
        y = next;
      }
    }
  } else {
    const int cycle = style == Pattern::kDotDotDash ? 3 : style == Pattern::kDotDash ? 2 : 1;
    for (int x = box.x(), segment = 0; x < box.right(); ++segment) {
      int ink = style == Pattern::kHeavy || style == Pattern::kSolid ? box.width() :
                style == Pattern::kLongDash ? 8 * unit :
                style == Pattern::kDotted || segment % cycle ? unit : 4 * unit;
      canvas.DrawRect(gfx::Rect(x, bottom, std::min(ink, box.right() - x), weight), flags);
      x += ink + 2 * unit;
    }
  }
}

void DrawWordTabLeader(gfx::Canvas& canvas, ParagraphFormat::TabStop::Leader leader,
                       int left, int right, int baseline, int font_size, SkColor color) {
  using Leader = ParagraphFormat::TabStop::Leader;
  if (leader == Leader::kNone || right <= left) return;
  const int unit = std::max(1, font_size / 12);
  if (leader == Leader::kHeavy || leader == Leader::kUnderscore) {
    canvas.FillRect(gfx::Rect(left, baseline + unit, right - left, unit * (leader == Leader::kHeavy ? 2 : 1)), color);
    return;
  }
  const int ink = leader == Leader::kHyphen ? 3 * unit : unit;
  const int y = baseline - (leader == Leader::kDot ? 0 : font_size / 3);
  for (int x = left + unit; x + ink <= right; x += ink + 2 * unit)
    canvas.FillRect(gfx::Rect(x, y, ink, unit), color);
}

char16_t WordEmphasisGlyph(const Run& run) {
  if (run.emphasis == Run::Emphasis::kNone) return 0;
  const auto tag = base::ToLowerASCII(run.east_asian_language.empty() ? run.language : run.east_asian_language);
  const bool traditional = tag.contains("-hant") || tag == "zh-tw" || tag == "zh-hk" || tag == "zh-mo" || tag == "zh-cht";
  const bool korean = tag == "ko" || tag.starts_with("ko-");
  if (run.emphasis == Run::Emphasis::kCircle || (run.emphasis == Run::Emphasis::kComma && (traditional || korean)))
    return traditional ? u'。' : u'○';
  if (run.emphasis == Run::Emphasis::kComma) return u'、';
  return traditional ? u'‧' : korean ? u'˙' : u'．';
}

bool WordCompressiblePunctuation(int32_t cp) {
  const auto width = u_getIntPropertyValue(cp, UCHAR_EAST_ASIAN_WIDTH);
  return u_ispunct(cp) && (width == U_EA_WIDE || width == U_EA_FULLWIDTH || width == U_EA_AMBIGUOUS);
}

std::u16string_view WordHangingPunctuation(const Run& run) {
  // MS-OE376 2.1.56 lists different hanging characters for each language.
  auto tag = base::ToLowerASCII(run.east_asian_language.empty() ? run.language : run.east_asian_language);
  if (tag == "ja" || tag.starts_with("ja-")) return u",.’”、。」』〗），．］｝｡､";
  if (tag == "ko" || tag.starts_with("ko-")) return u"!%),.:;?]}¢°’”′″℃〉》」』〗〕！％），．：；？］｝￠";
  if (tag != "zh" && !tag.starts_with("zh-")) return {};
  if (tag.contains("-hant") || tag == "zh-tw" || tag == "zh-hk" || tag == "zh-mo" || tag == "zh-cht")
    return u"!),.:;?]}’”′、。〉》」』〗〕〞﹚﹜﹞！），．：；？］｝";
  return u"!%),.:;>?]}¢°·ˇ’”‰′″℃∶、。〃〉》」』〗〕〞﹚﹜﹞！＂％＇），．：；？］｝￠";
}

std::pair<bool, bool> WordLineProhibitions(const Run& run, int32_t cp) {
  if (run.strict_japanese_breaks) {
    const int kind = u_getIntPropertyValue(cp, UCHAR_LINE_BREAK);
    return {kind == U_LB_CONDITIONAL_JAPANESE_STARTER || kind == U_LB_NONSTARTER, false};
  }
  if (!run.word_kinsoku) return {};
  const std::array<char16_t, 2> text = U_IS_BMP(cp)
      ? std::array<char16_t, 2>{static_cast<char16_t>(cp), 0}
      : std::array<char16_t, 2>{U16_LEAD(cp), U16_TRAIL(cp)};
  const std::u16string_view character(text.data(), U16_LENGTH(cp));
  return {run.word_kinsoku->first.contains(character), run.word_kinsoku->second.contains(character)};
}

libcr::DocumentBreakOptions ParagraphBreakOptions(const Block& block, base::span<const Run> runs) {
  using Words = libcr::DocumentBreakOptions::Words;
  Words mode = Words::kNormal;
  if (block.break_latin_words && block.mark.drawing_text) mode = Words::kLatin;
  else if (block.break_latin_words) {
    bool korean = std::ranges::any_of(runs, [&](const Run& run) {
      for (int32_t pos = 0, length = run.text.size(); pos < length;) {
        UChar32 c;
        U16_NEXT(run.text, pos, length, c);
        int script = u_getIntPropertyValue(c, UCHAR_SCRIPT);
        if (script == USCRIPT_HANGUL || (script == USCRIPT_HAN && (run.korean_language || block.mark.korean_language))) return true;
      }
      return false;
    });
    mode = korean ? Words::kKorean : Words::kSpaceDelimited;
  }
  libcr::DocumentBreakOptions options{mode, block.relax_east_asian_breaks, block.HangsPunctuation(), block.kinsoku};
  size_t run_offset = 0;
  for (const auto& run : runs) {
    if (run.word_kinsoku || run.strict_japanese_breaks) {
      for (int32_t at = 0, length = run.text.size(); at < length;) {
        const int32_t start = at;
        UChar32 cp;
        U16_NEXT(run.text, at, length, cp);
        auto [before, after] = WordLineProhibitions(run, cp);
        if (before) options.prohibited_breaks.push_back(run_offset + start);
        if (after) options.prohibited_breaks.push_back(run_offset + at);
      }
    }
    run_offset += run.text.size();
  }
  if (block.HangsPunctuation() && !block.mark.drawing_text) {
    options.hang_punctuation = false;
    size_t offset = 0;
    for (const auto& run : runs) {
      const auto marks = WordHangingPunctuation(run);
      if (!marks.empty()) {
        for (size_t i = 0; i < run.text.size(); ++i)
          if (marks.contains(run.text[i])) options.hanging_breaks.push_back(offset + i + 1);
      }
      offset += run.text.size();
    }
  }
  options.hyphen_zone = block.hyphen_zone;
  options.consecutive_hyphen_limit = block.consecutive_hyphen_limit;
  if (block.fragment_hyphens) options.hyphens = *block.fragment_hyphens;
  else if (block.auto_hyphenation && !block.suppress_hyphens) {
    std::u16string span;
    size_t start = 0;
    std::string_view language;
    auto flush = [&] {
      for (size_t point : libcr::DocumentHyphens(span, language, block.hyphenate_caps)) options.hyphens.push_back(start + point);
      start += span.size();
      span.clear();
    };
    size_t picture = 0;
    for (size_t i = 0; i < runs.size(); ++i) {
      const auto& run = runs[i];
      const auto& tag = run.language.empty() ? block.mark.language : run.language;
      if (tag != language || (picture < block.pictures.size() && block.pictures[picture].before_run == i)) flush();
      while (picture < block.pictures.size() && block.pictures[picture].before_run <= i) ++picture;
      language = tag;
      span += run.text;
    }
    flush();
  }
  return options;
}

bool StyleRuns(gfx::RenderText* render, const Block& block, base::span<const Run> runs, TabLeaders* leaders,
               const gfx::BreakList<double>* font_scales) {
  render->SetDisplayCharacterReplacement(block.yen_for_backslash ? std::optional(std::pair{u'\\', u'\u00a5'}) : std::nullopt);
  render->SetTypefaceResolver(block.embedded_fonts ? base::BindRepeating(&WordFonts::Match, block.embedded_fonts) :
                                                       gfx::RenderText::TypefaceResolver());
  auto breaks = ParagraphBreakOptions(block, runs);
  if (block.mark.drawing_text || block.HangsPunctuation())
    render->set_clip_to_display_rect(!breaks.hang_punctuation && breaks.hanging_breaks.empty());
  if (block.shape_horizontal_overflow) {
    render->SetWordWrapBehavior(block.break_latin_words ? gfx::WRAP_LONG_WORDS : gfx::IGNORE_LONG_WORDS);
    render->set_clip_to_display_rect(!*block.shape_horizontal_overflow);
  }
  if (block.slide_rtl.has_value()) libcr::SetDocumentTextDirection(*render, *block.slide_rtl);
  else if (!block.mark.drawing_text) libcr::SetDocumentTextDirection(*render, block.bidi);
  const int pixels = block.line < 0 ? 0 : std::max(1, base::ClampRound(block.line / 15.0));
  int minimum = block.line_rule == ParagraphFormat::LineRule::kAtLeast ? pixels : 0;
  for (const auto& run : runs) {
    if (run.emphasis != Run::Emphasis::kNone && !run.text.empty()) {
      const int size = run.size ? run.size : render->font_list().GetFontSize();
      minimum = std::max(minimum, render->font_list().GetHeight() + size);
    }
  }
  render->SetMinLineHeight(minimum);
  const double line_spacing_factor = block.line >= 0 && block.line_rule == ParagraphFormat::LineRule::kAuto ? block.line / 240.0 : 1.0;
  using Alignment = gfx::RenderText::RunAlignment;
  const auto& align = block.slide_font_alignment;
  const bool vertical = block.slide_direction != Block::TextDirection::kHorizontal;
  auto alignment = align == "t" ? Alignment::kTop : align == "b" ? Alignment::kBottom :
      align == "ctr" || ((align.empty() || align == "auto") && vertical) ? Alignment::kCenter : Alignment::kBaseline;
  if (!block.mark.drawing_text) {
    using Align = ParagraphFormat::TextAlignment;
    if (block.text_alignment == Align::kTop) alignment = Alignment::kTop;
    if (block.text_alignment == Align::kCenter) alignment = Alignment::kCenter;
    if (block.text_alignment == Align::kBottom) alignment = Alignment::kBottom;
  }
  render->SetLineSpacing(std::max(0.0, line_spacing_factor - block.slide_line_reduction),
                         block.line_rule == ParagraphFormat::LineRule::kExact ? pixels : 0,
                         block.snap_lines ? block.word_grid.line_pitch : 0, alignment, block.slide_compatible_spacing);
  render->SetFirstLineIndent(block.mark.drawing_text && (block.slide_bullet_image || !block.list_marker.text.empty()) ? 0 : FirstIndent(block));
  libcr::ApplyDocumentTabWidths(*render, WordTabWidths(block, runs, {}, leaders));
  std::map<size_t, float> rises, descents;
  float last_descent = 0;
  std::vector<gfx::Range> rtl_ranges;
  std::map<size_t, int> ligature_modes;
  int previous_ligatures = -1;
  std::map<size_t, std::optional<bool>> contextual_alternates;
  std::optional<bool> previous_alternates;
  using NumericForm = gfx::RenderText::NumericForm;
  std::map<size_t, NumericForm> number_forms;
  std::map<size_t, uint32_t> stylistic_sets;
  uint32_t previous_sets = 0;
  NumericForm previous_form = NumericForm::kDefault;
  using NumericSpacing = gfx::RenderText::NumericSpacing;
  std::map<size_t, NumericSpacing> number_modes;
  NumericSpacing previous_spacing_mode = NumericSpacing::kDefault;
  std::map<size_t, gfx::RenderText::CellSpacing> cells;
  std::map<size_t, float> leading_candidates;
  gfx::RenderText::CellSpacing previous_spacing;
  float previous_rise = 0;
  bool has_bold = false;
  auto set_family = [render](const std::string& family, const gfx::Range& range) {
    render->ApplyFontFamily(family, range);
  };
  size_t offset = 0;
  std::vector<size_t> justified_breaks;
  for (const auto& run : runs) {
    if (block.justify_soft_breaks && block.alignment == "both" && !run.hard_page_break && !run.column_break) {
      for (auto at = run.text.find(u'\n'); at != run.text.npos; at = run.text.find(u'\n', at + 1))
        justified_breaks.push_back(offset + at);
    }
    gfx::Range range(offset, offset + run.text.size());
    if (!range.is_empty()) {
      if (run.rtl) {
        int32_t before = -1, after = -1, at = offset;
        const auto& text = render->text();
        if (at > 0 && offset <= text.size()) U16_PREV(text, 0, at, before);
        at = range.end();
        if (range.end() < text.size()) U16_NEXT(text, at, static_cast<int32_t>(text.size()), after);
        for (auto span : WordRtlRanges(run, run.text, before, after))
          rtl_ranges.emplace_back(offset + span.start(), offset + span.end());
      }
      int32_t start = 0;
      const std::string* family = nullptr;
      bool complex = false, underline = false, punctuation = false;
      auto apply = [&](int32_t end) {
        const gfx::Range span(offset + start, offset + end);
        const bool bold = complex ? run.complex_bold : run.bold;
        const bool italic = complex ? run.complex_italic : run.italic;
        const int natural = complex && run.complex_half_points ?
            std::clamp((run.complex_half_points * 2 + 1) / 3, 1, 512) : run.size;
        const int size = natural ? std::max(1, base::ClampRound(natural * block.slide_font_scale)) : 0;
        const int actual_size = size ? size : render->font_list().GetFontSize();
        const float rise = run.baseline_rise + run.word_position * (2.f / 3) / actual_size;
        if (rise != previous_rise) rises[span.start()] = previous_rise = rise;
        const int half_points = complex && run.complex_half_points ? run.complex_half_points : run.half_points;
        const double points100 = run.slide_font_hundredths ? run.slide_font_hundredths * block.slide_font_scale :
                                 half_points ? half_points * 50 : actual_size * 75;
        render->ApplyStyle(gfx::TEXT_STYLE_DISABLE_KERNING, punctuation || points100 < run.kerning_threshold, span);
        const auto& resolved = block.embedded_fonts ? block.embedded_fonts->ResolveFamily(*family) : *family;
        set_family(resolved, span);
        if (block.embedded_fonts && block.embedded_fonts->Match(*family, bold, italic)) {
          render->ApplyWeight(bold ? gfx::Font::Weight::BOLD : gfx::Font::Weight::NORMAL, span);
          render->ApplyStrokeWidth(0, span);
        } else libcr::ApplyDocumentTextWeight(*render, span, resolved, bold, italic, size, set_family);
        render->ApplyStyle(gfx::TEXT_STYLE_ITALIC, italic, span);
        render->ApplyStyle(gfx::TEXT_STYLE_UNDERLINE, underline, span);
        render->ApplyFontSizeOverride(size, span);
        if (font_scales) {
          for (size_t pos = span.start(); pos < span.end();) {
            auto scale = font_scales->GetBreak(pos);
            auto piece = font_scales->GetRange(scale).Intersect(span);
            if (!piece.IsValid() || piece.is_empty()) break;
            if (scale->second != 1)
              render->ApplyFontSizeOverride(std::clamp(base::ClampRound(actual_size * scale->second), 1, 4096), piece);
            pos = piece.end();
          }
        }
        has_bold |= bold;
      };
      std::map<std::string_view, bool> fixed_pitch;
      const bool custom_underline = block.trim_underlined_spaces && run.text.contains(u' ');
      const int32_t length = static_cast<int32_t>(run.text.size());
      const bool compress_leading = block.compress_start_punctuation && !(block.word_grid.preserve_punctuation && run.snap_to_grid) && !WordHangingPunctuation(run).empty();
      const bool combine = run.kumimoji && block.slide_direction == Block::TextDirection::kEastAsian;
      int group = 0;
      for (int32_t pos = 0; pos < length;) {
        int32_t begin = pos;
        UChar32 cp;
        U16_NEXT(run.text, pos, length, cp);
        if (compress_leading && WordCompressiblePunctuation(cp))
          leading_candidates.emplace(offset + begin, .5f * (run.size ? run.size : render->font_list().GetFontSize()));
        if (block.StackedWordArt()) {
          const float em = run.size ? std::max(1, base::ClampRound(run.size * block.slide_font_scale)) : render->font_list().GetFontSize();
          const gfx::RenderText::CellSpacing cell{gfx::RenderText::CellSpacing::kCell, em};
          if (cell != previous_spacing) cells[offset + begin] = previous_spacing = cell;
        } else if (combine && cp >= '0' && cp <= '9') {
          if (!begin || run.text[begin-1] < u'0' || run.text[begin-1] > u'9') group = offset + begin + 1;
          const int em = run.size ? std::max(1, base::ClampRound(run.size * block.slide_font_scale)) : render->font_list().GetFontSize();
          const gfx::RenderText::CellSpacing cell{gfx::RenderText::CellSpacing::kFitWidth, static_cast<float>(em), 0, group};
          if (cell != previous_spacing) cells[offset + begin] = previous_spacing = cell;
        } else if (run.fit_text || run.tracking || previous_spacing.mode || block.word_grid.characters != WordGrid::Characters::kNone ||
            block.auto_space_latin || block.auto_space_digits || block.balance_space_width || block.compression != ParagraphFormat::Compression::kNone) {
          int32_t look = offset + pos, next = -1;
          const int32_t end = render->text().size();
          if (look < end) U16_NEXT(render->text(), look, end, next);
          auto cell = WordCellSpacing(block, run, cp, next, run.size ? run.size : render->font_list().GetFontSize(), fixed_pitch);
          if (cell != previous_spacing) cells[offset + begin] = previous_spacing = cell;
        }
        const auto& slot = WordFontFamily(run, cp);
        const auto* next = slot.empty() ? &run.family : &slot;
        const bool next_complex = run.UsesComplexStyle(cp);
        const int run_pixels = next_complex && run.complex_half_points ? (2 * run.complex_half_points + 1) / 3 :
                               run.size ? run.size : render->font_list().GetFontSize();
        const float descent = WordUnderlineDescent(block, run, cp, run_pixels);
        if (descent != last_descent) descents[offset + begin] = last_descent = descent;
        const bool next_underline = !run.underline_color && !run.HasUnderlineBrush() && ((run.underline == Run::Underline::kSingle && run.slide_underline == Run::LinePattern::kSolid && !custom_underline) ||
            (run.underline == Run::Underline::kWords && !u_isUWhiteSpace(cp)));
        const bool next_punctuation = run.no_punctuation_kerning && u_ispunct(cp);
        if (next != family || next_complex != complex || next_underline != underline || punctuation != next_punctuation) {
          if (family) apply(begin);
          family = next;
          complex = next_complex;
          punctuation = next_punctuation;
          underline = next_underline;
          start = begin;
        }
      }
      apply(length);
      render->ApplyBaselineStyle(run.endnote_mark || run.footnote_mark || run.baseline == Run::Baseline::kSuperscript ?
          gfx::BaselineStyle::kSuperscript : run.baseline == Run::Baseline::kSubscript ?
          gfx::BaselineStyle::kSubscript : gfx::BaselineStyle::kNormalBaseline, range);
      const auto form = run.numeric_form == Run::NumericForm::kLining ? NumericForm::kLining :
                        run.numeric_form == Run::NumericForm::kOldStyle ? NumericForm::kOldStyle : NumericForm::kDefault;
      if (previous_sets != run.stylistic_sets) stylistic_sets[offset] = previous_sets = run.stylistic_sets;
      if (run.contextual_alternates != previous_alternates)
        contextual_alternates[offset] = previous_alternates = run.contextual_alternates;
      if (form != previous_form) number_forms[offset] = previous_form = form;
      const auto mode = run.numeric_spacing == Run::NumericSpacing::kProportional ? NumericSpacing::kProportional :
                        run.numeric_spacing == Run::NumericSpacing::kTabular ? NumericSpacing::kTabular : NumericSpacing::kDefault;
      if (mode != previous_spacing_mode) number_modes[offset] = previous_spacing_mode = mode;
      const int ligatures = block.StackedWordArt() ? 0 : run.ligatures ? static_cast<int>(*run.ligatures) : -1;
      if (ligatures != previous_ligatures) ligature_modes[offset] = previous_ligatures = ligatures;
      render->ApplyStyle(gfx::TEXT_STYLE_SMALL_CAPS, run.small_caps && !run.all_caps, range);
      render->ApplyStyle(gfx::TEXT_STYLE_ALL_CAPS, run.all_caps, range);
      render->ApplyStyle(gfx::TEXT_STYLE_STRIKE, run.strike, range);
      if (run.rgb) render->ApplyColor(run.TextColor(), range);
    }
    offset += run.text.size();
  }
  std::map<size_t, gfx::RenderText::CellSpacing> normal_spacing;
  if (!leading_candidates.empty()) normal_spacing = cells;
  libcr::ApplyDocumentTextLayout(*render, block.alignment == "both", block.continues_paragraph, std::move(rises),
                                 block.wrap_text_in_shape, std::move(cells),
                                 std::move(breaks), std::move(justified_breaks), std::move(ligature_modes),
                                 std::move(rtl_ranges), std::move(descents), std::move(number_modes), std::move(number_forms),
                                 std::move(stylistic_sets), std::move(contextual_alternates));
  if (!leading_candidates.empty()) {
    // Removing side bearings can pull another character onto this line. Work
    // from the actual shaped starts, retaining all other per-run spacing.
    std::vector<size_t> previous;
    for (int pass = 0; pass < 8; ++pass) {
      std::vector<size_t> starts;
      for (size_t i = 0, count = render->GetNumLines(); i < count; ++i) {
        const size_t pos = render->GetTextIndexOfLine(i);
        if (leading_candidates.contains(pos)) starts.push_back(pos);
      }
      if (starts == previous) break;
      previous = starts;
      auto spacing = normal_spacing;
      for (size_t pos : starts) {
        auto it = normal_spacing.upper_bound(pos);
        auto old = it == normal_spacing.begin() ? gfx::RenderText::CellSpacing{} : std::prev(it)->second;
        if (old.mode != gfx::RenderText::CellSpacing::kNone && old.mode != gfx::RenderText::CellSpacing::kTracking) continue;
        spacing.try_emplace(pos + 1, old);
        spacing[pos] = {gfx::RenderText::CellSpacing::kTrimSideBearings, leading_candidates.at(pos), old.size};
      }
      render->SetCellSpacing(std::move(spacing));
    }
  }
  return has_bold;
}

int WordSpacingPixels(const Block& block, bool before, const gfx::FontList* fallback) {
  const int hundredths = before ? block.before_lines : block.after_lines;
  if (before ? block.auto_before : block.auto_after) {
    if (block.fixed_auto_spacing) return base::ClampRound((before ? 5. : 10.) * 96 / 72);
    // The default HTML paragraph margin is one em.
    return BlockFontSize(block, fallback);
  }
  if (!hundredths)
    return before ? block.space_before : block.space_after;
  double height = BlockFont(block, fallback).GetHeight();
  if (block.line >= 0) {
    if (block.line_rule == ParagraphFormat::LineRule::kExact) height = block.line / 15.;
    else if (block.line_rule == ParagraphFormat::LineRule::kAtLeast) height = std::max(height, block.line / 15.);
    else height *= block.line / 240.;
  }
  if (block.snap_lines && block.line_rule != ParagraphFormat::LineRule::kExact && block.word_grid.line_pitch > 0)
    height = std::ceil(height / block.word_grid.line_pitch) * block.word_grid.line_pitch;
  return std::clamp(base::ClampRound(std::max(1., height) * hundredths / 100.), 0, 32000);
}

namespace {
bool SameTextFrame(const Block& left, const Block& right) {
  return left.frame == right.frame || (left.frame && right.frame && *left.frame == *right.frame);
}

bool AdjacentWordParagraphs(const Block& left, const Block& right) {
    return !right.page_break && !right.starts_footnote && left.section == right.section &&
           left.table_id == right.table_id && left.inserted_table == right.inserted_table &&
           left.row == right.row && left.column == right.column && !left.ends_section &&
           !left.floating_text && !right.floating_text && SameTextFrame(left, right);
}

bool JoinedByStyleSeparator(const Block& left, const Block& right) {
  return left.mark.special_vanish && left.mark.hidden && left.body_paragraph && right.body_paragraph &&
         !left.frame && !right.frame && AdjacentWordParagraphs(left, right);
}

bool JoinedBorder(const Block& left, const Block& right) {
  return left.paragraph_borders && right.paragraph_borders && AdjacentWordParagraphs(left, right) &&
         (left.paragraph_borders == right.paragraph_borders || *left.paragraph_borders == *right.paragraph_borders);
}

int BorderThickness(const ParagraphBorder& border) {
  if (border.edge.kind == CellBorder::kAbsent || border.edge.kind == CellBorder::kNil) return 0;
  return std::max(1, base::ClampCeil(border.edge.eighth_points / 6.));
}

int BorderInset(const ParagraphBorder& border, bool between = false) {
  const int width = BorderThickness(border);
  return width ? width + (between ? 0 : base::ClampRound(border.space * 4 / 3.)) : 0;
}
gfx::Insets CellMargins(const OfficeDocument& doc, size_t index) {
  const auto& block = doc.blocks[index];
  auto margins = block.cell_margins;
  if (block.column >= 0) {
    auto same_cell = [&](const Block& other) {
      return block.table_id == other.table_id && block.inserted_table == other.inserted_table &&
             block.row == other.row && block.column == other.column;
    };
    if (index && same_cell(doc.blocks[index - 1])) margins.set_top(0);
    if (index + 1 < doc.blocks.size() && same_cell(doc.blocks[index + 1])) margins.set_bottom(0);
  }
  return margins;
}
}  // namespace

gfx::Insets WordParagraphSpacing(base::span<const Block> blocks, size_t index) {
  const auto& block = blocks[index];
  int before = WordSpacingPixels(block, true), after = WordSpacingPixels(block, false);
  if (index && AdjacentWordParagraphs(blocks[index - 1], block)) {
    const auto& prev = blocks[index - 1];
    const bool same = prev.style == block.style;
    const int previous_after = same && prev.contextual_spacing ? 0 : WordSpacingPixels(prev, false);
    before = same && block.contextual_spacing ? 0 : std::max(0, before - previous_after);
  }
  if (index + 1 < blocks.size() && AdjacentWordParagraphs(block, blocks[index + 1]) &&
      block.contextual_spacing && block.style == blocks[index + 1].style) after = 0;
  if (index && JoinedByStyleSeparator(blocks[index - 1], block)) before = 0;
  if (index + 1 < blocks.size() && JoinedByStyleSeparator(block, blocks[index + 1])) after = 0;
  return gfx::Insets::TLBR(before, 0, after, 0);
}

gfx::Insets WordInsets(const OfficeDocument& doc, size_t index) {
  const auto& block = doc.blocks[index];
  const auto spacing = WordParagraphSpacing(doc.blocks, index);
  auto insets = gfx::Insets::TLBR(spacing.top(), ParagraphTextLeft(block),
                                  spacing.bottom(), WordSideIndent(block, true));
  if (block.paragraph_borders && !block.floating_text) {
    const auto& edges = *block.paragraph_borders;
    if (block.row >= 0) {
      insets.set_left(insets.left() + BorderInset(edges[0]));
      insets.set_right(insets.right() + BorderInset(edges[1]));
    }
    if (!index || !JoinedBorder(doc.blocks[index - 1], block))
      insets.set_top(insets.top() + BorderInset(edges[2]));
    const bool joined = index + 1 < doc.blocks.size() && JoinedBorder(block, doc.blocks[index + 1]);
    insets.set_bottom(insets.bottom() + BorderInset(edges[joined ? 4 : 3], joined));
  }
  if (block.cell_direction == Block::CellDirection::kHorizontal) insets += CellMargins(doc, index);
  else {
    const bool down = block.cell_direction != Block::CellDirection::kUp;
    const auto& m = block.cell_margins;
    auto logical = down ? gfx::Insets::TLBR(m.right(), m.top(), m.left(), m.bottom())
                        : gfx::Insets::TLBR(m.left(), m.bottom(), m.right(), m.top());
    auto same_cell = [&](const Block& other) {
      return block.table_id == other.table_id && block.inserted_table == other.inserted_table &&
             block.row == other.row && block.column == other.column;
    };
    if (block.cell_direction == Block::CellDirection::kDownLeftToRight)
      logical = gfx::Insets::TLBR(m.left(), m.top(), m.right(), m.bottom());
    if (index && same_cell(doc.blocks[index - 1])) logical.set_top(0);
    if (index + 1 < doc.blocks.size() && same_cell(doc.blocks[index + 1])) logical.set_bottom(0);
    insets += logical;
  }
  return insets;
}

gfx::Rect FloatingPicture::Bounds(const WordSection& section, int64_t number, gfx::Rect column, int anchor_y, bool table_cell) const {
  const int left = section.LeftMargin(number);
  column.Offset(left - section.margin_left, 0);
  auto position = [&](const Axis& axis, int start, int length, int extent) {
    if (axis.align == "center") return start + (length - extent) / 2;
    if (axis.align == "right" || axis.align == "bottom" ||
        (axis.align == "outside" && number % 2) || (axis.align == "inside" && !(number % 2)))
      return start + length - extent;
    return start + axis.offset;
  };
  int x = column.x(), w = column.width();
  if (horizontal.relative == "page") { x = 0; w = section.paper_width; }
  if (horizontal.relative == "margin") { x = left; w = section.paper_width - left - section.RightMargin(number); }
  int y = anchor_y, h = 0;
  if (vertical.relative == "page") { y = 0; h = section.paper_height; }
  if (vertical.relative == "margin") { y = section.margin_top; h = section.paper_height - y - section.margin_bottom; }
  if (table_cell && layout_in_cell) {
    x = column.x();
    w = column.width();
    y = column.y();
    h = column.height();
  }
  const auto size = relative_size.Resolve(section, number, image.size);
  return {position(horizontal, x, w, size.width()), position(vertical, y, h, size.height()),
          size.width(), size.height()};
}

std::u16string PageFieldText(const Run& run, const WordPageNumber& page, size_t count,
                             const std::map<std::string, WordBookmarkReference>& references, const WordListNumber* source) {
  auto number_format = [](WordFieldNumber kind) -> std::string_view {
    switch (kind) {
      case WordFieldNumber::kDefault: return {};
      case WordFieldNumber::kArabic: return "decimal";
      case WordFieldNumber::kOrdinal: return "ordinal";
      case WordFieldNumber::kUpperRoman: return "upperRoman";
      case WordFieldNumber::kUpperLetter: return "upperLetter";
      case WordFieldNumber::kLowerLetter: return "lowerLetter";
      case WordFieldNumber::kLowerRoman: return "lowerRoman";
    }
    return {};
  };
  const auto format = number_format(run.field_number);
  auto page_text = [&run](const WordPageNumber& number, std::string_view picture) {
    return picture.empty() ? number.label : number.chapter_prefix + WordNumber(number.value, picture, run.language);
  };
  if (run.property_result && run.property_result->condition && run.property_result->condition->UsesPage()) {
    const auto& condition = *run.property_result->condition;
    auto resolve = [&](const WordPropertyField::Condition::Operand& operand) -> std::optional<std::u16string> {
      using Page = WordPropertyField::Condition::Operand::Page;
      if (operand.date) return operand.date->FormatClock(base::Time::Now());
      if (operand.page == Page::kNumber) return page_text(page, number_format(operand.format));
      if (operand.page == Page::kSection) return WordNumber(page.section_number, number_format(operand.format), run.language);
      if (operand.page == Page::kSectionPages) {
        if (!page.section_pages) return {};
        return WordNumber(page.section_pages, number_format(operand.format), run.language);
      }
      if (operand.page == Page::kCount) return WordNumber(count, number_format(operand.format), run.language);
      if (!operand.quoted) {
        if (run.assigned_condition) {
          const auto& value = (*run.assigned_condition)[&operand == &condition.left ? 0 : 1];
          if (value) return *value;
        }
        auto it = references.find(operand.value);
        if (it != references.end()) return it->second.text;
        if (operand.bookmark) return {};
      }
      return base::UTF8ToUTF16(operand.value);
    };
    const auto left = resolve(condition.left), right = resolve(condition.right);
    if (left && right) {
      static const base::NoDestructor<WordFieldLocale> locale;
      return run.property_result->ResultSlice(run, condition.Choose(*left, *right, *locale));
    }
  }
  if (run.sequence_result) return *run.sequence_result;
  if (run.field_code == "SECTION") return WordNumber(page.section_number, format, run.language);
  if (run.field_code == "SECTIONPAGES") {
    if (!page.section_pages) return run.text;
    if (!run.page_number_picture.empty())
      return OfficeDocument::FormatNumberCode(page.section_pages, run.page_number_picture, false).value_or(run.text);
    return WordNumber(page.section_pages, format, run.language);
  }
  if (run.field_code == "PAGE" || run.field_code == "NUMPAGES") {
    const bool current = run.field_code == "PAGE";
    if (!run.page_number_picture.empty()) {
      auto formatted = OfficeDocument::FormatNumberCode(current ? page.value : count, run.page_number_picture, false);
      if (!formatted) return run.text;
      return current ? page.chapter_prefix + *formatted : *formatted;
    }
    return current ? page_text(page, format) : WordNumber(count, format, run.language);
  }
  if (run.text_reference) {
    const auto& cached = run.word_field_cache ? *run.word_field_cache : run.text;
    auto it = references.find(run.field_target);
    if (it == references.end() && !run.assigned_reference) return cached;
    std::u16string relative;
    std::u16string_view text;
    if (run.note_reference && !it->second.note_mark) return cached;
    if (run.assigned_reference) text = *run.assigned_reference;
    else if (run.relative_page_source) {
      const auto& target = it->second;
      const auto position = *run.relative_page_source;
      if (!page.header && target.position <= position && target.end_position && position < *target.end_position) {
        relative = l10n_util::GetStringUTF16(IDS_CROFFICE_BOOKMARK_SELF_REFERENCE);
      } else {
        const bool has_pages = page.physical_page != SIZE_MAX && target.page.physical_page != SIZE_MAX;
        if (page.header && !has_pages) return cached;
        const bool above = has_pages && target.page.physical_page != page.physical_page ?
            target.page.physical_page < page.physical_page : page.header ? !*page.header : target.position <= position;
        if (run.reference_number != Run::ReferenceNumber::kText) {
          if (!target.number) return cached;
          relative = target.number->ReferenceText(run.reference_number, source);
          if (!relative.empty()) relative += u' ';
        }
        relative += l10n_util::GetStringUTF16(above ? IDS_CROFFICE_PAGEREF_ABOVE : IDS_CROFFICE_PAGEREF_BELOW);
      }
      text = relative;
    } else if (run.note_reference) {
      text = *it->second.note_mark;
    } else if (run.reference_number == Run::ReferenceNumber::kText) {
      if (!it->second.text) return cached;
      text = *it->second.text;
    } else {
      const auto& target = it->second.number;
      if (!target) return cached;
      text = target->ReferenceText(run.reference_number, source);
    }
    return run.ReferenceSlice(text);
  }
  if (run.field_code == "continuation")
    return run.field_target.empty() || references.contains(run.field_target) ? std::u16string() : run.text;
  if (run.field_code == "PAGEREF") {
    auto it = references.find(run.field_target);
    if (it == references.end()) return run.text;
    const auto& target = it->second;
    if (!run.relative_page_source) return page_text(target.page, format);
    if (page.physical_page == SIZE_MAX || target.page.physical_page == SIZE_MAX) return run.text;
    if (page.physical_page != target.page.physical_page)
      return l10n_util::GetStringFUTF16(IDS_CROFFICE_PAGEREF_ON_PAGE, page_text(target.page, format));
    const bool above = page.header ? !*page.header : target.position <= *run.relative_page_source;
    return l10n_util::GetStringUTF16(above ? IDS_CROFFICE_PAGEREF_ABOVE : IDS_CROFFICE_PAGEREF_BELOW);
  }
  return run.text;
}

namespace {

std::unique_ptr<gfx::RenderText> MakeText(const Block& block) {
  auto text = gfx::RenderText::CreateRenderText();
  text->SetFontList(BlockFont(block));
  text->SetCursorEnabled(false);
  text->SetMultiline(true);
  text->SetWordWrapBehavior(gfx::WRAP_LONG_WORDS);
  text->SetVerticalAlignment(gfx::ALIGN_TOP);
  text->SetHorizontalAlignment((block.DisplayAlignment() == "right" || (block.alignment == "both" && block.bidi)) ? gfx::ALIGN_RIGHT :
                               block.DisplayAlignment() == "center" ? gfx::ALIGN_CENTER : gfx::ALIGN_LEFT);
  text->SetText(block.Text());
  text->SetColor(color_utils::IsDark(SK_ColorBLACK | block.ParagraphPaper()) ? SK_ColorWHITE : SK_ColorBLACK);
  StyleRuns(text.get(), block, block.runs);
  return text;
}

}  // namespace

gfx::Rect WordMarkerBounds(const Block& block) {
  Block marker;
  marker.word_grid = block.word_grid;
  marker.kinsoku = block.kinsoku;
  marker.break_latin_words = block.break_latin_words;
  marker.relax_east_asian_breaks = block.relax_east_asian_breaks;
  marker.hang_punctuation = block.hang_punctuation;
  marker.compress_start_punctuation = block.compress_start_punctuation;
  marker.auto_space_latin = block.auto_space_latin;
  marker.auto_space_digits = block.auto_space_digits;
  marker.compression = block.compression;
  marker.balance_space_width = block.balance_space_width;
  marker.embedded_fonts = block.embedded_fonts;
  marker.yen_for_backslash = block.yen_for_backslash;
  marker.page_rgb = block.page_rgb;
  marker.bidi = block.bidi;
  marker.slide_rtl = block.slide_rtl;
  marker.mark.drawing_text = block.mark.drawing_text;
  marker.space_for_underline = block.space_for_underline;
  marker.text_alignment = block.text_alignment;
  marker.split_page_break_mark = block.split_page_break_mark;
  marker.trim_underlined_spaces = block.trim_underlined_spaces;
  marker.justify_soft_breaks = block.justify_soft_breaks;
  marker.snap_lines = block.snap_lines;
  marker.runs.push_back(block.list_marker);
  if (block.list_suffix == "space") marker.runs.front().text += u' ';
  auto render = MakeText(marker);
  render->SetDisplayRect(gfx::Rect(0, 0, 32000, 32000));
  const auto size = block.word_bullet_image ? block.word_bullet_image->Bounds() : render->GetStringSize();
  int x = WordSideIndent(block, false) + RawFirstIndent(block);
  if (block.list_alignment == "right") x -= size.width();
  if (block.list_alignment == "center") x -= size.width() / 2;
  return gfx::Rect(x, 0, size.width(), size.height());
}

void FitWordCellText(gfx::RenderText& text, int width) {
  if (width <= 0 || text.text().empty()) return;
  using Fit = gfx::RenderText::CellSpacing;
  std::map<size_t, Fit> spacing;
  size_t start = 0;
  while (start < text.text().size()) {
    const int indent = start ? -std::min(0, text.first_line_indent()) : std::max(0, text.first_line_indent());
    spacing[start] = {Fit::kFitWidth, static_cast<float>(std::max(1, width - indent))};
    const size_t end = text.text().find(u'\n', start);
    if (end == std::u16string::npos) break;
    spacing[end] = {};
    start = end + 1;
  }
  text.SetCellSpacing(std::move(spacing));
}

WordFieldLayout::WordFieldLayout(const Block& block, std::vector<Run> runs) : tab_(block.cell_fit_text ? 0 : block.right_tab), fit_cell_(block.cell_fit_text),
    grid_pitch_(block.adjust_right_indent ? block.word_grid.character_pitch : 0) {
  size_t tab_count = 0;
  for (const auto& run : runs) tab_count += std::ranges::count(run.text, u'\t');
  if (tab_count != 1) tab_ = 0;
  Block left, right;
  left.shape_horizontal_overflow = right.shape_horizontal_overflow = block.shape_horizontal_overflow;
  left.wrap_text_in_shape = right.wrap_text_in_shape = block.wrap_text_in_shape;
  left.tabs = block.tabs;
  left.paragraph_fill = right.paragraph_fill = WordShading{block.ParagraphPaper()};
  left.default_tab = block.default_tab;
  left.decimal_symbol = block.decimal_symbol;
  left.left_indent = WordSideIndent(block, false);
  left.alignment = block.alignment;
  left.continues_paragraph = block.continues_paragraph;
  left.bidi = right.bidi = block.bidi;
  left.first_indent = FirstIndent(block);
  left.line = right.line = block.line;
  left.line_rule = right.line_rule = block.line_rule;
  left.snap_lines = right.snap_lines = block.snap_lines;
  left.word_grid = right.word_grid = block.word_grid;
  left.embedded_fonts = right.embedded_fonts = block.embedded_fonts;
  left.yen_for_backslash = right.yen_for_backslash = block.yen_for_backslash;
  left.page_rgb = right.page_rgb = block.page_rgb;
  left.hyphen_zone = right.hyphen_zone = block.hyphen_zone;
  left.consecutive_hyphen_limit = right.consecutive_hyphen_limit = block.consecutive_hyphen_limit;
  left.auto_hyphenation = right.auto_hyphenation = block.auto_hyphenation;
  left.suppress_hyphens = right.suppress_hyphens = block.suppress_hyphens;
  left.hyphenate_caps = right.hyphenate_caps = block.hyphenate_caps;
  left.kinsoku = right.kinsoku = block.kinsoku;
  left.break_latin_words = right.break_latin_words = block.break_latin_words;
  left.relax_east_asian_breaks = right.relax_east_asian_breaks = block.relax_east_asian_breaks;
  left.hang_punctuation = right.hang_punctuation = block.hang_punctuation;
  left.compress_start_punctuation = right.compress_start_punctuation = block.compress_start_punctuation;
  left.auto_space_latin = right.auto_space_latin = block.auto_space_latin;
  left.auto_space_digits = right.auto_space_digits = block.auto_space_digits;
  left.compression = right.compression = block.compression;
  left.balance_space_width = right.balance_space_width = block.balance_space_width;
  left.space_for_underline = right.space_for_underline = block.space_for_underline;
  left.text_alignment = right.text_alignment = block.text_alignment;
  left.split_page_break_mark = right.split_page_break_mark = block.split_page_break_mark;
  left.trim_underlined_spaces = right.trim_underlined_spaces = block.trim_underlined_spaces;
  left.justify_soft_breaks = right.justify_soft_breaks = block.justify_soft_breaks;
  left.mark = right.mark = block.mark;
  right.alignment = "right";
  auto tab = tab_ ? std::find_if(runs.rbegin(), runs.rend(), [](const Run& r) { return r.text == u"\t"; })
                  : runs.rend();
  const size_t split = tab == runs.rend() ? runs.size() : std::distance(runs.begin(), tab.base()) - 1;
  for (size_t i = 0; i < runs.size(); ++i) {
    if (i < split) left.runs.push_back(std::move(runs[i]));
    if (i > split) right.runs.push_back(std::move(runs[i]));
  }
  if (block.fragment_hyphens) {
    size_t split_at = 0;
    for (const auto& run : left.runs) split_at += run.text.size();
    left.fragment_hyphens.emplace();
    right.fragment_hyphens.emplace();
    for (size_t point : *block.fragment_hyphens) {
      if (point <= split_at) left.fragment_hyphens->push_back(point);
      else if (point > split_at + 1) right.fragment_hyphens->push_back(point - split_at - 1);
    }
  }
  if (left.runs.empty()) left.runs.emplace_back();
  left_ = MakeText(left);
  if (!right.runs.empty()) right_ = MakeText(right);
  if (block.compress_start_punctuation) {
    leading_left_ = std::make_unique<Block>(std::move(left));
    if (right_) leading_right_ = std::make_unique<Block>(std::move(right));
  }
}

WordFieldLayout::~WordFieldLayout() = default;

gfx::Size WordFieldLayout::MeasureSpan(int available, bool natural_width) {
  const int height = Layout(gfx::Rect(0, 0, available, 100000));
  const int width = natural_width && !right_ && left_->GetNumLines() <= 1
                        ? std::clamp(left_->GetStringSize().width(), 1, available) : available;
  return {width, height};
}

int WordFieldLayout::Layout(gfx::Rect area) {
  area.set_width(WordGridTextWidth(area.width(), grid_pitch_));
  if (!right_) {
    left_->SetDisplayRect(area);
    if (leading_left_) StyleRuns(left_.get(), *leading_left_, leading_left_->runs);
    if (fit_cell_) FitWordCellText(*left_, area.width());
    return left_->GetStringSize().height();
  }
  int stop = std::min(tab_, area.width());
  right_->SetDisplayRect(gfx::Rect(area.x(), area.y(), std::max(1, stop), area.height()));
  if (leading_right_) StyleRuns(right_.get(), *leading_right_, leading_right_->runs);
  int label_width = std::min(stop, right_->GetStringSize().width());
  left_->SetDisplayRect(gfx::Rect(area.x(), area.y(), std::max(1, stop - label_width - 4), area.height()));
  if (leading_left_) StyleRuns(left_.get(), *leading_left_, leading_left_->runs);
  int y = left_->GetNumLines() ? left_->GetLineOffset(left_->GetNumLines() - 1).y() : area.y();
  right_->SetDisplayRect(gfx::Rect(area.x() + stop - label_width, y, std::max(1, label_width), area.height()));
  return std::max(left_->GetStringSize().height(), y - area.y() + right_->GetStringSize().height());
}

Block WordFragment(const Block& block, size_t begin, size_t end) {
  Block fragment;
  static_cast<ParagraphFormat&>(fragment) = block;
  fragment.section = block.section;
  fragment.word_grid = block.word_grid;
  fragment.slide_rtl = block.slide_rtl;
  fragment.slide_font_scale = block.slide_font_scale;
  fragment.slide_line_reduction = block.slide_line_reduction;
  fragment.slide_font_alignment = block.slide_font_alignment;
  fragment.slide_direction = block.slide_direction;
  fragment.slide_compatible_spacing = block.slide_compatible_spacing;
  fragment.shape_horizontal_overflow = block.shape_horizontal_overflow;
  fragment.wrap_text_in_shape = block.wrap_text_in_shape;
  fragment.cell_fill = block.cell_fill;
  fragment.rotate_cell_east_asian = block.rotate_cell_east_asian;
  if (!begin) fragment.word_bullet_image = block.word_bullet_image;
  fragment.cell_fit_text = block.cell_fit_text;
  fragment.link_targets = block.link_targets;
  fragment.link_tips = block.link_tips;
  if (begin) { fragment.first_indent = 0; fragment.first_indent_chars.reset(); }
  size_t after_text = block.runs.size();
  while (after_text && block.runs[after_text - 1].text.empty()) --after_text;
  size_t offset = 0, picture = 0;
  for (size_t i = 0; i <= block.runs.size(); ++i) {
    while (picture < block.pictures.size() && block.pictures[picture].before_run == i) {
      if (offset >= begin && (offset < end || (i >= after_text && offset == end))) {
        auto& image = fragment.pictures.emplace_back(block.pictures[picture]);
        image.before_run = fragment.runs.size();
      }
      ++picture;
    }
    if (i == block.runs.size()) break;
    const auto& run = block.runs[i];
    size_t next = offset + run.text.size();
    if (next > begin && offset < end) {
      auto& slice = fragment.runs.emplace_back(run);
      if (slice.ruby || slice.combined || slice.rotated_text) fragment.has_inline_text = true;
      size_t left = std::max(offset, begin) - offset;
      if (slice.text_reference) slice.reference_offset += left;
      slice.text = run.text.substr(left, std::min(end, next) - offset - left);
    }
    offset = next;
  }
  fragment.continues_paragraph = end < offset || block.continues_paragraph;
  if (block.auto_hyphenation && !block.suppress_hyphens) {
    auto& points = fragment.fragment_hyphens.emplace();
    for (size_t point : ParagraphBreakOptions(block, block.runs).hyphens)
      if (point > begin && point <= end) points.push_back(point - begin);
  }
  if (fragment.runs.empty()) { fragment.runs.push_back(block.mark); fragment.runs.back().text.clear(); }
  return fragment;
}

void MeasureInlineParagraph(const Block& block, gfx::Insets insets, int width, int page_height, WordMetrics& result) {
  result.lines.clear();
  result.picture_bounds.clear();
  result.overflow_left = result.overflow_right = 0;
  result.text_width = 0;
  if (block.adjust_right_indent) {
    const int available = width - insets.width();
    insets.set_right(insets.right() + available - WordGridTextWidth(available, block.word_grid.character_pitch));
  }
  result.inline_layout = std::make_shared<WordInlineLayout>(block, insets, width,
      std::max(1, page_height - insets.height()), FirstIndent(block), result);
}

namespace {

const std::vector<WordLine>& MeasureText(const OfficeDocument& doc, const Block& block, gfx::Insets insets,
                                        int width, WordMetrics& result, bool omit_mark = false) {
  if (result.width == width && result.insets == insets && !result.lines.empty()) return result.lines;
  result.width = width;
  result.insets = insets;
  result.lines.clear();
  result.picture_bounds.clear();
  result.inline_layout.reset();
  result.overflow_left = result.overflow_right = 0;
  if (omit_mark && block.pictures.empty() && !block.HasWordMarker() && block.Text().empty()) {
    result.lines.push_back({std::max(1, insets.height()), 0, false});
    return result.lines;
  }
  if (block.UsesInlineLayout()) {
    const auto& section = doc.word_sections[block.section];
    MeasureInlineParagraph(block, insets, width, section.paper_height - section.margin_top - section.margin_bottom, result);
    return result.lines;
  }
  // Generated fields and editable paragraphs use the same font selection and
  // wrapping. Only generated fields substitute the final right-aligned tab.
  bool has_fields = std::ranges::any_of(block.runs, [](const Run& run) { return !run.field_code.empty(); });
  const gfx::Rect area(0, 0, std::max(1, width - insets.width()), 100000);
  std::unique_ptr<gfx::RenderText> body_text;
  std::optional<WordFieldLayout> fields;
  gfx::RenderText* render;
  int measured;
  if (has_fields) {
    auto runs = block.runs;
    for (const auto& [index, value] : result.field_values) runs[index].text = value;
    fields.emplace(block, std::move(runs));
    render = fields->left();
    measured = fields->Layout(area);
  } else {
    body_text = MakeText(block);
    body_text->SetCursorEnabled(true);
    auto text_area = area;
    if (block.adjust_right_indent)
      text_area.set_width(WordGridTextWidth(area.width(), block.word_grid.character_pitch));
    body_text->SetDisplayRect(text_area);
    if (block.compress_start_punctuation) StyleRuns(body_text.get(), block, block.runs);
    if (block.cell_fit_text) FitWordCellText(*body_text, text_area.width());
    render = body_text.get();
    measured = render->GetStringSize().height();
  }
  if (block.shape_horizontal_overflow.value_or(false) || block.HangsPunctuation()) {
    auto measure_overhang = [&](gfx::RenderText* part) {
      if (!part || part->text().empty()) return;
      if (!block.shape_horizontal_overflow.value_or(false) && part->GetContentWidth() <= part->display_rect().width() && !part->first_line_indent()) return;
      for (const auto& rect : part->GetSubstringBounds(gfx::Range(0, part->text().size()))) {
        result.overflow_left = std::max(result.overflow_left, -insets.left() - rect.x());
        result.overflow_right = std::max(result.overflow_right, insets.left() + rect.right() - width);
      }
    };
    measure_overhang(render);
    if (fields) measure_overhang(fields->right());
  }
  size_t count = render->GetNumLines();
  std::vector<size_t> breaks, columns;
  std::map<size_t, Run::Clear> clears;
  size_t offset = 0;
  for (const auto& run : block.runs) {
    if (run.source_break && run.break_clear != Run::Clear::kNone && run.text == u"\n")
      clears.emplace(offset + 1, run.break_clear);
    if (run.hard_page_break || run.column_break) {
      auto pos = run.text.find(u'\n');
      if (pos != run.text.npos) (run.column_break ? columns : breaks).push_back(offset + pos + 1);
    }
    offset += run.text.size();
  }
  // The empty visual line after a trailing page break belongs to the next paragraph's flow.
  if (count > 1 && ((!block.split_page_break_mark && !breaks.empty() && breaks.back() == offset) || (!columns.empty() && columns.back() == offset))) --count;
  int height = std::max(1, measured);
  for (size_t line = 0; line < count; ++line) {
    size_t start = render->GetTextIndexOfLine(line);
    size_t end = line + 1 == count ? offset : render->GetTextIndexOfLine(line + 1);
    int bottom = line + 1 < render->GetNumLines() ? render->GetLineOffset(line + 1).y() : height;
    result.lines.push_back({std::max(1, bottom + insets.top() + (line + 1 == count ? insets.bottom() : 0)),
                            start, end > start && std::ranges::binary_search(breaks, end), end > start && std::ranges::binary_search(columns, end),
                            end > start && clears.contains(end) ? clears.at(end) : Run::Clear::kNone});
  }
  if (result.lines.empty()) result.lines.push_back({height + insets.height(), 0, false});
  return result.lines;
}

// Derive a shared grid from paragraph advances. Hard line breaks remain breaks
// even when an automatic or percentage cell has noWrap.
std::vector<int> AutoFitGrid(const OfficeDocument& doc, gfx::Range blocks, int width, int available) {
  const int columns = doc.blocks[blocks.start()].table_columns;
  if (columns <= 0 || columns > 65535) return {};
  std::vector<double> minimum(columns, 1), preferred(columns), original(columns + 1, -1);
  original.front() = 0;
  original.back() = width;
  // Apply single-column minima before satisfying a merged cell's total.
  struct Request { int minimum = 0, preferred = 0; };
  std::map<std::pair<int, int>, Request> requests;
  int percentage_basis = width;
  size_t work = 0;
  for (size_t i = blocks.start(); i < blocks.end(); ++i) {
    const auto& b = doc.blocks[i];
    const int col = b.column, span = b.grid_span;
    if (col < 0 || span <= 0 || col + span > columns) continue;
    if (b.grid_total) {
      original[col] = static_cast<double>(b.grid_start) / b.grid_total * width;
      original[col + span] = static_cast<double>(b.grid_end) / b.grid_total * width;
    }
    if (b.merge_anchor) continue;
    if ((work += span) > 4000000) return {};
    const bool unbroken = b.nowrap_width && !*b.nowrap_width;
    int required = 0;
    if (b.cell_direction != Block::CellDirection::kHorizontal) required = BlockFont(b).GetHeight();
    else if (!b.Text().empty() || b.HasWordMarker()) {
      auto text = MakeText(b);
      text->SetWordWrapBehavior(gfx::IGNORE_LONG_WORDS);
      text->SetSoftWrap(!unbroken);
      text->SetDisplayRect(gfx::Rect(0, 0, 1, 100000));
      required = text->GetContentWidth();
    }
    for (const auto& picture : b.pictures) {
      const int extent = b.cell_direction == Block::CellDirection::kHorizontal ?
          InlineObjectSize(picture).width() : InlineObjectSize(picture).height();
      if (unbroken) required = base::ClampAdd(required, extent);
      else required = std::max(required, extent);
    }
    const auto insets = WordInsets(doc, i);
    required = std::max(1, static_cast<int>(base::ClampAdd(required, b.cell_direction == Block::CellDirection::kHorizontal ?
                                                                     insets.width() : insets.height())));
    auto& request = requests[{span, col}];
    request.minimum = std::max(request.minimum, required);
    request.preferred = std::max({request.preferred, b.cell_preferred_width, b.nowrap_width.value_or(0)});
    if (b.cell_preferred_percent && !b.table_width && !b.table_percent) {
      const int needed = base::ClampCeil((required - b.cell_preferred_width) * 5000. / b.cell_preferred_percent);
      percentage_basis = std::max(percentage_basis, std::min(available, needed));
    }
  }
  for (size_t i = blocks.start(); i < blocks.end(); ++i) {
    const auto& b = doc.blocks[i];
    if (!b.cell_preferred_percent || b.merge_anchor) continue;
    auto request = requests.find({b.grid_span, b.column});
    if (request == requests.end()) continue;
    const int relative = base::ClampRound(percentage_basis * (b.cell_preferred_percent / 5000.));
    request->second.preferred = std::max(request->second.preferred, static_cast<int>(base::ClampAdd(b.cell_preferred_width, relative)));
  }
  auto reserve = [](std::vector<double>& tracks, int col, int span, int request) {
    double have = 0;
    for (int j = col; j < col + span; ++j) have += tracks[j];
    if (have < request)
      for (int j = col; j < col + span; ++j) tracks[j] += (request - have) / span;
  };
  for (const auto& [range, request] : requests)
    reserve(minimum, range.second, range.first, request.minimum);
  preferred = minimum;
  for (const auto& [range, request] : requests)
    if (request.preferred) reserve(preferred, range.second, range.first, request.preferred);
  // Columns only ever seen inside a span may have no observed inner boundary.
  for (int from = 0, to = 1; to <= columns; ++to) {
    if (original[to] < 0) continue;
    for (int j = from + 1; j < to; ++j)
      original[j] = original[from] + (original[to] - original[from]) * (j - from) / (to - from);
    from = to;
  }
  double floor_sum = 0, preferred_sum = 0, spare_sum = 0;
  for (int j = 0; j < columns; ++j) {
    floor_sum += minimum[j];
    preferred_sum += preferred[j];
    spare_sum += std::max(0., original[j + 1] - original[j] - preferred[j]);
  }
  width = std::max(percentage_basis, std::min(available, base::ClampCeil(preferred_sum)));
  std::vector<int> edges(columns + 1);
  double edge = 0;
  for (int j = 0; j < columns; ++j) {
    double track = minimum[j];
    if (floor_sum >= width) track *= width / floor_sum;
    else if (preferred_sum > width)
      track += (preferred[j] - track) * (width - floor_sum) / (preferred_sum - floor_sum);
    else {
      const double spare = std::max(0., original[j + 1] - original[j] - preferred[j]);
      track = preferred[j] + (width - preferred_sum) * (spare_sum ? spare / spare_sum : 1. / columns);
    }
    edge += track;
    edges[j + 1] = base::ClampRound(edge);
  }
  return edges;
}

const std::vector<WordLine>& Measure(const OfficeDocument& doc, size_t i, int width,
                                     std::vector<WordMetrics>& cache) {
  const auto& block = doc.blocks[i];
  const auto* next = i + 1 == doc.blocks.size() ? nullptr : &doc.blocks[i + 1];
  const bool omit_mark = block.hide_cell_mark && (!next || next->row != block.row || next->column != block.column ||
      next->table_id != block.table_id || next->inserted_table != block.inserted_table);
  return MeasureText(doc, block, WordInsets(doc, i), width, cache[i], omit_mark);
}

// Measure with the same renderer and paragraph insets as the page view. Line
// bottoms let a continuation start at a complete line on the following page.
struct MeasuredNote {
  int id;
  size_t line;
  size_t first;
  std::vector<std::vector<int>> bottoms;
  int height = 0;
};

std::vector<int> FootnoteLineBottoms(const OfficeDocument& doc, size_t index, int width, int page_height) {
  const auto& p = doc.footnote_paragraphs[index];
  const auto spacing = WordParagraphSpacing(doc.footnote_paragraphs, index);
  const int available = std::max(1, width - WordSideIndent(p, false) - WordSideIndent(p, true));
  std::vector<int> breaks;
  if (!p.UsesInlineLayout()) {
    WordFieldLayout layout(p, p.runs);
    const int full = layout.Layout(gfx::Rect(0, 0, available, 100000));
    for (size_t n = 1; n < layout.left()->GetNumLines(); ++n)
      breaks.push_back(spacing.top() + layout.left()->GetLineOffset(n).y());
    breaks.push_back(spacing.height() + std::max(1, full));
  } else {
    WordMetrics metrics;
    MeasureInlineParagraph(p, spacing, available, page_height, metrics);
    for (const auto& line : metrics.lines) breaks.push_back(line.bottom);
  }
  return breaks;
}

std::vector<MeasuredNote> MeasureNotes(const OfficeDocument& doc, const Block& block, int width, int page_height,
                                       const std::vector<WordLine>& lines, const std::set<int>& placed, size_t first_character = 0,
                                       size_t end_character = SIZE_MAX) {
  std::vector<MeasuredNote> notes;
  if (doc.footnote_ranges.empty()) return notes;
  std::set<int> seen;
  size_t offset = 0;
  for (const auto& run : block.runs) {
    if (offset >= end_character) break;
    auto found = doc.footnote_ranges.find(run.footnote_id);
    if (offset >= first_character && found != doc.footnote_ranges.end() && !placed.contains(run.footnote_id) && seen.insert(run.footnote_id).second) {
      const auto line = std::ranges::upper_bound(lines, offset - first_character, {}, &WordLine::start);
      const size_t anchor = line == lines.begin() ? 0 : static_cast<size_t>(line - lines.begin() - 1);
      auto& note = notes.emplace_back(run.footnote_id, anchor,
                                      found->second.first);
      for (size_t i = note.first; i < found->second.second; ++i) {
        const auto& breaks = note.bottoms.emplace_back(FootnoteLineBottoms(doc, i, width, page_height));
        note.height = base::ClampAdd(note.height, breaks.back());
      }
    }
    offset += run.text.size();
  }
  return notes;
}
}  // namespace

namespace {

void AlignPageBody(const OfficeDocument& doc, BlockPage& page) {
  if (page.pieces.empty()) return;
  const auto& section = doc.word_sections[page.section];
  const auto& align = section.vertical_alignment;
  if (align != "center" && align != "bottom" && align != "both") return;
  const int spare = page.BodyHeight() - page.footnote_height - page.body_extent;
  if (spare <= 0) return;
  // A shared page can move as a unit when its continuous sections agree on
  // the vertical alignment and available body area.
  if (std::ranges::any_of(page.pieces, [&](const WordPiece& piece) {
    const auto& other = doc.word_sections[doc.blocks[piece.block].section];
    return other.vertical_alignment != align || other.margin_top != section.margin_top ||
           other.margin_bottom != section.margin_bottom;
  })) return;
  const int uniform = align == "center" ? spare / 2 : spare;
  std::vector<int> starts;
  std::map<std::pair<int, uint64_t>, int> tables;
  if (align == "both") {
    // Distribute spare space between paragraphs. A table moves as one group.
    std::map<size_t, int> paragraphs;
    auto remember = [](auto& groups, auto key, int top) {
      auto [it, inserted] = groups.try_emplace(key, top);
      if (!inserted) it->second = std::min(it->second, top);
    };
    for (const auto& piece : page.pieces) {
      const auto& block = doc.blocks[piece.block];
      if (block.floating_text) continue;
      if (block.row >= 0) remember(tables, std::pair(block.table_id, block.inserted_table), piece.bounds.y());
      else remember(paragraphs, piece.block, piece.bounds.y());
    }
    for (const auto& [rect, line] : page.cell_borders)
      remember(tables, std::pair(line.table, line.inserted_table), rect.y());
    for (const auto& [rect, fill] : page.cell_fills)
      remember(tables, std::pair(fill.table, fill.inserted_table), rect.y());
    for (auto [key, y] : tables) starts.push_back(y);
    for (auto [key, y] : paragraphs) starts.push_back(y);
    std::ranges::sort(starts);
    starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
    if (starts.size() < 2) return;
  }
  auto offset = [&](int y) {
    if (starts.empty()) return uniform;
    auto n = std::ranges::upper_bound(starts, y) - starts.begin();
    return static_cast<int>(int64_t{spare} * std::max<ptrdiff_t>(0, n - 1) / (starts.size() - 1));
  };
  std::map<size_t, int> anchors;
  for (auto& piece : page.pieces) {
    const auto& block = doc.blocks[piece.block];
    if (block.floating_text) continue;
    int y = block.row >= 0 && !tables.empty() ? tables.at({block.table_id, block.inserted_table}) : piece.bounds.y();
    int dy = offset(y);
    anchors.try_emplace(piece.block, dy);
    piece.bounds.Offset(0, dy);
    if (piece.cell_bounds) piece.cell_bounds->Offset(0, dy);
  }
  for (auto& piece : page.pieces) {
    const auto& block = doc.blocks[piece.block];
    const auto& frame = piece.textbox_frame ? doc.blocks[*piece.textbox_frame] : block;
    if (!frame.floating_text || (frame.shape_anchor.vertical != WordShapeAnchor::Origin::kParagraph &&
        !(frame.row >= 0 && frame.shape_anchor.layout_in_cell))) continue;
    auto anchor = anchors.find(doc.BookmarkBlock({frame.float_anchor, 0}));
    if (anchor != anchors.end()) piece.bounds.Offset(0, anchor->second);
  }
  for (auto& note : page.footnotes)
    if (note.endnote_divider) note.bounds.Offset(0, offset(note.bounds.y()));
  auto table_offset = [&](const auto& paint) {
    return tables.empty() ? uniform : offset(tables.at({paint.table, paint.inserted_table}));
  };
  for (auto& [rect, fill] : page.cell_fills) rect.Offset(0, table_offset(fill));
  for (auto& [rect, edge] : page.cell_borders) rect.Offset(0, table_offset(edge));
  for (auto& picture : page.pictures) {
    const auto& rel = doc.blocks[picture.block].floating_pictures[picture.index].vertical.relative;
    if ((rel != "page" && rel != "margin") || (doc.blocks[picture.block].row >= 0 &&
        doc.blocks[picture.block].floating_pictures[picture.index].layout_in_cell)) {
      auto it = anchors.find(picture.block);
      picture.bounds.Offset(0, it != anchors.end() ? it->second : offset(picture.bounds.y()));
    }
  }
  page.body_extent += starts.empty() ? uniform : spare;
}

}  // namespace

namespace {
void AddParagraphDecorations(const OfficeDocument& doc, BlockPage& page) {
  auto decorate = [&](const WordPiece& piece, const std::vector<Block>& story) {
    const auto index = piece.block;
    const auto& block = story[index];
    if ((!block.paragraph_borders && !block.paragraph_fill) || block.floating_text || piece.bounds.IsEmpty()) return;
    static const ParagraphBorders empty_edges{};
    const auto& edges = block.paragraph_borders ? *block.paragraph_borders : empty_edges;
    auto box = piece.bounds;
    if (piece.endnote_divider) {
      // Note piece bounds already exclude the paragraph indents for text painting.
      box.Outset(gfx::Outsets::TLBR(0, WordSideIndent(block, false), 0, WordSideIndent(block, true)));
    }
    const bool begins = !piece.source_y && !piece.text_start;
    const bool ends = piece.visible_text_end == SIZE_MAX && piece.source_y + box.height() >= piece.source_height &&
                      (piece.text_end == SIZE_MAX || piece.text_end == block.Text().size());
    const bool joins_prev = index && JoinedBorder(story[index - 1], block);
    const bool joins_next = index + 1 < story.size() && JoinedBorder(block, story[index + 1]);
    const auto spacing = WordParagraphSpacing(story, index);
    const bool in_cell = !piece.endnote_divider && block.row >= 0;
    const auto margins = in_cell ? CellMargins(doc, index) : gfx::Insets();
    const int low = box.x() + BorderThickness(edges[0]) / 2;
    const int high = box.right() - BorderThickness(edges[1]) / 2;
    const int left_indent = block.frame && !in_cell ? ParagraphTextLeft(block) : WordSideIndent(block, false);
    const int left = in_cell ? std::max(low, low + margins.left() + left_indent) :
                               low + left_indent - BorderInset(edges[0]);
    const int right = in_cell ? std::min(high, high - margins.right() - WordSideIndent(block, true)) :
                                high - WordSideIndent(block, true) + BorderInset(edges[1]);
    if (right <= left) return;
    int top = box.y(), bottom = box.bottom();
    const int end_side = joins_next ? 4 : 3;
    if (begins && !joins_prev) top += margins.top() + spacing.top() + BorderThickness(edges[2]) / 2;
    if (ends) bottom -= (joins_next ? 0 : margins.bottom() + spacing.bottom()) + BorderThickness(edges[end_side]) / 2;
    if (block.paragraph_fill && bottom > top)
      page.cell_fills.emplace_back(gfx::Rect(left, top, right - left, bottom - top),
                                   WordCellFill{*block.paragraph_fill, block.table_id, block.inserted_table});
    if (!block.paragraph_borders) return;
    auto stroke = [&](size_t side, gfx::Rect axis) {
      if (BorderThickness(edges[side])) page.cell_borders.emplace_back(axis, WordBorder{edges[side].edge, -2, 0});
    };
    if (begins && !joins_prev) stroke(2, {left, top, right - left, 0});
    if (ends) stroke(end_side, {left, bottom, right - left, 0});
    if (bottom <= top) return;
    stroke(0, {left, top, 0, bottom - top});
    stroke(1, {right, top, 0, bottom - top});
    const bool outside_right = page.number.value % 2 != 0;
    int bar = outside_right ? right + BorderInset(edges[5]) : left - BorderInset(edges[5]);
    if (in_cell) bar = std::clamp(bar, box.x(), box.right());
    stroke(5, {bar, top, 0, bottom - top});
  };
  for (const auto& piece : page.pieces) decorate(piece, doc.blocks);
  for (const auto& piece : page.footnotes)
    if (piece.endnote_divider) decorate(piece, doc.footnote_paragraphs);
}
}  // namespace

WordPagination::WordPagination(size_t block_count, StoryMeasure measure_story)
    : measure_story_(std::move(measure_story)), starts_(block_count, SIZE_MAX), keep_height_(block_count, -1) {}

WordPagination::~WordPagination() = default;

void WordPagination::IndexTextBoxes(const OfficeDocument& doc) {
  indexed_textboxes_ = true;
  std::map<unsigned, std::map<unsigned, size_t>> stories;
  std::set<unsigned> ambiguous;
  for (size_t i = 0; i < doc.blocks.size(); ++i) {
    const auto& block = doc.blocks[i];
    if (!block.linked_textbox || (i && doc.blocks[i - 1].floating_text && doc.blocks[i - 1].shape == block.shape)) continue;
    auto [id, seq] = *block.linked_textbox;
    if (!stories[id].emplace(seq, i).second) ambiguous.insert(id);
  }
  for (const auto& [id, frames] : stories) {
    if (!frames.contains(0) || frames.size() < 2 || ambiguous.contains(id)) continue;
    size_t source = frames.at(0), offset = 0, line = 0, measured_block = SIZE_MAX, measured_from = 0;
    const int head = doc.blocks[source].shape;
    WordMetrics metrics;
    int measured_width = 0;
    for (const auto& [seq, index] : frames) {
      auto& slices = textbox_slices_[index];
      const auto& box = doc.blocks[index];
      const auto bounds = box.shape_anchor.ResizedBounds(doc.word_sections[box.section], 1, box.bounds);
      int room = bounds.height();
      while (room > 0 && source < doc.blocks.size() && doc.blocks[source].floating_text && doc.blocks[source].shape == head) {
        const auto& paragraph = doc.blocks[source];
        if (source != measured_block || measured_width != bounds.width()) {
          measured_block = source;
          measured_width = bounds.width();
          measured_from = offset;
          metrics = WordMetrics{};
          auto insets = WordInsets(doc, source);
          if (offset) insets.set_top(0);
          if (offset) {
            const Block tail = WordFragment(paragraph, offset, SIZE_MAX);
            MeasureText(doc, tail, insets, std::max(1, measured_width), metrics);
          } else MeasureText(doc, paragraph, insets, std::max(1, measured_width), metrics);
          line = 0;
        }
        const auto& lines = metrics.lines;
        if (lines.empty()) break;
        const int prior = line ? lines[line - 1].bottom : 0;
        auto next = std::upper_bound(lines.begin() + line, lines.end(), int(base::ClampAdd(prior, room)),
                                     [](int limit, const WordLine& value) { return limit < value.bottom; });
        if (next == lines.begin() + line) {
          if (index == frames.rbegin()->second && slices.empty()) {
            const size_t cut = line + 1 == lines.size() ? paragraph.Text().size() : measured_from + lines[line + 1].start;
            slices.push_back({source, offset, cut, room});
          }
          break;
        }
        const size_t end = next == lines.end() ? paragraph.Text().size() : measured_from + next->start;
        const int height = (next - 1)->bottom - prior;
        slices.push_back({source, offset, end, height});
        room -= height;
        if (next != lines.end()) { line = next - lines.begin(); offset = end; break; }
        ++source;
        offset = 0;
      }
    }
  }
}

bool WordPagination::Advance(const OfficeDocument& doc, std::vector<WordMetrics>& cache,
                             base::TimeTicks deadline, size_t page_goal) {
  const WordSection* section = &doc.word_sections[section_];
  int width = 0;
  size_t i = next_block_;
  if (!indexed_chapters_) {
    indexed_chapters_ = true;
    if (std::ranges::any_of(doc.word_sections, [](const auto& s) { return s.chapter_level != 0; })) {
      for (size_t b = 0; b < doc.blocks.size(); ++b) {
        const auto& block = doc.blocks[b];
        if (!block.floating_text && !block.endnote_paragraph &&
            block.heading_style && block.style_outline < 9 && !block.paragraph_number.empty())
          chapter_headings_[{block.section, block.style_outline + 1}].push_back(b);
      }
    }
  }
  auto set_page_label = [&](BlockPage& page, size_t first, size_t end) {
    const auto& layout = doc.word_sections[page.section];
    auto& number = page.number;
    number.chapter_prefix.clear();
    for (int level = layout.chapter_level; level > 0; --level) {
      auto entry = chapter_headings_.find({page.section, level});
      if (entry == chapter_headings_.end()) continue;
      const auto& headings = entry->second;
      auto heading = std::ranges::lower_bound(headings, first);
      if ((heading == headings.end() || (*heading >= end && *heading != first)) &&
          heading != headings.begin()) --heading;
      number.chapter_prefix = doc.blocks[*heading].paragraph_number + layout.chapter_separator;
      break;
    }
    number.label = number.chapter_prefix + WordNumber(number.value, layout.numbering);
  };
  auto page_at = [&](size_t index) -> BlockPage& {
    while (pages.size() <= index) {
      bool first = pages.empty() || pages.back().section != section_;
      int64_t number = pages.empty() ? 1 : pages.back().number.value + 1;
      if (first && section->start >= 0) number = section->start;
      pages.push_back({section_, doc.blocks.size(), 0, 0, section->paper_height, {}});
      pages.back().number = {number, {}, 0, section_ + 1, pages.size() - 1, {}, {}};
      auto& page = pages.back();
      set_page_label(page, i, i);
      page.first_in_section = first;
      page.header_height = measure_story_.Run(page, pages.size() - 1, true, &page.floating_table_exclusions);
      page.footer_height = measure_story_.Run(page, pages.size() - 1, false, &page.floating_table_exclusions);
      auto margin = [&](int requested, int distance, int extent, bool fixed) {
        if (fixed || !extent) return requested;
        return std::min(page.height - 1, std::max(requested, base::ClampAdd(distance, extent).RawValue()));
      };
      page.body_top = margin(section->margin_top, section->header_distance, page.header_height, section->geometry.top < 0);
      page.body_bottom = margin(section->margin_bottom, section->footer_distance, page.footer_height, section->geometry.bottom < 0);
      for (auto& rect : page.floating_table_exclusions) {
        rect.Offset(section->margin_left - section->LeftMargin(number), -page.body_top);
        page.frame_exclusions.push_back(rect);
      }
    }
    return pages[index];
  };
  auto place_picture = [&](BlockPage& page, BlockPage::Picture item) {
    const auto& picture = doc.blocks[item.block].floating_pictures[item.index];
    if (!picture.allow_overlap || page.has_nonoverlapping_picture) {
      std::vector<std::pair<int, int>> obstacles;
      for (const auto& prior : page.pictures) {
        const auto& other = doc.blocks[prior.block].floating_pictures[prior.index];
        const auto& bounds = prior.bounds;
        if (picture.allow_overlap && other.allow_overlap) continue;
        if (bounds.right() > item.bounds.x() && bounds.x() < item.bounds.right())
          obstacles.emplace_back(bounds.y(), bounds.bottom());
      }
      std::ranges::sort(obstacles);
      const auto preferred = item.bounds;
      for (const auto& [top, bottom] : obstacles) {
        if (top >= item.bounds.bottom()) break;
        if (bottom > item.bounds.y()) item.bounds.set_y(bottom);
      }
      if (item.bounds.y() != preferred.y() && item.bounds.bottom() > page.height) {
        auto above = preferred;
        for (auto it = obstacles.rbegin(); it != obstacles.rend(); ++it) {
          if (it->second <= above.y()) continue;
          if (it->first < above.bottom()) above.set_y(it->first - above.height());
        }
        if (above.y() >= 0) item.bounds = above;
      }
    }
    page.has_nonoverlapping_picture |= !picture.allow_overlap;
    page.pictures.push_back(item);
  };
  auto enter_section = [&](size_t next, Flow& flow) {
    const auto& layout = doc.word_sections[next];
    const bool continuous = layout.type == "continuous" && layout.vertical_text == section->vertical_text && section->paper_width == layout.paper_width &&
                            section->paper_height == layout.paper_height;
    if (flow.page + 1 < pages.size() && !pages.back().footnotes.empty()) {
      flow.page = pages.size();
      flow.y = 0;
    }
    if (layout.type == "nextColumn" && layout.vertical_text == section->vertical_text && column_ + 1 < section->ColumnCount() &&
        section->ColumnCount() == layout.ColumnCount()) {
      ++column_;
      flow.y = column_top_;
    } else if (continuous) {
      if (flow.page < pages.size()) flow.y = std::max(flow.y, pages[flow.page].body_extent);
      column_ = 0;
      column_top_ = flow.y;
    } else {
      column_ = column_top_ = 0;
      if (flow.y || (flow.page < pages.size() && (!pages[flow.page].pieces.empty() || !pages[flow.page].footnotes.empty()))) ++flow.page;
      flow.y = 0;
      if ((layout.type == "oddPage" && flow.page % 2 == 1) ||
          (layout.type == "evenPage" && flow.page % 2 == 0)) page_at(flow.page++);
    }
    section_ = next;
    section = &layout;
  };
  auto number_line = [&](size_t index, int top, bool table) {
    auto& page = pages[index];
    const auto& block = doc.blocks[page.pieces.back().block];
    const auto& numbering = doc.word_sections[block.section].line_numbering;
    if (!numbering) { numbered_section_ = SIZE_MAX; return; }
    if (block.floating_text || block.endnote_paragraph || block.suppress_line_numbers) return;
    if (table) {
      const auto key = std::pair(block.table_id, block.inserted_table);
      if (numbered_table_ == key) return;
      numbered_table_ = key;
    } else numbered_table_.reset();
    if (numbered_section_ == SIZE_MAX ||
        (numbering->restart == WordSection::LineNumbering::kPage && numbered_page_ != index) ||
        (numbering->restart == WordSection::LineNumbering::kSection && numbered_section_ != block.section))
      line_number_ = numbering->skip;
    numbered_page_ = index;
    numbered_section_ = block.section;
    ++line_number_;
    if (!table && line_number_ % numbering->interval == 0) {
      int right = section->ColumnBounds(column_).x() + section->LeftMargin(page.number.value) - section->margin_left;
      page.line_numbers.push_back({page.pieces.size() - 1, top, right - numbering->distance, line_number_});
    }
  };
  auto number_lines = [&](size_t index, const std::vector<WordLine>& lines, size_t first, size_t end, int top_inset) {
    const auto& block = doc.blocks[pages[index].pieces.back().block];
    if (block.row >= 0) return;
    if (!section->line_numbering) { numbered_section_ = SIZE_MAX; return; }
    const int offset = first ? lines[first - 1].bottom : 0;
    for (size_t n = first; n < end; ++n)
      number_line(index, n ? lines[n - 1].bottom - offset : top_inset, false);
  };
  auto vertical_paragraph = [&](const Block& paragraph) {
    return section->vertical_text && paragraph.row < 0 && !paragraph.frame && !paragraph.floating_text &&
        !paragraph.endnote_paragraph;
  };
  auto body_width = [&] { return std::max(1, section->paper_width - section->margin_left - section->margin_right); };
  // Column positions for vertical flow are measured down the physical page.
  auto flow_column = [&](const BlockPage& page, bool vertical) {
    auto column = section->ColumnBounds(column_);
    if (!vertical) return column;
    const int height = std::max(1, page.BodyHeight() - page.footnote_height);
    const double scale = double(height) / body_width();
    return gfx::Rect(base::ClampRound((column.x() - section->margin_left) * scale), 0,
                     std::max(1, base::ClampRound(column.width() * scale)), body_width());
  };
  auto place = [&](size_t index, size_t block, gfx::Rect bounds, int source_y, int full, size_t character) {
    auto& page = page_at(index);
    const auto& paragraph = doc.blocks[block];
    starts_[block] = std::min(starts_[block], index);
    page.first = std::min(page.first, block);
    page.end = std::max(page.end, block + 1);
    const bool vertical = vertical_paragraph(paragraph);
    if (vertical) {
      bounds = gfx::Rect(section->LeftMargin(page.number.value) + body_width() - (bounds.bottom() - page.body_top),
                         page.body_top + bounds.x(), bounds.height(), bounds.width());
    } else if (!doc.blocks[block].floating_text)
      bounds.Offset(section->LeftMargin(page.number.value) - section->margin_left, 0);
    if (!doc.blocks[block].floating_text)
      page.body_extent = std::max(page.body_extent, bounds.bottom() - page.body_top);
    // Odd physical pages use the opposite inside edge, even after a numbering restart.
    if (!paragraph.floating_text) bounds.Offset(WordMirrorOffset(paragraph, index), 0);
    page.pieces.push_back({block, bounds, source_y, full, character});
    page.pieces.back().vertical_section = vertical;
    if (paragraph.row >= 0) number_line(index, 0, true);
  };
  auto decoration_layout = [&](int height, std::pair<size_t, size_t> range) -> const NoteDecorationLayout& {
    auto [it, added] = note_decorations_.try_emplace({width, height, range});
    auto& layout = it->second;
    if (added) {
      const auto [first, end] = range;
      for (size_t i = first; i < end && layout.height < height - 1; ++i) {
        const int extent = FootnoteLineBottoms(doc, i, width, height).back();
        layout.paragraphs.push_back(extent);
        layout.height += std::min(extent, height - 1 - layout.height);
      }
    }
    return layout;
  };
  auto endnote_divider = [&](const Block& block, const Flow& flow, int room, bool place_divider) {
    if (!block.endnote_paragraph) return 0;
    if (auto found = endnote_pages_.find({block.section, flow.page}); found != endnote_pages_.end())
      return block.row >= 0 ? std::max(0, found->second - flow.y) : 0;
    auto& page = page_at(flow.page);
    auto prior = endnote_pages_.lower_bound({block.section, 0});
    const bool continuation = prior != endnote_pages_.end() && prior->first.first == block.section && prior->first.second < flow.page;
    const auto range = doc.endnote_separators[continuation];
    const auto& layout = decoration_layout(page.BodyHeight(), range);
    const int height = std::min(layout.height, std::max(0, room));
    if (place_divider) {
      auto previous = endnote_pages_.lower_bound({block.section, flow.page});
      if (continuation && previous != endnote_pages_.begin() &&
          doc.endnote_continuation_notice.first != doc.endnote_continuation_notice.second) {
        --previous;
        auto& outgoing = pages[previous->first.second];
        const auto notice = doc.endnote_continuation_notice;
        const auto& decoration = decoration_layout(outgoing.BodyHeight(), notice);
        auto last = std::ranges::find_if(outgoing.pieces.rbegin(), outgoing.pieces.rend(), [&](const WordPiece& piece) {
          return doc.blocks[piece.block].endnote_paragraph && doc.blocks[piece.block].section == block.section;
        });
        const bool same_note = last != outgoing.pieces.rend() && doc.blocks[last->block].endnote_owner == block.endnote_owner;
        const bool column_notice = same_note && section->ColumnCount() > 1;
        int top = column_notice ? last->bounds.bottom() : outgoing.body_top + outgoing.body_extent;
        int space = same_note ? outgoing.body_top + outgoing.BodyHeight() - outgoing.footnote_height - top : 0;
        size_t index = notice.first;
        for (int full : decoration.paragraphs) {
          if (space <= 0) break;
          const int extent = std::min(space, full);
          const auto& paragraph = doc.footnote_paragraphs[index];
          const int indent = WordSideIndent(paragraph, false);
          const int left = indent + (column_notice ? last->bounds.x() :
              section->LeftMargin(outgoing.number.value) + WordMirrorOffset(paragraph, previous->first.second));
          outgoing.footnotes.push_back({index++, {left, top, std::max(1, width - indent - WordSideIndent(paragraph, true)), extent}, 0, full, 0});
          outgoing.footnotes.back().endnote_divider = true;
          top += extent;
          space -= extent;
        }
        if (top > outgoing.body_top + outgoing.body_extent) outgoing.body_extent = top - outgoing.body_top;
      }
      endnote_pages_.emplace(std::pair(block.section, flow.page), flow.y + height);
      int used = 0;
      size_t i = range.first;
      for (int full : layout.paragraphs) {
        if (used >= height) break;
        const auto& paragraph = doc.footnote_paragraphs[i];
        const int extent = std::min(full, height - used);
        const int indent = WordSideIndent(paragraph, false);
        auto column = section->ColumnBounds(column_);
        const int left = column.x() + section->LeftMargin(page.number.value) - section->margin_left +
                         indent + WordMirrorOffset(paragraph, flow.page);
        page.footnotes.push_back({i++, {left, page.body_top + flow.y + used,
            std::max(1, width - indent - WordSideIndent(paragraph, true)), extent}, 0, full, 0});
        page.footnotes.back().endnote_divider = true;
        used += extent;
      }
    }
    return height;
  };
  auto group_height = [&](const BlockPage& page) {
    return section->notes_beneath_text ? page.beneath_note_height : page.footnote_height - page.beneath_note_height;
  };
  auto separator_reserve = [&](const BlockPage& page) {
    return group_height(page) ? 0 : decoration_layout(page.BodyHeight(), doc.footnote_separators[false]).height;
  };
  auto place_note = [&](const MeasuredNote& note, size_t anchor, int body_bottom) {
    if (!placed_notes_.insert(note.id).second) return;
    page_at(anchor).note_references.push_back(note.id);
    bool started = false;
    size_t index = std::max(anchor, last_note_page_);
    int64_t remaining = 0;
    for (const auto& paragraph : note.bottoms) remaining += paragraph.back();
    size_t i = 0;
    int from = 0;
    while (remaining > 0) {
      auto& page = page_at(index);
      const int height = page.BodyHeight();
      int group = group_height(page);
      const auto divider_range = doc.footnote_separators[started];
      const auto& divider = decoration_layout(height, divider_range);
      const int gap = group ? 0 : divider.height;
      const int used = std::max(page.body_extent, index == anchor ? body_bottom : 0);
      const int room = height - used - page.footnote_height - gap;
      if (room <= 0) { ++index; continue; }
      const auto& notice = decoration_layout(height, doc.footnote_continuation_notice);
      int reserve = remaining > room ? std::min(notice.height, room - 1) : 0;
      int available = room - reserve;
      auto append = [&](size_t block, int offset, int extent, int full) {
        const auto& paragraph = doc.footnote_paragraphs[block];
        page.footnotes.push_back({block,
            gfx::Rect(section->LeftMargin(page.number.value) + WordSideIndent(paragraph, false) + WordMirrorOffset(paragraph, index),
                      group, std::max(1, width - WordSideIndent(paragraph, false) - WordSideIndent(paragraph, true)), extent),
            offset, full, 0});
        page.footnotes.back().beneath_text = section->notes_beneath_text;
        group += extent;
        page.footnote_height += extent;
      };
      auto append_decoration = [&](size_t block, const NoteDecorationLayout& layout, int limit) {
        for (int full : layout.paragraphs) {
          if (!limit) break;
          const int extent = std::min(full, limit);
          append(block++, 0, extent, full);
          limit -= extent;
        }
      };
      bool placed = false;
      while (available > 0 && i < note.bottoms.size()) {
        const auto& breaks = note.bottoms[i];
        auto end = std::ranges::upper_bound(breaks, base::ClampAdd(from, available).RawValue());
        int to = end == breaks.begin() ? from : std::max(from, *std::prev(end));
        if (to == from) {
          if (breaks.back() == from) { ++i; from = 0; continue; }
          if (placed || used || page.footnote_height) break;
          // On an empty page give at least the next line precedence over an
          // oversized notice. Slice the line only if it exceeds the page.
          const auto next = std::ranges::upper_bound(breaks, from);
          to = from + std::min(room, *next - from);
          reserve = std::min(reserve, room - (to - from));
          available = room - reserve;
        }
        if (!placed) append_decoration(divider_range.first, divider, gap);
        started = true;
        placed = true;
        append(note.first + i, from, to - from, breaks.back());
        remaining -= to - from;
        available -= to - from;
        from = to;
        if (from == breaks.back()) { ++i; from = 0; }
      }
      if (placed) {
        if (remaining) append_decoration(doc.footnote_continuation_notice.first, notice, reserve);
        if (section->notes_beneath_text) page.beneath_note_height = group;
        last_note_page_ = index;
      }
      ++index;
    }
  };
  auto repeat_header = [&](const Block& b, Flow& flow, int minimum) {
    if (b.table_id < 0 || b.table_id != header_.table || b.repeat_header ||
        !header_.height || flow.page <= header_.page) return;
    auto& page = page_at(flow.page);
    if (!page.repeated_height && !flow.y && !page.body_extent &&
        header_.height <= page.BodyHeight() - page.footnote_height - minimum) {
      const int dy = page.body_top - header_.top;
      const int dx = section->LeftMargin(page.number.value) - section->LeftMargin(pages[header_.page].number.value);
      for (auto piece : header_.pieces) {
        piece.bounds.Offset(dx, dy);
        if (piece.cell_bounds) piece.cell_bounds->Offset(dx, dy);
        piece.repeated = true;
        page.pieces.push_back(piece);
      }
      auto copy = [dx, dy](const auto& source, auto& destination) {
        for (auto [box, color] : source) {
          box.Offset(dx, dy);
          destination.emplace_back(box, color);
        }
      };
      for (auto picture : header_.pictures) {
        picture.bounds.Offset(dx, dy);
        place_picture(page, picture);
      }
      copy(header_.fills, page.cell_fills);
      copy(header_.borders, page.cell_borders);
      page.repeated_height = header_.height;
    }
    flow.y = std::max(flow.y, page.repeated_height);
  };
  std::map<std::pair<int, size_t>, int> notice_room;
  auto notice_reserve = [&](size_t index, const Flow& flow, int w, int remaining_height, int available, int first_line) {
    const auto range = doc.endnote_continuation_notice;
    if (range.first == range.second || column_ + 1 < section->ColumnCount()) return 0;
    auto [it, inserted] = notice_room.try_emplace({doc.blocks[index].endnote_owner, flow.page}, 0);
    if (inserted) {
      int remaining = available - flow.y - remaining_height;
      for (size_t j = index + 1; remaining >= 0 && j < doc.blocks.size(); ++j) {
        const auto& next = doc.blocks[j];
        if (!next.endnote_paragraph || next.endnote_owner != doc.blocks[index].endnote_owner || next.row >= 0) break;
        if (next.page_break) { remaining = -1; break; }
        remaining -= Measure(doc, j, w, cache).back().bottom;
      }
      if (remaining < 0) it->second = decoration_layout(page_at(flow.page).BodyHeight(), range).height;
    }
    return std::min(it->second, std::max(0, available - first_line));
  };
  auto flow_block = [&](size_t i, int x, int w, Flow& flow) {
    const auto& b = doc.blocks[i];
    const auto& lines = Measure(doc, i, w, cache);
    const int height = page_at(flow.page).BodyHeight();
    const auto notes = MeasureNotes(doc, b, width, height, lines, placed_notes_);
    int full = lines.back().bottom;
    if (flow.y && (b.page_break || (b.keep_lines && full <= height &&
                                    full > height - page_at(flow.page).footnote_height - flow.y)))
      flow = {flow.page + 1, 0};
    for (size_t line = 0; line < lines.size();) {
      int from = line ? lines[line - 1].bottom : 0;
      repeat_header(b, flow, lines[line].bottom - from);
      size_t end = line;
      const auto& page = page_at(flow.page);
      const int room = page.BodyHeight() - page.footnote_height;
      const int divider_limit = std::max(0, room - (lines[line].bottom - from));
      int available = room - endnote_divider(b, flow, divider_limit, false);
      if (b.endnote_paragraph && b.row < 0)
        available -= notice_reserve(i, flow, w, full - from, available, lines[line].bottom - from);
      auto first_note = std::ranges::lower_bound(notes, line, {}, &MeasuredNote::line);
      auto next_note = first_note;
      int reserve = 0;
      while (end < lines.size()) {
        if (next_note != notes.end() && next_note->line == end && !reserve)
          reserve = separator_reserve(page);
        while (next_note != notes.end() && next_note->line == end) {
          reserve = base::ClampAdd(reserve, next_note->height);
          ++next_note;
        }
        const int bottom = base::ClampAdd(flow.y, lines[end].bottom - from);
        if (bottom > available || (reserve && reserve > available - std::max(bottom, page.body_extent))) break;
        if (lines[end++].page_break_after) break;
      }
      if (end == line && (flow.y > page.repeated_height || page.body_extent > page.repeated_height || page.footnote_height)) { flow = {flow.page + 1, 0}; continue; }
      if (end == line) ++end;
      if (b.widow_control && end < lines.size() && !lines[end - 1].page_break_after) {
        if (end == line + 1 && flow.y > page.repeated_height && lines[end].bottom - from <= available) {
          flow = {flow.page + 1, 0};
          continue;
        }
        if (lines.size() - end == 1) {
          if (end > line + 2) --end;
          else if (flow.y > page.repeated_height && full - from <= available) {
            flow = {flow.page + 1, 0};
            continue;
          }
        }
      }
      int extent = std::max(1, lines[end - 1].bottom - from);
      flow.y += endnote_divider(b, flow, divider_limit, true);
      place(flow.page, i, gfx::Rect(x, page.body_top + flow.y, w, extent), from, full, lines[line].start);
      number_lines(flow.page, lines, line, end, cache[i].insets.top());
      if (end < lines.size()) page_at(flow.page).pieces.back().visible_text_end = lines[end].start;
      flow.y = base::ClampAdd(flow.y, extent);
      for (auto note = first_note; note != notes.end() && note->line < end; ++note)
        place_note(*note, flow.page, flow.y);
      if (end < lines.size() || lines[end - 1].page_break_after) flow = {flow.page + 1, 0};
      line = end;
    }
  };
  auto advance_column = [&](Flow& flow, bool page_break) {
    if (!page_break && column_ + 1 < section->ColumnCount()) {
      ++column_;
      flow.y = column_top_;
    } else {
      column_ = column_top_ = 0;
      flow = {flow.page + 1, 0};
    }
  };
  // Keep paragraph identities and source offsets for selection and the TOC.
  // Only their visual line is shared at a hidden style separator.
  struct JoinedLine { Flow start; int column; int left, right, bottom, baseline; };
  std::optional<JoinedLine> previous_line;
  auto flow_columns = [&](size_t index, Flow& flow, bool join_next = false) {
    const auto& block = doc.blocks[index];
    const bool vertical = vertical_paragraph(block);
    if (block.page_break && (flow.y || column_)) advance_column(flow, true);
    if (!previous_line && !join_next && block.keep_next && flow.y > column_top_ && index + 1 < doc.blocks.size()) {
      const auto& page = page_at(flow.page);
      const int available = vertical ? body_width() : page.BodyHeight() - page.footnote_height;
      const auto& next = doc.blocks[index + 1];
      if (next.section == block.section && next.row < 0 && !next.page_break && !next.floating_text) {
        const int w = flow_column(page, vertical).width();
        const auto& lines = Measure(doc, index + 1, w, cache);
        const size_t count = next.widow_control && lines.size() > 1 && !lines[0].page_break_after &&
                             !lines[0].column_break_after ? 2 : 1;
        const int need = base::ClampAdd(Measure(doc, index, w, cache).back().bottom,
                                       next.keep_lines ? lines.back().bottom : lines[count - 1].bottom);
        if (need <= available - column_top_ && need > available - flow.y) advance_column(flow, false);
      }
    }
    auto& anchor = page_at(flow.page);
    for (size_t p = 0; p < block.floating_pictures.size(); ++p) {
      const auto& pic = block.floating_pictures[p];
      place_picture(anchor, {index, p, pic.Bounds(*section, anchor.number.value,
          section->ColumnBounds(column_), anchor.body_top + flow.y)});
    }
    auto prefix = std::exchange(previous_line, std::nullopt);
    if (prefix && flow.page == prefix->start.page && column_ == prefix->column && flow.y == prefix->bottom)
      flow.y = prefix->start.y;
    else prefix.reset();
    const auto text = block.Text();
    const size_t length = text.size();
    const auto paragraph_insets = WordInsets(doc, index);
    auto measure_range = [&](size_t begin, size_t end, int width, WordMetrics& result) {
      auto tail = WordFragment(block, begin, end);
      auto insets = paragraph_insets;
      if (begin) insets.set_top(0);
      if (end < length) insets.set_bottom(0);
      for (size_t r = 0; r < tail.runs.size(); ++r) {
        auto it = cache[index].field_values.find(tail.runs[r].origin);
        if (it != cache[index].field_values.end()) result.field_values[r] = it->second;
      }
      MeasureText(doc, tail, insets, width, result);
    };
    size_t first = 0, measured_from = 0, line = 0;
    int measured_width = -1;
    WordMetrics measured;
    int band_height = 1;
    bool needs_full_line = false;
    do {
      const auto& page = page_at(flow.page);
      int height = vertical ? body_width() + page.footnote_height : page.BodyHeight();
      auto column = flow_column(page, vertical);
      if (block.endnote_paragraph && column_ + 1 == section->ColumnCount() &&
          doc.endnote_continuation_notice.first != doc.endnote_continuation_notice.second) {
        const auto& natural = Measure(doc, index, column.width(), cache);
        auto next = std::ranges::upper_bound(natural, first, {}, &WordLine::start);
        const auto at = next == natural.begin() ? next : std::prev(next);
        const int from = at == natural.begin() ? 0 : std::prev(at)->bottom;
        const int minimum = at->bottom - from;
        int available = height - page.footnote_height;
        available -= endnote_divider(block, flow, available - minimum, false);
        height -= notice_reserve(index, flow, column.width(), natural.back().bottom - from, available, minimum);
      }
      if (prefix && (flow != prefix->start || column_ != prefix->column)) prefix.reset();
      int left = column.x(), right = column.right();
      if (prefix) {
        left = std::max(left, prefix->left);
        right = std::min(right, prefix->right);
        if (right - left < std::max(1, BlockFont(block).GetFontSize() + paragraph_insets.width())) {
          flow.y = prefix->bottom;
          prefix.reset();
          continue;
        }
      }
      int limit = height - page.footnote_height;
      int next_y = flow.y;
      bool contour = false;
      std::vector<std::pair<int, int>> exclusions;
      auto exclusion_axes = [&](gfx::Rect rect) {
        if (!vertical) return rect;
        return gfx::Rect(rect.y(), section->margin_left + body_width() - rect.right(), rect.height(), rect.width());
      };
      for (auto physical : page.frame_exclusions) {
        const auto rect = exclusion_axes(physical);
        if (rect.bottom() <= flow.y || rect.right() <= left || rect.x() >= right) continue;
        if (rect.y() > flow.y) limit = std::min(limit, rect.y());
        else {
          limit = std::min(limit, rect.bottom());
          exclusions.emplace_back(rect.x(), rect.right());
          if (rect.x() <= left && rect.right() >= right) next_y = std::max(next_y, rect.bottom());
        }
      }
      for (const auto& item : page.pictures) {
        const auto& pic = doc.blocks[item.block].floating_pictures[item.index];
        if (pic.wrap == FloatingPicture::Wrap::kNone) continue;
        if (!vertical && !pic.contour.empty()) {
          auto box = item.bounds;
          box.Offset(section->margin_left - section->LeftMargin(page.number.value), -page.body_top);
          auto [top, bottom] = std::ranges::minmax_element(pic.contour, {}, &gfx::PointF::y);
          const int start = base::ClampFloor(box.y() + double(top->y()) * box.height() - pic.distance.top());
          const int stop = base::ClampCeil(box.y() + double(bottom->y()) * box.height() + pic.distance.bottom());
          if (stop <= flow.y) continue;
          if (start >= flow.y + band_height) { limit = std::min(limit, start); continue; }
          contour = true;
          auto intervals = WrapIntervals(pic, box, flow.y, band_height);
          if (intervals.empty()) continue;
          int x1 = std::ranges::min_element(intervals, {}, &std::pair<int, int>::first)->first;
          int x2 = std::ranges::max_element(intervals, {}, &std::pair<int, int>::second)->second;
          if (x1 >= right || x2 <= left) continue;
          if (pic.wrap_side == "bothSides") {
            if (pic.wrap == FloatingPicture::Wrap::kTight) exclusions.emplace_back(x1, x2);
            else exclusions.insert(exclusions.end(), intervals.begin(), intervals.end());
          } else if (pic.wrap_side == "left" || (pic.wrap_side != "right" && x1 - left >= right - x2)) {
            exclusions.emplace_back(x1, right);
          } else {
            exclusions.emplace_back(left, x2);
          }
          continue;
        }
        auto exclusion = item.bounds;
        exclusion.Outset(gfx::Outsets::TLBR(pic.distance.top(), pic.distance.left(), pic.distance.bottom(), pic.distance.right()));
        exclusion.Offset(section->margin_left - section->LeftMargin(page.number.value), -page.body_top);
        exclusion = exclusion_axes(exclusion);
        if (exclusion.bottom() <= flow.y || exclusion.x() >= right || exclusion.right() <= left) continue;
        if (exclusion.y() > flow.y) { limit = std::min(limit, exclusion.y()); continue; }
        if (pic.wrap == FloatingPicture::Wrap::kTopBottom ||
            (exclusion.x() <= left && exclusion.right() >= right)) {
          next_y = std::max(next_y, exclusion.bottom());
          continue;
        }
        limit = std::min(limit, exclusion.bottom());
        if (pic.wrap_side == "bothSides") {
          exclusions.emplace_back(exclusion.x(), exclusion.right());
          continue;
        }
        if (pic.wrap_side == "left" || (pic.wrap_side != "right" && exclusion.x() - left >= right - exclusion.right()))
          right = std::min(right, exclusion.x());
        else left = std::max(left, exclusion.right());
        if (right <= left) next_y = std::max(next_y, exclusion.bottom());
      }
      if (prefix && (next_y > flow.y || contour || !exclusions.empty())) {
        flow.y = prefix->bottom;
        prefix.reset();
        continue;
      }
      if (next_y > flow.y) {
        flow.y = next_y;
        if (flow.y >= height - page.footnote_height) advance_column(flow, false);
        continue;
      }
      if (contour || !exclusions.empty() || needs_full_line) {
        auto spans = AvailableSpans(left, right, std::move(exclusions));
        if (needs_full_line && (spans.size() != 1 || spans.front().first != column.x() ||
                                spans.front().second != column.right())) spans.clear();
        if (spans.empty()) {
          if (contour) {
            flow.y += std::max(1, std::min(std::max(band_height, BlockFont(block).GetHeight()), height - page.footnote_height - flow.y));
            if (flow.y >= height - page.footnote_height) advance_column(flow, false);
            band_height = 1;
            continue;
          }
          if (limit < height - page.footnote_height && limit > flow.y) flow.y = limit;
          else advance_column(flow, false);
          continue;
        }
        if (block.bidi) std::ranges::reverse(spans);
        std::tie(left, right) = spans.front();
        if ((contour || spans.size() > 1) && first < length) {
          struct Slice {
            gfx::Rect bounds;
            size_t begin, end;
          };
          std::vector<Slice> slices;
          size_t cursor = first;
          int row_height = 0;
          bool page_break = false, column_break = false, clear_all = false;
          for (const auto& [start, end] : spans) {
            // Shape enough following text to establish the first real line break.
            size_t count = std::min<size_t>(length - cursor, 256);
            WordLine line_info;
            size_t consumed;
            for (;;) {
              if (count < length - cursor && U16_IS_LEAD(text[cursor + count - 1])) ++count;
              WordMetrics metrics;
              measure_range(cursor, cursor + count, end - start, metrics);
              const auto& lines = metrics.lines;
              if (count == length - cursor || lines.size() >= 3) {
                line_info = lines.front();
                consumed = lines.size() == 1 ? count : std::min(count, lines[1].start);
                break;
              }
              count = std::min(length - cursor, count * 2);
            }
            if (!consumed) break;
            const int top = !first && cursor ? paragraph_insets.top() : 0;
            slices.push_back({{start, page.body_top + flow.y + top, end - start, line_info.bottom},
                              cursor, cursor + consumed});
            row_height = std::max(row_height, top + line_info.bottom);
            cursor += consumed;
            page_break = line_info.page_break_after;
            column_break = line_info.column_break_after;
            const auto clear = line_info.clear;
            // Spans are in reading order, including for bidi paragraphs.
            clear_all = clear == Run::Clear::kAll || (spans.size() > 1 &&
                ((clear == Run::Clear::kLeft && slices.size() != 1) ||
                 (clear == Run::Clear::kRight && slices.size() != spans.size())));
            const bool next_region = clear == Run::Clear::kLeft && slices.size() == 1 && spans.size() > 1;
            if (cursor == length || page_break || column_break || clear_all ||
                (text[cursor - 1] == u'\n' && !next_region)) break;
          }
          if (!slices.empty()) {
            if (contour && row_height > band_height) { band_height = row_height; continue; }
            band_height = 1;
            const auto notes = MeasureNotes(doc, block, width, height, {{row_height, 0, false}},
                                            placed_notes_, first, cursor);
            int reserve = notes.empty() ? 0 : separator_reserve(page);
            for (const auto& note : notes) reserve = base::ClampAdd(reserve, note.height);
            if (row_height > limit - flow.y && limit < height - page.footnote_height && limit > flow.y) {
              flow.y = limit;
              continue;
            }
            const int divider_limit = std::max(0, height - page.footnote_height - row_height);
            const int divider = endnote_divider(block, flow, divider_limit, false);
            if (row_height + divider > limit - flow.y && limit < height - page.footnote_height && limit > flow.y) {
              flow.y = limit;
              continue;
            }
            if (row_height + divider > height - page.footnote_height - flow.y - reserve &&
                (flow.y > column_top_ || page.footnote_height || column_top_)) {
              advance_column(flow, false);
              continue;
            }
            flow.y += endnote_divider(block, flow, divider_limit, true);
            for (const auto& slice : slices) {
              auto bounds = slice.bounds;
              bounds.Offset(0, divider);
              place(flow.page, index, bounds, 0, slice.bounds.height(), slice.begin);
              auto& piece = pages[flow.page].pieces.back();
              if (&slice == &slices.front()) number_line(flow.page, first ? 0 : paragraph_insets.top(), false);
              piece.text_start = slice.begin;
              piece.text_end = slice.end;
            }
            flow.y = base::ClampAdd(flow.y, row_height);
            for (const auto& note : notes) place_note(note, flow.page, flow.y);
            first = cursor;
            needs_full_line = clear_all;
            measured_width = -1;
            if (page_break || column_break) advance_column(flow, page_break);
            if (first == length && !needs_full_line) break;
            continue;
          }
        }
      }
      const int w = std::max(1, right - left);
      if (measured_width != w) {
        measured = {};
        measured_from = first;
        line = 0;
        measured_width = w;
        measure_range(first, length, w, measured);
      }
      const auto& lines = measured.lines;
      const int from = line ? lines[line - 1].bottom : 0;
      const int baseline_offset = prefix ? std::max(0, prefix->baseline - BlockFont(block).GetBaseline() - paragraph_insets.top()) : 0;
      if (!contour && limit < height - page.footnote_height && lines[line].bottom - from > limit - flow.y &&
          lines[line].bottom - from > band_height) {
        band_height = lines[line].bottom - from;
        continue;
      }
      band_height = 1;
      size_t end = line;
      const auto notes = MeasureNotes(doc, block, width, height, lines, placed_notes_, measured_from);
      const int divider_limit = std::max(0, height - page.footnote_height - (lines[line].bottom - from));
      const int divider = endnote_divider(block, flow, divider_limit, false);
      int reserve = 0;
      auto next_note = std::ranges::lower_bound(notes, line, {}, &MeasuredNote::line);
      auto first_note = next_note;
      while (end < lines.size()) {
        while (next_note != notes.end() && next_note->line == end) {
          if (!reserve) reserve = separator_reserve(page);
          reserve = base::ClampAdd(reserve, next_note->height);
          ++next_note;
        }
        if (lines[end].bottom - from + baseline_offset > limit - flow.y - reserve - divider) break;
        if (prefix) { ++end; break; }
        if (lines[end].page_break_after || lines[end].column_break_after ||
            lines[end].clear == Run::Clear::kAll) { ++end; break; }
        ++end;
      }
      if (!prefix && end < lines.size() && end > line && lines[end - 1].clear != Run::Clear::kAll &&
          !lines[end - 1].column_break_after && !lines[end - 1].page_break_after && limit == height - page.footnote_height) {
        const int room = limit - column_top_;
        if (block.keep_lines && !first && flow.y > column_top_ && lines.back().bottom <= room) {
          advance_column(flow, false);
          continue;
        }
        if (block.widow_control) {
          if (end == line + 1 && flow.y > column_top_ && lines[end].bottom - from <= room) {
            advance_column(flow, false);
            continue;
          }
          if (lines.size() - end == 1 && end > line + 2) --end;
        }
      }
      if (end == line) {
        if (prefix) { flow.y = prefix->bottom; prefix.reset(); continue; }
        if (limit < height - page.footnote_height && limit > flow.y) { flow.y = limit; continue; }
        if (flow.y > column_top_ || page.footnote_height || column_top_) { advance_column(flow, false); continue; }
        ++end;
      }
      const bool page_break = lines[end - 1].page_break_after;
      const bool column_break = lines[end - 1].column_break_after;
      const int extent = std::max(1, lines[end - 1].bottom - from);
      flow.y += endnote_divider(block, flow, divider_limit, true);
      place(flow.page, index, {left, page.body_top + flow.y + baseline_offset, w, extent}, 0, extent, first);
      auto& piece = pages[flow.page].pieces.back();
      if (!prefix && !vertical) number_lines(flow.page, lines, line, end, measured.insets.top());
      piece.text_start = first;
      piece.text_end = end == lines.size() ? length : measured_from + lines[end].start;
      first = piece.text_end;
      const int row_bottom = prefix ? prefix->bottom : 0;
      flow.y = std::max(row_bottom, static_cast<int>(base::ClampAdd(flow.y, extent, baseline_offset)));
      if (join_next && first == length && !page_break && !column_break &&
          (text.empty() || text.back() != u'\n')) {
        const size_t last_start = measured_from + lines[end - 1].start;
        auto tail = WordFragment(block, last_start, length);
        for (auto& run : tail.runs) {
          auto value = cache[index].field_values.find(run.origin);
          if (value != cache[index].field_values.end()) run.text = value->second;
        }
        auto insets = paragraph_insets;
        if (last_start) insets.set_top(0);
        const int available = std::max(1, w - insets.width());
        int used;
        if (tail.UsesInlineLayout()) {
          WordMetrics last;
          MeasureText(doc, tail, insets, w, last);
          used = last.text_width;
        } else used = WordFieldLayout(tail, tail.runs).MeasureSpan(available, true).width();
        used = std::clamp(used + std::max(0, FirstIndent(tail)), 0, available);
        const int slack = available - used;
        const bool centered = block.alignment == "center";
        const int offset = centered ? slack / 2 : (block.alignment == "right" || block.bidi) ? slack : 0;
        const int x = left + insets.left() + offset;
        const int last_height = lines[end - 1].bottom - (end > 1 ? lines[end - 2].bottom : 0);
        const int last_top = vertical ? flow.y - last_height + insets.top() : piece.bounds.bottom() - page.body_top - last_height + insets.top();
        previous_line.emplace(JoinedLine{{flow.page, last_top}, column_, block.bidi ? left : x + used,
                                         block.bidi ? x : right, flow.y, BlockFont(block).GetBaseline()});
      }
      const bool shared_first = prefix.has_value();
      prefix.reset();
      for (auto n = first_note; n != notes.end() && n->line < end; ++n) place_note(*n, flow.page, flow.y);
      line = end;
      needs_full_line = lines[end - 1].clear == Run::Clear::kAll;
      if (needs_full_line) {
        measured_width = -1;
        continue;
      }
      if (page_break || column_break) advance_column(flow, page_break);
      else if (shared_first && end < lines.size()) { measured_width = -1; continue; }
      else if (end < lines.size()) {
        if (limit < height - page_at(flow.page).footnote_height && limit > flow.y) flow.y = limit;
        else if (limit == height - page_at(flow.page).footnote_height) advance_column(flow, false);
      }
      if (end == lines.size()) break;
    } while (true);
  };
  auto place_text_box = [&](size_t& i, size_t fallback_page) {
    const auto& b = doc.blocks[i];
    const auto anchor_block = doc.BookmarkBlock({b.float_anchor, 0});
    const auto anchor_page = anchor_block < starts_.size() && starts_[anchor_block] != SIZE_MAX ? starts_[anchor_block] : fallback_page;
    const auto& page = page_at(anchor_page);
    const auto bounds = b.shape_anchor.ResizedBounds(*section, page.number.value, b.bounds);
    size_t end = i;
    int needed = 0;
    while (end < doc.blocks.size() && doc.blocks[end].floating_text && doc.blocks[end].shape == b.shape)
      needed = base::ClampAdd(needed, Measure(doc, end++, std::max(1, bounds.width()), cache).back().bottom);
    auto piece = std::ranges::find(page.pieces, anchor_block, &WordPiece::block);
    const auto offset = b.shape_anchor.Offset(*section, piece == page.pieces.end() ? gfx::Rect() :
        b.shape_anchor.layout_in_cell ? piece->cell_bounds.value_or(piece->bounds) : piece->bounds, page.number.value,
        piece != page.pieces.end() && doc.blocks[anchor_block].row >= 0);
    std::shared_ptr<const gfx::Transform> rotation;
    if (b.shape_anchor.orientation) {
      const auto& frame = b.shape_anchor.cell_drawing;
      const auto scaled = b.shape_anchor.relative_size.Resolve(*section, page.number.value, frame.size());
      const double sx = frame.width() ? double(scaled.width()) / frame.width() : 1.;
      const double sy = frame.height() ? double(scaled.height()) / frame.height() : 1.;
      gfx::Transform placement;
      placement.Translate(offset.x() + frame.x() * (1 - sx), offset.y() + frame.y() * (1 - sy));
      placement.Scale(sx, sy);
      gfx::Transform inverse;
      if (placement.GetInverse(&inverse)) rotation = std::make_shared<gfx::Transform>(placement * *b.shape_anchor.orientation * inverse);
    }
    auto box_piece = [&](size_t block, gfx::Rect area, int source_y, int full, size_t character) {
      place(anchor_page, block, area, source_y, full, character);
      page_at(anchor_page).pieces.back().textbox_orientation = rotation;
    };
    if (b.linked_textbox) {
      if (!indexed_textboxes_) IndexTextBoxes(doc);
      auto slices = textbox_slices_.find(i);
      if (slices != textbox_slices_.end()) {
        int used = 0;
        for (const auto& slice : slices->second) used += slice.height;
        const int spare = std::max(0, bounds.height() - used);
        int y = bounds.y() + offset.y() + (b.bottom_anchor ? spare : b.center_anchor ? spare / 2 : 0);
        for (const auto& slice : slices->second) {
          box_piece(slice.block, gfx::Rect(bounds.x() + offset.x(), y, bounds.width(), slice.height),
                0, slice.height, slice.begin);
          auto& visible = page_at(anchor_page).pieces.back();
          visible.textbox_frame = i;
          visible.text_start = slice.begin;
          visible.text_end = slice.end;
          y += slice.height;
        }
        i = end;
        return;
      }
    }
    const int box_height = b.autofit_text_box ? needed : bounds.height();
    if (b.autofit_text_box) page_at(anchor_page).textbox_height_changes[b.shape] = box_height - bounds.height();
    const int spare = std::max(0, box_height - needed);
    int y = bounds.y() + offset.y() + (b.bottom_anchor ? spare : b.center_anchor ? spare / 2 : 0);
    const int limit = base::ClampAdd(bounds.y(), box_height, offset.y());
    const bool shorten = b.shape_overflow == TextOverflow::kEllipsis && needed > box_height;
    for (; i < end; ++i) {
      const int h = cache[i].lines.back().bottom;
      const int remaining = std::max(0, limit - y);
      if (b.shape_overflow != TextOverflow::kOverflow && !remaining) { i = end; break; }
      const bool final_line = shorten && (h > remaining ||
          (i + 1 < end && cache[i + 1].lines.front().bottom > remaining - h));
      if (final_line) {
        const auto& block = doc.blocks[i];
        const auto text = block.Text();
        const auto& lines = cache[i].lines;
        const auto hidden = std::ranges::upper_bound(lines, remaining, {}, &WordLine::bottom);
        size_t available = hidden == lines.end() ? text.size() : std::min(hidden->start, text.size());
        std::vector<size_t> boundaries{0};
        base::i18n::BreakIterator chars(text, base::i18n::BreakIterator::BREAK_CHARACTER);
        if (chars.Init()) while (chars.Advance() && chars.pos() <= available) boundaries.push_back(chars.pos());
        // Shape the shortened run sequence with the normal paragraph fonts and
        // insets. Choose a grapheme boundary that leaves room for the ellipsis.
        auto fits = [&](size_t length) {
          auto trial = WordFragment(block, 0, length);
          trial.runs.back().text += u'…';
          WordMetrics metrics;
          return MeasureText(doc, trial, WordInsets(doc, i), bounds.width(), metrics).back().bottom <= remaining;
        };
        auto first_hidden = std::partition_point(boundaries.begin(), boundaries.end(), fits);
        const size_t cut = first_hidden == boundaries.begin() ? 0 : *std::prev(first_hidden);
        box_piece(i, gfx::Rect(bounds.x() + offset.x(), y, bounds.width(), remaining), 0, remaining, 0);
        auto& visible = page_at(anchor_page).pieces.back();
        visible.text_end = cut;
        visible.ellipsis = true;
        i = end;
        break;
      }
      const int shown = b.shape_overflow == TextOverflow::kOverflow ? h : std::min(h, remaining);
      box_piece(i, gfx::Rect(bounds.x() + offset.x(), y, bounds.width(), shown), 0, h, 0);
      y = base::ClampAdd(y, h);
    }
  };
  cache.resize(doc.blocks.size());
  Flow flow{page_, used_height_};
  auto finish_float = [&] {
    if (floating_table_ && i >= floating_table_->end) {
      flow = floating_table_->anchor;
      column_ = floating_table_->column;
      column_top_ = floating_table_->column_top;
      floating_table_.reset();
    }
  };
  while (i < doc.blocks.size()) {
    finish_float();
    const auto& b = doc.blocks[i];
    // A float may be anchored to the first page of a paragraph that spans
    // several pages. Finish its group before publishing any of those pages.
    if (i != next_block_ && !b.floating_text &&
        ((cells_.empty() && flow.page >= page_goal) || (!deadline.is_null() && base::TimeTicks::Now() >= deadline)))
      break;
    if (b.section != section_) enter_section(b.section, flow);
    width = std::max(1, section->paper_width - section->margin_left - section->margin_right);
    if (section->ColumnCount() > 1) width = section->ColumnBounds(column_).width();
    if (section->vertical_text && !b.floating_text && flow.y && flow.page < pages.size() &&
        !pages[flow.page].pieces.empty() && vertical_paragraph(b) != pages[flow.page].pieces.back().vertical_section)
      advance_column(flow, true);
    if (b.frame && b.body_paragraph && b.row < 0 && !b.floating_text) {
      const auto& frame = *b.frame;
      size_t end = i + 1;
      while (!frame.drop_lines && end < doc.blocks.size()) {
        const auto& next = doc.blocks[end];
        if (next.section != b.section || !next.body_paragraph || next.row >= 0 ||
            !SameTextFrame(b, next) || doc.blocks[end - 1].ends_section) break;
        ++end;
      }
      // A run of frames is positioned against the next ordinary paragraph.
      size_t anchor = end;
      while (anchor < doc.blocks.size() && doc.blocks[anchor].section == b.section && doc.blocks[anchor].frame)
        ++anchor;
      if (b.page_break || (anchor < doc.blocks.size() && doc.blocks[anchor].section == b.section && doc.blocks[anchor].page_break)) {
        if (flow.y || column_) advance_column(flow, true);
      } else if (flow.y > column_top_ && anchor < doc.blocks.size() && doc.blocks[anchor].section == b.section) {
        const int remaining = page_at(flow.page).BodyHeight() - pages[flow.page].footnote_height - flow.y;
        if (Measure(doc, anchor, width, cache).front().bottom > remaining) advance_column(flow, false);
      }
      width = section->ColumnBounds(column_).width();
      if (frame.drop_lines && anchor < doc.blocks.size() && doc.blocks[anchor].section == b.section &&
          doc.blocks[anchor].body_paragraph && doc.blocks[anchor].row < 0) {
        const auto& body = doc.blocks[anchor];
        const auto& lines = Measure(doc, anchor, width, cache);
        const auto& insets = cache[anchor].insets;
        const size_t count = std::min<size_t>(frame.drop_lines, lines.size());
        const int measured = lines[count - 1].bottom - insets.top() - (count == lines.size() ? insets.bottom() : 0);
        const int height = std::max(1, base::ClampRound(double(measured) * frame.drop_lines / count));
        if (flow.y > column_top_ && height + insets.top() >
            page_at(flow.page).BodyHeight() - pages[flow.page].footnote_height - flow.y) {
          advance_column(flow, false);
          continue;
        }
        const int natural = std::clamp(WordFieldLayout(b, b.runs).MeasureSpan(width, true).width() +
                                       WordInsets(doc, i).width(), 1, width);
        const int source_height = std::max(1, Measure(doc, i, natural, cache).back().bottom);
        const int cap_width = std::clamp(base::ClampCeil(double(natural) * height / source_height), 1, width);
        auto& page = page_at(flow.page);
        const auto column = section->ColumnBounds(column_);
        const int start = body.bidi ? column.right() - WordSideIndent(body, true) : column.x() + ParagraphTextLeft(body);
        int x = body.bidi ? start - cap_width : start;
        if (frame.margin_cap)
          x = body.bidi ? column.right() + frame.horizontal_space : column.x() - frame.horizontal_space - cap_width;
        const int top = flow.y + insets.top();
        gfx::Rect box(x, top + page.body_top, cap_width, height);
        place(flow.page, i, box, 0, height, 0);
        page.pieces.back().drop_cap_source = gfx::Size(natural, source_height);
        if (!frame.margin_cap) {
          // Exclude the leading edge through the cap so short lines cannot fit in its indent.
          const int left = body.bidi ? x - frame.horizontal_space : column.x();
          const int right = body.bidi ? column.right() : x + cap_width + frame.horizontal_space;
          page.frame_exclusions.emplace_back(left, flow.y, std::max(1, right - left), top - flow.y + height);
        }
        ++i;
        continue;
      }
      int frame_width = frame.width;
      if (frame_width <= 0) {
        for (size_t n = i; n < end; ++n) {
          const auto& block = doc.blocks[n];
          int natural = WordFieldLayout(block, block.runs).MeasureSpan(width, true).width() + WordInsets(doc, n).width();
          for (const auto& image : block.pictures)
            natural = base::ClampAdd(natural, InlineObjectSize(image).width());
          frame_width = std::max(frame_width, std::clamp(natural, 1, width));
        }
      }
      int content_height = 0;
      for (size_t n = i; n < end; ++n)
        content_height = base::ClampAdd(content_height, Measure(doc, n, frame_width, cache).back().bottom);
      int height = frame.height_rule == "exact" && frame.height > 0 ? frame.height :
          std::max(content_height, frame.height_rule.empty() || frame.height_rule == "atLeast" ? frame.height : 0);
      auto& page = page_at(flow.page);
      auto column = section->ColumnBounds(column_);
      FloatingPicture position;
      position.horizontal = {frame.horizontal.empty() ? "text" : frame.horizontal, frame.x_align, frame.x_align.empty() ? frame.x : 0};
      position.vertical = {frame.vertical.empty() ? "text" : frame.vertical, frame.y_align, frame.y_align.empty() ? frame.y : 0};
      position.image.size = {frame_width, height};
      auto box = position.Bounds(*section, page.number.value, column, page.body_top + flow.y);
      box.Offset(section->margin_left - section->LeftMargin(page.number.value), 0);
      gfx::Rect wrap_bounds = box;
      int y = box.y();
      for (; i < end; ++i) {
        const int full = cache[i].lines.back().bottom;
        const int shown = std::clamp(box.bottom() - y, 0, full);
        gfx::Rect bounds(box.x(), y, frame_width, shown);
        place(flow.page, i, bounds, 0, full, 0);
        const auto& paragraph = doc.blocks[i];
        bounds.Offset(WordMirrorOffset(paragraph, flow.page), 0);
        if (const auto& edges = paragraph.paragraph_borders) {
          bounds.Outset(gfx::Outsets::TLBR(0, std::max(0, BorderInset((*edges)[0]) - ParagraphTextLeft(paragraph)),
              0, std::max(0, BorderInset((*edges)[1]) - WordSideIndent(paragraph, true))));
        }
        wrap_bounds.Union(bounds);
        y = base::ClampAdd(y, shown);
      }
      if (frame.wrap != "none" && frame.wrap != "notBeside") {
        wrap_bounds.Outset(gfx::Outsets::VH(frame.vertical_space, frame.horizontal_space));
        wrap_bounds.Offset(0, -page.body_top);
        page.frame_exclusions.push_back(wrap_bounds);
      } else {
        page.frame_exclusions.emplace_back(column.x(), box.y() - page.body_top - frame.vertical_space,
            column.width(), box.height() + 2 * frame.vertical_space);
      }
      continue;
    }
    if (b.floating_text) {
      place_text_box(i, flow.page);
      continue;
    }
    const int height = page_at(flow.page).BodyHeight();
    if (b.row < 0) {
      if (i + 1 < doc.blocks.size() && JoinedByStyleSeparator(b, doc.blocks[i + 1])) {
        bool more;
        do {
          more = i + 1 < doc.blocks.size() && JoinedByStyleSeparator(doc.blocks[i], doc.blocks[i + 1]);
          flow_columns(i++, flow, more);
        } while (more);
        continue;
      }
      if (vertical_paragraph(b) || section->ColumnCount() > 1 || !b.floating_pictures.empty() ||
          (flow.page < pages.size() && (!pages[flow.page].pictures.empty() || !pages[flow.page].frame_exclusions.empty())) ||
          std::ranges::any_of(b.runs, [](const Run& run) { return run.column_break; })) {
        flow_columns(i++, flow);
        continue;
      }
      if (flow.y && b.keep_next && keep_height_[i] < 0) {
        // Resolve only the chain reached by this batch. Measuring all headings
        // up front would make the first page wait for the end of the document.
        size_t end = i;
        while (end + 1 < doc.blocks.size() && doc.blocks[end].keep_next &&
               keep_height_[end] < 0 && doc.blocks[end + 1].section == section_ && doc.blocks[end + 1].row < 0 &&
               !doc.blocks[end + 1].floating_text && !doc.blocks[end + 1].page_break)
          ++end;
        if (keep_height_[end] < 0) keep_height_[end] = 0;
        while (end > i) {
          const auto& next = doc.blocks[end];
          const auto& lines = Measure(doc, end, width, cache);
          const bool two = next.widow_control && lines.size() > 1 && !lines.front().page_break_after;
          const int following = keep_height_[end] ? keep_height_[end] :
              (next.keep_lines ? lines.back().bottom : lines[two ? 1 : 0].bottom);
          --end;
          keep_height_[end] = base::ClampAdd(Measure(doc, end, width, cache).back().bottom, following);
        }
      }
      if (flow.y && keep_height_[i] <= height && keep_height_[i] > height - page_at(flow.page).footnote_height - flow.y)
        flow = {flow.page + 1, 0};
      flow_block(i, section->margin_left, width, flow);
      ++i;
      continue;
    }
    auto row_edges = [&](size_t first) {
      const auto& row = doc.blocks[first];
      size_t end = first;
      int columns = 1;
      while (end < doc.blocks.size() && doc.blocks[end].row == row.row &&
             doc.blocks[end].table_id == row.table_id && doc.blocks[end].inserted_table == row.inserted_table) {
        columns = std::max(columns, doc.blocks[end].column + doc.blocks[end].grid_span);
        ++end;
      }
      return std::pair(end, columns);
    };
    const auto [end, columns] = row_edges(i);
    auto same_table = [&](const Block& other) {
      return other.row >= 0 && other.table_id == b.table_id && other.inserted_table == b.inserted_table &&
             other.section == b.section;
    };
    const bool table_start = !i || !same_table(doc.blocks[i - 1]);
    if (table_start) {
      wrapped_table_.reset();
      autofit_blocks_ = {};
      autofit_edges_.clear();
      autofit_widths_ = {};
      size_t last = i;
      bool requested = false;
      while (last < doc.blocks.size() && same_table(doc.blocks[last])) {
        const auto& cell = doc.blocks[last];
        requested |= cell.nowrap_width.has_value() || cell.cell_preferred_width > 0 || cell.cell_preferred_percent > 0;
        ++last;
      }
      if (requested) autofit_blocks_ = gfx::Range(i, last);
    }
    auto fitted_width = [&](int requested, int available) {
      const auto key = std::pair(requested, available);
      if (!autofit_blocks_.is_empty() && autofit_widths_ != key) {
        autofit_edges_ = AutoFitGrid(doc, autofit_blocks_, requested, available);
        autofit_widths_ = key;
      }
      return autofit_edges_.empty() ? requested : autofit_edges_.back();
    };
    const gfx::Rect container = b.table_container ? b.table_container->Bounds(width) : gfx::Rect(width, 1);
    auto natural_width = [&](const Block& cell) {
      const int available = container.width();
      return fitted_width(WordTableCell::TableWidth(available, cell.grid_total, cell.table_width, cell.table_percent), available);
    };
    auto geometry = [&](const Block& cell, int column_count) {
      const int table = wrapped_table_ ? fitted_width(wrapped_table_->width, wrapped_table_->width) : natural_width(cell);
      const int denominator = cell.grid_total ? cell.grid_total : std::max(cell.table_columns, column_count);
      auto edge = [&](int value) { return base::ClampRound(double(table) * value / denominator); };
      const bool fitted = static_cast<size_t>(cell.column + cell.grid_span) < autofit_edges_.size();
      const int left = fitted ? autofit_edges_[cell.column] : edge(cell.grid_total ? cell.grid_start : cell.column);
      const int right = fitted ? autofit_edges_[cell.column + cell.grid_span] : edge(cell.grid_total ? cell.grid_end : cell.column + cell.grid_span);
      const int origin = wrapped_table_ ? wrapped_table_->x :
          WordTableOrigin(container.width(), table, cell.table_indent, cell.rtl_table, cell.table_alignment);
      const int x = section->ColumnBounds(column_).x() + container.x() + origin + (cell.rtl_table ? table - right : left);
      const int cell_width = std::max(1, right - left);
      return std::pair(x + (floating_table_ ? floating_table_->shift : 0), cell_width);
    };
    // For a rotated cell the row height is the line length. Find the shortest
    // length at which all paragraphs fit side by side in the grid column.
    auto vertical_height = [&](size_t first, size_t end, int width) {
      int low = std::max(1, doc.blocks[first].row_min_height);
      for (size_t j = first; j < end; ++j) {
        const auto& paragraph = doc.blocks[j];
        if (paragraph.floating_text) continue;
        auto text = MakeText(paragraph);
        text->SetWordWrapBehavior(gfx::IGNORE_LONG_WORDS);
        text->SetDisplayRect(gfx::Rect(1, 100000));
        int longest = text->GetContentWidth();
        for (const auto& object : paragraph.pictures) longest = std::max(longest, InlineObjectSize(object).width());
        low = std::max(low, std::min(height, int(base::ClampAdd(longest, WordInsets(doc, j).width()))));
      }
      int high = std::max(low, height);
      auto fits = [&](int length) {
        int remaining = width;
        for (size_t j = first; j < end; ++j) {
          if (doc.blocks[j].floating_text) continue;
          remaining -= Measure(doc, j, length, cache).back().bottom;
          if (remaining < 0) return false;
        }
        return true;
      };
      while (low < high) {
        int mid = low + (high - low) / 2;
        if (fits(mid)) high = mid;
        else low = mid + 1;
      }
      return low;
    };
    auto row_height = [&](size_t first, size_t last, int column_count) {
      if (doc.blocks[first].row_exact_height) {
        int bottom = 0;
        for (size_t j = first; j < last; ++j)
          bottom = std::max(bottom, doc.blocks[j].cell_margins.bottom());
        return doc.blocks[first].row_exact_height + bottom;
      }
      int needed = doc.blocks[first].row_min_height;
      int column = -1, total = 0;
      for (size_t j = first; j < last; ++j) {
        const auto& cell = doc.blocks[j];
        if (cell.merge_anchor || cell.floating_text) continue;
        if (column != cell.column) { column = cell.column; total = 0; }
        if (cell.cell_direction != Block::CellDirection::kHorizontal) {
          size_t after = j + 1;
          while (after < last && doc.blocks[after].column == cell.column) ++after;
          total = vertical_height(j, after, geometry(cell, column_count).second);
          j = after - 1;
        } else total = base::ClampAdd(total, Measure(doc, j, geometry(cell, column_count).second, cache).back().bottom);
        needed = std::max(needed, total);
      }
      return needed;
    };
    if (b.table_position && !floating_table_) {
      const auto& placement = *b.table_position;
      int total = 0;
      size_t last = i;
      while (last < doc.blocks.size() && doc.blocks[last].table_position == b.table_position) {
        if (doc.blocks[last].row < 0) { ++last; continue; }
        auto [after, count] = row_edges(last);
        total = base::ClampAdd(total, std::max(1, row_height(last, after, count)));
        last = after;
      }
      const Flow anchor = flow;
      const auto column = section->ColumnBounds(column_);
      const int table_width = natural_width(b);
      auto locate = [&] {
        auto& page = page_at(flow.page);
        auto box = placement.Bounds(*section, page.number.value, column, page.body_top + flow.y, {table_width, total});
        box.Offset(section->margin_left - section->LeftMargin(page.number.value), -page.body_top);
        // Placed tables follow document order, which can differ from vertical order.
        if (placement.allow_overlap && !page.has_nonoverlapping_table) return box;
        std::vector<const gfx::Rect*> obstacles;
        for (const auto& placed : page.placed_tables) {
          if ((!placement.allow_overlap || !placed.allow_overlap) &&
              placed.bounds.right() > box.x() && box.right() > placed.bounds.x())
            obstacles.push_back(&placed.bounds);
        }
        std::ranges::sort(obstacles, {}, [](const gfx::Rect* r) { return r->y(); });
        for (const auto* obstacle : obstacles)
          if (box.Intersects(*obstacle)) box.set_y(obstacle->bottom());
        return box;
      };
      auto box = locate();
      auto needs_next_page = [&] {
        const auto& page = page_at(flow.page);
        const int available = page.BodyHeight() - page.footnote_height;
        return (flow.y || !page.placed_tables.empty()) && box.y() > 0 && box.bottom() > available &&
               (total <= available || box.y() >= available);
      };
      while (needs_next_page()) {
        flow = {flow.page + 1, 0};
        box = locate();
      }
      const int origin = column.x() + container.x() + WordTableOrigin(container.width(), table_width,
          b.table_indent, b.rtl_table, b.table_alignment);
      floating_table_.emplace(anchor, last, box.x(), table_width, box.x() - origin, column_, column_top_, placement.distance, placement.allow_overlap);
      flow.y = std::clamp(box.y(), -page_at(flow.page).body_top, std::max(0, page_at(flow.page).BodyHeight() - 1));
    }
    const auto& table_page = page_at(flow.page);
    std::optional<int> constrained_height;
    if (!floating_table_ && section->clip_rows_constrained_by_floating_tables && cells_.empty() &&
        !table_page.floating_table_exclusions.empty() && row_height(i, end, columns) > table_page.BodyHeight()) {
      const int natural = natural_width(b);
      const int x = section->ColumnBounds(column_).x() + container.x() +
          WordTableOrigin(container.width(), natural, b.table_indent, b.rtl_table, b.table_alignment);
      const int bottom = std::max(flow.y, table_page.BodyHeight() - table_page.footnote_height);
      gfx::Rect area(x, flow.y, natural, bottom - flow.y);
      int clear = flow.y;
      for (const auto& rect : table_page.floating_table_exclusions)
        if (rect.Intersects(area)) clear = std::max(clear, rect.bottom());
      if (clear > flow.y) {
        const int page_edge = table_page.height - table_page.body_top;
        flow.y = std::min(page_edge, clear);
        constrained_height = page_edge - flow.y;
      }
    }
    if (!constrained_height && table_start && !floating_table_ && !table_page.frame_exclusions.empty()) {
      auto column = section->ColumnBounds(column_);
      column.set_x(column.x() + container.x());
      column.set_width(container.width());
      const int page_end = table_page.BodyHeight() - table_page.footnote_height;
      const int natural = natural_width(b);
      const int origin = column.x() + WordTableOrigin(column.width(), natural, b.table_indent, b.rtl_table, b.table_alignment);
      // Look ahead only through rows that can reach an exclusion on this page.
      // Use the same grid and row measurement as the eventual placement.
      auto table_bottom = [&](int limit, bool check_cells) {
        int y = flow.y;
        for (size_t r = i; r < doc.blocks.size() && same_table(doc.blocks[r]) && y < limit;) {
          auto [last, count] = row_edges(r);
          if (check_cells) {
            for (size_t j = r; j < last; ++j) {
              const auto& cell = doc.blocks[j];
              if (!cell.merge_anchor && !FitsConstrainedCell(cell, geometry(cell, count).second - WordInsets(doc, j).width()))
                return INT_MAX;
            }
          }
          y = base::ClampAdd(y, std::max(1, row_height(r, last, count)));
          r = last;
        }
        return y;
      };
      int last_bottom = flow.y;
      for (const auto& rect : table_page.frame_exclusions) {
        if (rect.y() < page_end && rect.x() < origin + natural && rect.right() > origin)
          last_bottom = std::max(last_bottom, std::min(page_end, rect.bottom()));
      }
      const int bottom = table_bottom(last_bottom, false);
      gfx::Rect normal(origin, flow.y, natural, std::max(0, bottom - flow.y));
      int clear_to = INT_MAX;
      HorizontalSpans occupied;
      for (const auto& rect : table_page.frame_exclusions) {
        if (normal.Intersects(rect)) clear_to = std::min(clear_to, rect.bottom());
        if (rect.bottom() > flow.y && rect.y() < bottom)
          occupied.emplace_back(rect.x(), rect.right());
      }
      if (clear_to != INT_MAX) {
        const int indent = b.table_alignment == WordTableAlignment::kStart ? b.table_indent : 0;
        const int left = column.x() + (b.rtl_table ? 0 : indent);
        const int right = column.right() - (b.rtl_table ? indent : 0);
        auto spans = AvailableSpans(left, right, std::move(occupied));
        if (b.rtl_table) std::ranges::reverse(spans);
        // Prefer a band that preserves the grid, then the widest remaining band.
        std::stable_sort(spans.begin(), spans.end(), [natural](auto a, auto b) {
          return std::min(natural, a.second - a.first) > std::min(natural, b.second - b.first);
        });
        for (auto [start, stop] : spans) {
          const int fit = std::min(natural, stop - start);
          if (fit < natural && (b.fixed_table_layout || b.table_width || b.table_percent ||
                                section->keep_table_width_beside_frames)) break;
          const int x = start + WordTableOrigin(stop - start, fit, 0, b.rtl_table, b.table_alignment);
          wrapped_table_ = TableBand{x - column.x(), fit};
          const int end_y = table_bottom(base::ClampAdd(page_end, 1), fit < natural);
          if (end_y <= page_end) {
            const gfx::Rect bounds(x, flow.y, fit, end_y - flow.y);
            if (std::ranges::none_of(table_page.frame_exclusions,
                                    [&](const gfx::Rect& rect) { return bounds.Intersects(rect); })) break;
          }
          wrapped_table_.reset();
        }
        if (!wrapped_table_) {
          flow.y = clear_to;
          if (flow.y >= page_end) advance_column(flow, false);
          continue;
        }
      }
    }
    const bool exact_row = constrained_height.has_value() || b.row_exact_height;
    int drawing_height = 0;
    if (!exact_row) for (size_t j = i; j < end; ++j) {
      const auto& cell = doc.blocks[j];
      if (cell.merge_anchor || cell.merge_end_row > cell.row) continue;
      if (cell.cell_direction != Block::CellDirection::kHorizontal && !cell.floating_text &&
          (j == i || doc.blocks[j - 1].column != cell.column)) {
        size_t after = j + 1;
        while (after < end && doc.blocks[after].column == cell.column) ++after;
        drawing_height = std::max(drawing_height, vertical_height(j, after, geometry(cell, columns).second));
      }
      const int64_t page_number = page_at(flow.page).number.value;
      for (const auto& picture : cell.floating_pictures) if (picture.layout_in_cell) {
        const int y = picture.vertical.align.empty() ? std::max(0, picture.vertical.offset) : 0;
        drawing_height = std::max(drawing_height, y + picture.relative_size.Resolve(*section, page_number, picture.image.size).height());
      }
      for (const auto& polygon : cell.polygons) if (polygon.anchor.layout_in_cell)
        drawing_height = std::max(drawing_height, polygon.anchor.ResizedBounds(*section, page_number, polygon.anchor.cell_drawing).bottom());
      if (cell.floating_text && cell.shape_anchor.layout_in_cell)
        drawing_height = std::max(drawing_height, cell.shape_anchor.ResizedBounds(*section, page_number, cell.shape_anchor.cell_drawing).bottom());
    }
    const int needed = constrained_height ? *constrained_height : std::max(drawing_height, exact_row || b.keep_row || b.repeat_header ?
        row_height(i, end, columns) : b.row_min_height);
    if (section->ColumnCount() > 1 && cells_.empty() && flow.y > column_top_) {
      const int available = page_at(flow.page).BodyHeight() - pages[flow.page].footnote_height;
      const int natural = needed ? needed : row_height(i, end, columns);
      if (natural <= available - column_top_ && natural > available - flow.y) {
        advance_column(flow, false);
        continue;
      }
    }
    int keep_together = needed;
    if (!constrained_height && flow.y && b.repeat_header && header_.table != b.table_id) {
      // Keep a multi-row header together when the whole prefix fits a fresh page.
      for (size_t j = end; j < doc.blocks.size() && doc.blocks[j].table_id == b.table_id &&
           doc.blocks[j].repeat_header && keep_together <= height;) {
        const auto [next, cols] = row_edges(j);
        keep_together = base::ClampAdd(keep_together, row_height(j, next, cols));
        j = next;
      }
      if (keep_together > height) keep_together = needed;
    }
    while (!constrained_height && page_at(flow.page).footnote_height && pages[flow.page].BodyHeight() - pages[flow.page].footnote_height <= flow.y)
      flow = {flow.page + 1, 0};
    if (!constrained_height && flow.y && keep_together > page_at(flow.page).BodyHeight() - pages[flow.page].footnote_height - flow.y)
      flow = {flow.page + 1, 0};
    if (b.endnote_paragraph) {
      const int first_line = std::max(1, Measure(doc, i, geometry(b, columns).second, cache).front().bottom);
      auto available = [&] { return page_at(flow.page).BodyHeight() - pages[flow.page].footnote_height; };
      if (flow.y && endnote_divider(b, flow, available() - first_line, false) +
          std::max(first_line, keep_together) > available() - flow.y) advance_column(flow, false);
      flow.y += endnote_divider(b, flow, available() - first_line, true);
    }
    if (!constrained_height) repeat_header(b, flow, exact_row && needed <= page_at(flow.page).BodyHeight() ? needed : 1);
    const bool record_header = b.repeat_header && b.table_id >= 0;
    if (record_header && header_.table != b.table_id) {
      header_ = {};
      header_.table = b.table_id;
      header_.page = flow.page;
      header_.top = page_at(flow.page).body_top + flow.y;
    }
    auto& start_page = page_at(flow.page);
    const size_t pieces_before = start_page.pieces.size();
    const size_t pictures_before = start_page.pictures.size();
    const size_t fills_before = start_page.cell_fills.size();
    const size_t borders_before = start_page.cell_borders.size();
    const Flow row_start = flow;
    Flow furthest{row_start.page, std::max(row_start.y,
        std::min(start_page.BodyHeight() - start_page.footnote_height, row_start.y + b.row_min_height))};
    // Reserve the same vertical slices for every cell. Footnotes can then
    // occupy the remaining page space without moving later columns.
    if (constrained_height) furthest.y = row_start.y + *constrained_height;
    else if (exact_row || drawing_height) {
      Flow top = row_start;
      for (int left = exact_row ? needed : drawing_height; left > 0;) {
        if (top.page != row_start.page) {
          top.y += endnote_divider(b, top, page_at(top.page).BodyHeight() - pages[top.page].footnote_height - 1, true);
          repeat_header(b, top, 1);
        }
        auto& page = page_at(top.page);
        const int extent = std::clamp(page.BodyHeight() - page.footnote_height - top.y, 0, left);
        if (extent) {
          furthest = {top.page, top.y + extent};
          page.body_extent = std::max(page.body_extent, furthest.y);
          left -= extent;
        }
        top = {top.page + 1, 0};
      }
    }
    // An automatically sized row that cannot fit on a fresh page must
    // continue onto following pages even when cantSplit is set.
    const bool flow_tall_row = b.keep_row && !exact_row &&
        needed > pages[row_start.page].BodyHeight() - pages[row_start.page].footnote_height - row_start.y;
    while (i < end) {
      const size_t first = i;
      const auto& cell = doc.blocks[first];
      while (i < end && doc.blocks[i].column == cell.column) ++i;
      if (cell.merge_anchor) {
        std::fill(starts_.begin() + first, starts_.begin() + i, row_start.page);
        continue;
      }
      const auto [x, cell_width] = geometry(cell, columns);
      Flow content = row_start;
      size_t first_piece = page_at(row_start.page).pieces.size();
      // The printable bounds of a vertically merged cell become known only
      // when its last row is laid out.
      const bool clipped = cell.merge_end_row > cell.row ? cell.merge_ends_exact : exact_row;
      if (clipped || cell.cell_direction != Block::CellDirection::kHorizontal) {
        cells_.emplace(std::max(cell.row, cell.merge_end_row),
                       LaidOutCell{first, x, cell_width, row_start, content, first_piece, 0, i, true});
        continue;
      }
      for (size_t j = first; j < i; ++j) {
        if (doc.blocks[j].floating_text) continue;
        if (!b.keep_row || flow_tall_row || (cell.merge_end_row > cell.row && exact_row)) { flow_block(j, x, cell_width, content); continue; }
        const auto& lines = Measure(doc, j, cell_width, cache);
        int full = lines.back().bottom;
        int extent = std::clamp(pages[content.page].BodyHeight() - pages[content.page].footnote_height - content.y, 0, full);
        place(content.page, j, gfx::Rect(x, pages[content.page].body_top + content.y, cell_width, extent), 0, full, 0);
        if (extent < full) {
          auto last = std::ranges::lower_bound(lines, extent, {}, &WordLine::bottom);
          if (last != lines.end() && ++last != lines.end())
            page_at(content.page).pieces.back().visible_text_end = last->start;
        }
        content.y += extent;
        for (const auto& note : MeasureNotes(doc, doc.blocks[j], width, pages[content.page].BodyHeight(), lines, placed_notes_))
          if (!note.line || lines[note.line - 1].bottom < extent) place_note(note, content.page, content.y);
      }
      size_t count = pages[row_start.page].pieces.size() - first_piece;
      cells_.emplace(std::max(cell.row, cell.merge_end_row),
                    LaidOutCell{first, x, cell_width, row_start, content, first_piece, count, i});
    }
    auto finished = cells_.upper_bound(b.row);
    for (auto it = cells_.begin(); !exact_row && it != finished; ++it)
      furthest = std::max(furthest, it->second.content_end);
    for (auto it = cells_.begin(); it != finished; ++it) {
      const auto& box = it->second;
      const auto& cell = doc.blocks[box.block];
      auto alignment = cell.EffectiveCellAlignment();
      if (section->top_align_cells_with_floats && alignment != Block::CellAlignment::kTop) {
        for (size_t j = box.block; j < box.end; ++j) {
          const auto& paragraph = doc.blocks[j];
          if (paragraph.floating_text || !paragraph.floating_pictures.empty() || !paragraph.polygons.empty()) {
            alignment = Block::CellAlignment::kTop;
            break;
          }
        }
      }
      auto top = [&](size_t p) { return p == box.start.page ? box.start.y : pages[p].repeated_height; };
      auto bottom = [&](size_t p) { return p == furthest.page ? furthest.y : pages[p].BodyHeight() - pages[p].footnote_height; };
      if (cell.cell_direction != Block::CellDirection::kHorizontal) {
        int length = 0;
        for (size_t p = box.start.page; p <= furthest.page; ++p)
          length = base::ClampAdd(length, std::max(0, bottom(p) - top(p)));
        length = std::max(1, length);
        int used = 0;
        for (size_t j = box.block; j < box.end; ++j)
          if (!doc.blocks[j].floating_text) used = base::ClampAdd(used, Measure(doc, j, length, cache).back().bottom);
        int spare = std::max(0, box.width - used);
        const bool down = cell.cell_direction == Block::CellDirection::kDown;
        int cross = alignment == Block::CellAlignment::kCenter ? spare / 2 :
                    alignment == Block::CellAlignment::kBottom ? spare : 0;
        for (size_t j = box.block; j < box.end; ++j) {
          if (doc.blocks[j].floating_text) continue;
          const auto& lines = Measure(doc, j, length, cache);
          if (cell.cell_direction == Block::CellDirection::kDownLeftToRight) {
            // A clockwise view normally stacks wrapped lines right to left.
            // Place individual lines in logical order to advance to the right.
            const size_t characters = doc.blocks[j].Text().size();
            for (size_t n = 0; n < lines.size() && cross < box.width; ++n) {
              const int thickness = std::min(box.width - cross, lines[n].bottom - (n ? lines[n-1].bottom : 0));
              int source = 0;
              for (size_t p = box.start.page; p <= furthest.page; ++p) {
                const int part = std::max(0, bottom(p) - top(p));
                place(p, j, {box.x + cross, pages[p].body_top + top(p), thickness, part}, source, length, lines[n].start);
                auto& piece = pages[p].pieces.back();
                piece.text_start = lines[n].start;
                piece.text_end = n + 1 < lines.size() ? lines[n+1].start : characters;
                source += part;
              }
              cross += thickness;
            }
            continue;
          }
          int thickness = std::min(box.width - cross, lines.back().bottom);
          int left = box.x + (down ? box.width - cross - thickness : cross);
          int source = 0;
          for (size_t p = box.start.page; p <= furthest.page; ++p) {
            const int part = std::max(0, bottom(p) - top(p));
            place(p, j, gfx::Rect(left, pages[p].body_top + top(p), thickness, part), source, length, 0);
            source += part;
          }
          cross += thickness;
        }
      } else if (box.clipped) {
        Flow cursor = box.start;
        if (alignment != Block::CellAlignment::kTop) {
          int64_t spare = 0;
          for (size_t p = cursor.page; p <= furthest.page; ++p)
            spare += std::max(0, bottom(p) - top(p));
          for (size_t j = box.block; j < box.end && spare > 0; ++j)
            if (!doc.blocks[j].floating_text) spare -= Measure(doc, j, box.width, cache).back().bottom;
          if (alignment == Block::CellAlignment::kCenter) spare /= 2;
          while (spare > 0) {
            const int skip = std::min<int64_t>(spare, std::max(0, bottom(cursor.page) - cursor.y));
            cursor.y += skip;
            spare -= skip;
            if (!spare || cursor.page == furthest.page) break;
            ++cursor.page;
            cursor.y = top(cursor.page);
          }
        }
        for (size_t j = box.block; j < box.end; ++j) {
          if (doc.blocks[j].floating_text) continue;
          const auto& lines = Measure(doc, j, box.width, cache);
          const int full = lines.back().bottom;
          const auto notes = MeasureNotes(doc, doc.blocks[j], width, pages[cursor.page].BodyHeight(), lines, placed_notes_);
          int from = 0;
          while (from < full) {
            const int padding = cursor.page == furthest.page ? cell.cell_margins.bottom() : 0;
            const int part = std::clamp(bottom(cursor.page) - padding - cursor.y, 0, full - from);
            if (part) {
              auto line = std::ranges::upper_bound(lines, from, {}, &WordLine::bottom);
              place(cursor.page, j, gfx::Rect(box.x, pages[cursor.page].body_top + cursor.y, box.width, part),
                    from, full, line->start);
              auto last = std::ranges::lower_bound(lines, from + part, {}, &WordLine::bottom);
              if (last != lines.end() && ++last != lines.end())
                page_at(cursor.page).pieces.back().visible_text_end = last->start;
              for (const auto& note : notes) {
                const int y = note.line ? lines[note.line - 1].bottom : 0;
                if (y >= from && y < from + part) place_note(note, cursor.page, bottom(cursor.page));
              }
              cursor.y += part;
              from += part;
            }
            if (from == full || cursor.page == furthest.page) break;
            ++cursor.page;
            cursor.y = top(cursor.page);
          }
          if (!from) place(cursor.page, j, gfx::Rect(box.x, pages[cursor.page].body_top + cursor.y, box.width, 0), 0, full, 0);
        }
      } else if (box.start.page == furthest.page && alignment != Block::CellAlignment::kTop) {
        int dy = std::max(0, furthest.y - box.content_end.y);
        if (alignment == Block::CellAlignment::kCenter) dy /= 2;
        auto& pieces = pages[furthest.page].pieces;
        for (size_t n = 0; n < box.piece_count; ++n)
          pieces[box.first_piece + n].bounds.Offset(0, dy);
      }
      // An empty paragraph can be shorter than its cell when a neighbour wraps.
      if (box.start.page == furthest.page && box.piece_count == 1 && box.end == box.block + 1 &&
          cell.editable && std::ranges::all_of(cell.runs, [](const Run& run) { return run.text.empty(); })) {
        auto& page = pages[box.start.page];
        auto& piece = page.pieces[box.first_piece];
        piece.cell_bounds.emplace(box.x + section->LeftMargin(page.number.value) - section->margin_left,
                                  page.body_top + box.start.y, box.width, furthest.y - box.start.y);
      }
      // Position drawings after the row (including any vertical merge) has
      // acquired its final height. A split cell uses the anchor paragraph's page.
      for (size_t j = box.block; j < box.end;) {
        const auto& paragraph = doc.blocks[j];
        if (paragraph.floating_text) {
          place_text_box(j, box.start.page);
          continue;
        }
        const size_t block = j++;
        const bool anchors_text = j < box.end && doc.blocks[j].floating_text;
        if (!anchors_text && paragraph.polygons.empty() && paragraph.floating_pictures.empty()) continue;
        const size_t index = starts_[block];
        if (index < box.start.page || index > furthest.page) continue;
        auto& page = pages[index];
        auto piece = std::ranges::find(page.pieces, block, &WordPiece::block);
        if (piece == page.pieces.end()) continue;
        const int y = top(index);
        gfx::Rect rect(box.x, page.body_top + y, box.width, std::max(0, bottom(index) - y));
        for (size_t n = 0; n < paragraph.floating_pictures.size(); ++n) {
          const auto& picture = paragraph.floating_pictures[n];
          const auto reference = picture.layout_in_cell ? rect : section->ColumnBounds(column_);
          place_picture(page, {block, n, picture.Bounds(*section, page.number.value, reference, piece->bounds.y(), true)});
        }
        rect.Offset(section->LeftMargin(page.number.value) - section->margin_left, 0);
        piece->cell_bounds = rect;
      }
      if (!cell.cell_fill && !cell.perimeter_edges && std::ranges::none_of(cell.cell_edges, [](const CellBorder& e) { return e.eighth_points; })) continue;
      for (size_t page = box.start.page; page <= furthest.page; ++page) {
        int y = top(page), extent = bottom(page) - y;
        if (extent <= 0) continue;
        gfx::Rect rect(box.x + section->LeftMargin(page_at(page).number.value) - section->margin_left, pages[page].body_top + y, box.width, extent);
        auto& sheet = page_at(page);
        auto add_edges = [&](gfx::Rect rect, const CellEdges& edges) {
          const std::array axes{gfx::Rect(rect.x(), rect.y(), 0, rect.height()),
              gfx::Rect(rect.right(), rect.y(), 0, rect.height()), gfx::Rect(rect.x(), rect.y(), rect.width(), 0),
              gfx::Rect(rect.x(), rect.bottom(), rect.width(), 0)};
          for (size_t side = 0; side < axes.size(); ++side) {
            if (edges[side].kind == CellBorder::kAbsent || (side == 2 && page != box.start.page) ||
                (side == 3 && page != furthest.page)) continue;
            sheet.cell_borders.emplace_back(axes[side], WordBorder{edges[side], cell.table_id, cell.inserted_table});
          }
        };
        if (cell.perimeter_edges) add_edges(rect, *cell.perimeter_edges);
        const int inset = std::min({(cell.cell_spacing + 1) / 2, rect.width() / 2, rect.height() / 2});
        rect.Inset(inset);
        if (cell.cell_fill) sheet.cell_fills.emplace_back(rect, WordCellFill{*cell.cell_fill, cell.table_id, cell.inserted_table});
        add_edges(rect, cell.cell_edges);
      }
    }
    cells_.erase(cells_.begin(), finished);
    if (record_header) {
      if (furthest.page != header_.page || row_start.page != header_.page) {
        header_.height = 0;
      } else {
        const auto& page = pages[row_start.page];
        header_.height = pages[furthest.page].body_top + furthest.y - header_.top;
        header_.pieces.insert(header_.pieces.end(), page.pieces.begin() + pieces_before, page.pieces.end());
        for (size_t n = pictures_before; n < page.pictures.size(); ++n) {
          const auto& picture = page.pictures[n];
          if (doc.blocks[picture.block].floating_pictures[picture.index].layout_in_cell) header_.pictures.push_back(picture);
        }
        header_.fills.insert(header_.fills.end(), page.cell_fills.begin() + fills_before, page.cell_fills.end());
        header_.borders.insert(header_.borders.end(), page.cell_borders.begin() + borders_before, page.cell_borders.end());
      }
    }
    auto& last_page = page_at(furthest.page);
    last_page.body_extent = std::max(last_page.body_extent, furthest.y);
    flow = furthest;
    if (constrained_height) flow.y = std::min(flow.y, last_page.BodyHeight() - last_page.footnote_height);
    if (floating_table_) {
      const auto& table = *floating_table_;
      for (size_t p = row_start.page; p <= furthest.page; ++p) {
        auto& page = page_at(p);
        int top = p == row_start.page ? row_start.y : 0;
        int bottom = p == furthest.page ? furthest.y : page.BodyHeight() - page.footnote_height;
        gfx::Rect band(table.left, top, table.width, std::max(1, bottom - top));
        page.has_nonoverlapping_table |= !table.allow_overlap;
        if (!page.placed_tables.empty() && page.placed_tables.back().end_block == table.end)
          page.placed_tables.back().bounds.Union(band);
        else page.placed_tables.push_back({band, table.allow_overlap, table.end});
        band.Outset(gfx::Outsets::TLBR(table.distance.top(), table.distance.left(), table.distance.bottom(), table.distance.right()));
        for (auto* bands : {&page.frame_exclusions, &page.floating_table_exclusions}) {
          if (!bands->empty() && bands->back().x() == band.x() && bands->back().width() == band.width() &&
              bands->back().bottom() >= band.y() && bands->back().y() <= band.bottom()) bands->back().Union(band);
          else bands->push_back(band);
        }
      }
    }
  }
  finish_float();
  next_block_ = i;
  page_ = flow.page;
  used_height_ = flow.y;
  size_t previously_complete = complete_pages_;
  complete_pages_ = std::min(page_, pages.size());
  if (floating_table_) complete_pages_ = std::min(complete_pages_, floating_table_->anchor.page);
  for (const auto& entry : cells_) complete_pages_ = std::min(complete_pages_, entry.second.start.page);
  const bool done = i == doc.blocks.size();
  if (done) {
    if (section_ + 1 < doc.word_sections.size()) {
      enter_section(doc.word_sections.size() - 1, flow);
      page_ = flow.page;
    }
    page_at(page_);
    complete_pages_ = pages.size();
  }
  for (size_t index = previously_complete; index < complete_pages_; ++index) {
    auto& page = pages[index];
    if (page.pieces.empty()) page.first = page.end = doc.blocks.size();
    else {
      if (doc.word_sections[page.section].chapter_level) set_page_label(page, page.first, page.end);
      AlignPageBody(doc, page);
      AddParagraphDecorations(doc, page);
    }
    page.display_height = page.height;
    if (doc.hide_word_page_space) {
      int first = page.height, last = 0;
      auto include = [&](const gfx::Rect& bounds) {
        first = std::min(first, bounds.y());
        last = std::max(last, bounds.bottom());
      };
      for (const auto& piece : page.pieces) include(piece.bounds);
      for (const auto& picture : page.pictures) include(picture.bounds);
      for (const auto& fill : page.cell_fills) include(fill.first);
      for (const auto& border : page.cell_borders) include(border.first);
      if (page.footnote_height) {
        const int bottom = page.height - page.body_bottom;
        const int fixed_notes = page.footnote_height - page.beneath_note_height;
        const int beneath = std::min(page.body_top + page.body_extent, bottom - page.footnote_height);
        if (page.beneath_note_height) include(gfx::Rect(0, beneath, 1, page.beneath_note_height));
        if (fixed_notes) include(gfx::Rect(0, bottom - fixed_notes, 1, fixed_notes));
      }
      const int bottom = page.body_top + page.BodyHeight();
      page.display_inset = std::clamp(first, page.body_top, bottom - 1);
      page.display_height = std::max(1, std::min(last, bottom) - page.display_inset);
    }
    const int gap = doc.hide_word_page_space ? 1 : kPageGap;
    page.top = index ? base::ClampAdd(pages[index - 1].top, pages[index - 1].display_height, gap).RawValue() : gap;
  }
  return done;
}

std::vector<BlockPage> PaginateWord(const OfficeDocument& doc, std::vector<WordMetrics>& cache,
                                    WordPagination::StoryMeasure measure_story) {
  WordPagination layout(doc.blocks.size(), std::move(measure_story));
  layout.Advance(doc, cache, base::TimeTicks(), SIZE_MAX);
  return std::move(layout.pages);
}

}  // namespace croffice
