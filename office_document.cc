#include "crOffice/office_document.h"

#include <numeric>
#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <numbers>
#include "ui/gfx/text_utils.h"
#include "ui/gfx/text_elider.h"
#include "ui/gfx/font_list.h"
#include "base/no_destructor.h"
#include "third_party/re2/src/re2/re2.h"
#include "base/strings/string_util.h"
#include <utility>

#include "base/i18n/case_conversion.h"
#include "base/time/time.h"
#include "base/i18n/break_iterator.h"
#include "base/numerics/safe_conversions.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "third_party/abseil-cpp/absl/cleanup/cleanup.h"
#include "base/i18n/char_iterator.h"
#include "third_party/icu/source/common/unicode/uchar.h"
#include "third_party/icu/source/common/unicode/utf16.h"
#include "third_party/icu/source/i18n/unicode/unum.h"

#include "build/build_config.h"
#if BUILDFLAG(IS_WIN)
#include <windows.h>
#else
#include "base/environment.h"
#endif

namespace croffice {

bool OfficeDocument::CanEditSheetNote(size_t sheet, CellAddress address) const {
  if (opening_viewport || sheet >= sheet_locked.size() || sheet_locked[sheet] ||
      sheet >= worksheet_styles.size() || worksheet_styles[sheet].protected_contents) return false;
  const auto& notes = worksheet_styles[sheet].notes;
  const auto found = notes.find(address);
  return found != notes.end() && !found->second.thread;
}

gfx::Rect WordTablePosition::Bounds(const WordSection& section, int64_t page, gfx::Rect column, int anchor, gfx::Size size) const {
  FloatingPicture position;
  position.horizontal = {horizontal.empty() ? "text" : horizontal, x_align, x_align.empty() ? x : 0};
  position.vertical = {vertical.empty() ? "margin" : vertical, y_align, y_align.empty() ? y : 0};
  position.image.size = size;
  return position.Bounds(section, page, column, anchor);
}

WordFieldLocale::WordFieldLocale() {
#if BUILDFLAG(IS_WIN)
  auto symbol = [](LCTYPE type, std::string fallback) {
    wchar_t value[32];
    int length = GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, type, value, std::size(value));
    return length > 1 ? base::WideToUTF8(std::wstring_view(value, length - 1)) : fallback;
  };
  decimal = symbol(LOCALE_SDECIMAL, decimal);
  separator = symbol(LOCALE_SLIST, separator);
#else
  {
    auto environment = base::Environment::Create();
    std::string locale;
    for (auto key : std::array<base::cstring_view, 3>{"LC_ALL", "LC_NUMERIC", "LANG"}) {
      locale = environment->GetVar(key).value_or("");
      if (!locale.empty()) break;
    }
    UErrorCode status = U_ZERO_ERROR;
    UNumberFormat* format = unum_open(UNUM_DECIMAL, nullptr, 0, locale.empty() ? nullptr : locale.c_str(), nullptr, &status);
    if (format) {
      UChar symbol[16];
      int length = unum_getSymbol(format, UNUM_DECIMAL_SEPARATOR_SYMBOL, symbol, std::size(symbol), &status);
      if (U_SUCCESS(status) && length > 0) decimal = base::UTF16ToUTF8(std::u16string_view(symbol, length));
      unum_close(format);
    }
  }
  separator = decimal == "," ? ";" : ",";
#endif
}

std::optional<double> WordFieldLocale::Parse(std::string_view text) const {
  std::string normalized(text);
  if (decimal != "." && !decimal.empty()) {
    if (text.contains('.')) return {};
    auto pos = text.find(decimal);
    if (pos != text.npos) normalized.replace(pos, decimal.size(), ".");
  }
  double value;
  if (base::StringToDouble(normalized, &value) && std::isfinite(value)) return value;
  return {};
}

OfficeDocument::SlideEffect::PositionFormula::PositionFormula() = default;
OfficeDocument::SlideEffect::PositionFormula::~PositionFormula() = default;

std::shared_ptr<const OfficeDocument::SlideEffect::PositionFormula>
OfficeDocument::SlideEffect::PositionFormula::Parse(std::string_view text) {
  if (text.empty() || text.size() > 4096) return {};
  auto formula = std::make_shared<PositionFormula>();
  auto trim = [&] { text = base::TrimWhitespaceASCII(text, base::TRIM_LEADING); };
  auto take = [&](char token) {
    trim();
    if (!text.starts_with(token)) return false;
    text.remove_prefix(1);
    return true;
  };
  auto emit = [&](Op op, double number = 0) {
    if (formula->instructions_.size() >= kLimit) return false;
    formula->instructions_.push_back({op, number});
    return true;
  };
  struct Operator { char token; int precedence; Op op; };
  static constexpr Operator operators[] = {{'+', 1, Op::kAdd}, {'-', 1, Op::kSubtract},
      {'*', 2, Op::kMultiply}, {'/', 2, Op::kDivide}, {'%', 2, Op::kModulo}, {'^', 3, Op::kPower}};
  auto parse = [&](auto& self, int minimum, unsigned depth) -> bool {
    trim();
    if (depth > 32 || text.empty()) return false;
    if (take('-')) {
      if (!self(self, 4, depth + 1) || !emit(Op::kNegate)) return false;
    } else if (take('+')) {
      if (!self(self, 4, depth + 1)) return false;
    } else if (take('(')) {
      if (!self(self, 1, depth + 1) || !take(')')) return false;
    } else if (take('$')) {
      if (!emit(Op::kInput)) return false;
    } else if (base::IsAsciiDigit(text.front()) || text.front() == '.') {
      size_t n = text.find_first_not_of("0123456789.");
      if (n == text.npos) n = text.size();
      if (n < text.size() && (text[n] == 'e' || text[n] == 'E')) {
        ++n;
        if (n < text.size() && (text[n] == '+' || text[n] == '-')) ++n;
        while (n < text.size() && base::IsAsciiDigit(text[n])) ++n;
      }
      double number;
      if (!base::StringToDouble(text.substr(0, n), &number) || !std::isfinite(number) ||
          !emit(Op::kNumber, number)) return false;
      text.remove_prefix(n);
    } else {
      size_t n = 0;
      while (n < text.size() && (base::IsAsciiAlpha(text[n]) || text[n] == '#' || text[n] == '_')) ++n;
      auto name = text.substr(0, n);
      text.remove_prefix(n);
      if (name == "pi" || name == "e") {
        if (!emit(Op::kNumber, name == "pi" ? std::numbers::pi : std::numbers::e)) return false;
      } else if (name == "#ppt_x" || name == "#ppt_y" || name == "#ppt_w" || name == "#ppt_h") {
        if (!emit(name == "#ppt_x" ? Op::kX : name == "#ppt_y" ? Op::kY :
                  name == "#ppt_w" ? Op::kWidth : Op::kHeight)) return false;
      } else {
        static constexpr std::pair<std::string_view, Op> functions[] = {
            {"sin", Op::kSin}, {"cos", Op::kCos}, {"abs", Op::kAbs}, {"sqrt", Op::kSqrt},
            {"min", Op::kMin}, {"max", Op::kMax}, {"floor", Op::kFloor}, {"ceil", Op::kCeil},
            {"deg", Op::kDegrees}, {"rad", Op::kRadians}};
        const auto* fn = std::ranges::find(functions, name, &std::pair<std::string_view, Op>::first);
        if (fn == std::end(functions) || !take('(') || !self(self, 1, depth + 1)) return false;
        if ((fn->second == Op::kMin || fn->second == Op::kMax) &&
            (!take(',') || !self(self, 1, depth + 1))) return false;
        if (!take(')') || !emit(fn->second)) return false;
      }
    }
    for (;;) {
      trim();
      if (text.empty()) return true;
      const auto* op = std::ranges::find(operators, text.front(), &Operator::token);
      if (op == std::end(operators) || op->precedence < minimum) return true;
      text.remove_prefix(1);
      if (!self(self, op->precedence + 1, depth + 1) || !emit(op->op)) return false;
    }
  };
  return parse(parse, 1, 0) && text.empty() ? formula : nullptr;
}

std::optional<double> OfficeDocument::SlideEffect::PositionFormula::Evaluate(
    double input, const gfx::RectF& bounds, const gfx::Size& page) const {
  if (page.IsEmpty()) return {};
  // Parse bounds the program and emits operands before every consuming instruction.
  std::array<double, kLimit> stack;
  size_t size = 0;
  for (const auto& instruction : instructions_) {
    switch (instruction.op) {
      case Op::kNumber: stack[size++] = instruction.number; break;
      case Op::kInput: stack[size++] = input; break;
      case Op::kX: stack[size++] = bounds.CenterPoint().x() / page.width(); break;
      case Op::kY: stack[size++] = bounds.CenterPoint().y() / page.height(); break;
      case Op::kWidth: stack[size++] = bounds.width() / page.width(); break;
      case Op::kHeight: stack[size++] = bounds.height() / page.height(); break;
      case Op::kNegate: stack[size-1] = -stack[size-1]; break;
      case Op::kSin: stack[size-1] = std::sin(stack[size-1]); break;
      case Op::kCos: stack[size-1] = std::cos(stack[size-1]); break;
      case Op::kFloor: stack[size-1] = std::floor(stack[size-1]); break;
      case Op::kCeil: stack[size-1] = std::ceil(stack[size-1]); break;
      case Op::kDegrees: stack[size-1] *= 180. / std::numbers::pi; break;
      case Op::kRadians: stack[size-1] *= std::numbers::pi / 180.; break;
      case Op::kSqrt: stack[size-1] = std::sqrt(stack[size-1]); break;
      case Op::kMin: --size; stack[size-1] = std::min(stack[size-1], stack[size]); break;
      case Op::kMax: --size; stack[size-1] = std::max(stack[size-1], stack[size]); break;
      case Op::kAbs: stack[size-1] = std::abs(stack[size-1]); break;
      case Op::kAdd: --size; stack[size-1] += stack[size]; break;
      case Op::kSubtract: --size; stack[size-1] -= stack[size]; break;
      case Op::kMultiply: --size; stack[size-1] *= stack[size]; break;
      case Op::kDivide: --size; stack[size-1] /= stack[size]; break;
      case Op::kModulo: --size; stack[size-1] = std::fmod(stack[size-1], stack[size]); break;
      case Op::kPower: --size; stack[size-1] = std::pow(stack[size-1], stack[size]); break;
    }
    if (!std::isfinite(stack[size-1])) return {};
  }
  return size == 1 ? std::optional(stack[0]) : std::nullopt;
}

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
  if (type == "arabicDbPlain" || type == "arabicDbPeriod") {
    auto number = base::NumberToString16(value);
    for (auto& ch : number) ch = u'０' + (ch - u'0');
    if (type == "arabicDbPeriod") number += u'．';
    return number;
  }
  if (type == "circleNumDbPlain" && value > 0 && value <= 50) {
    const char16_t digit = value <= 20 ? u'①' + value - 1 :
                           value <= 35 ? u'㉑' + value - 21 : u'㊱' + value - 36;
    return std::u16string(1, digit);
  }
  if (type == "ea1ChsPlain" || type == "ea1ChsPeriod" || type == "ea1ChtPlain" ||
      type == "ea1ChtPeriod" || type == "ea1JpnChsDbPeriod" || type == "ea1JpnKorPlain" || type == "ea1JpnKorPeriod") {
    const bool japanese = type.starts_with("ea1Jpn");
    const bool traditional = type.starts_with("ea1Cht");
    constexpr std::u16string_view digits = u"零一二三四五六七八九";
    constexpr std::u16string_view units = u" 十百千";
    const auto decimal = base::NumberToString16(value);
    std::u16string result;
    bool zero = false, group = false;
    for (size_t i = 0; i < decimal.size(); ++i) {
      const int n = decimal[i] - u'0';
      const size_t power = decimal.size() - i - 1;
      if (n) {
        if (zero && !japanese) result += digits[0];
        if (!(n == 1 && (japanese ? power % 4 != 0 : power % 4 == 1 && result.empty()))) result += digits[n];
        if (power % 4) result += units[power % 4];
        group = true;
      }
      zero = !n;
      if (power % 4 == 0 && power && group) {
        result += power == 4 ? (traditional ? u'萬' : u'万') : (traditional || japanese ? u'億' : u'亿');
        group = false;
      }
    }
    if (type == "ea1JpnChsDbPeriod") result += u'．';
    else if (type.ends_with("Period")) result += u'.';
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

int InlinePicture::BlurOutset() const {
  float extent = 0;
  for (const auto& effect : color_effects)
    if (const auto* blur = std::get_if<Blur>(&effect))
      extent = blur->grow ? std::min(4096.f, extent + 1.5f * blur->radius) : 0;
  return base::ClampCeil(extent);
}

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
  if (number >= 0 && format == "chineseCounting") {
    if (number > 217483647) return {};
    constexpr std::u16string_view digits = u"○一二三四五六七八九";
    std::u16string label;
    if (number >= 10 && number < 100) {
      if (number >= 20) label += digits[number / 10];
      label += u'十';
      if (number % 10) label += digits[number % 10];
    } else {
      for (char ch : base::NumberToString(number)) label += digits[ch - '0'];
    }
    return label;
  }
  if (number >= 0 && (format == "chineseCountingThousand" || format == "chineseLegalSimplified")) {
    if (number > 999999) return {};
    const bool legal = format == "chineseLegalSimplified";
    if (!legal && number == 10) return u"十";
    const std::u16string_view digits = legal ? u"零壹贰叁肆伍陆柒捌玖" : u"零一二三四五六七八九";
    const std::u16string_view units = legal ? u" 拾佰仟" : u" 十百千";
    if (!number) return std::u16string(1, digits[0]);
    std::u16string label;
    auto group = [&](int value) {
      bool started = false, zero = false;
      int divisor = 1000;
      for (int place = 3; place >= 0; --place, divisor /= 10) {
        const int digit = value / divisor % 10;
        if (digit) {
          if (zero) label += digits[0];
          label += digits[digit];
          if (place) label += units[place];
          started = true;
          zero = false;
        } else if (started) zero = true;
      }
    };
    if (number >= 10000) {
      group(number / 10000);
      label += legal ? u'萬' : u'万';
      if ((legal || number >= 100000) && number % 10000 && number % 10000 < 1000) label += digits[0];
    }
    group(number % 10000);
    return label;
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

bool CharacterFormat::Apply(Run& run, std::u16string_view text, bool all_scripts) const {
  bool changed = false;
  if (character_style && run.character_style != *character_style) {
    run.character_style = *character_style;
    changed = true;
  }
  if (bookmark && run.bookmark_link != bookmark_index) {
    run.bookmark_link = bookmark_index;
    run.edited_bookmark = bookmark;
    changed = true;
  }
  if (underline && (run.underline != *underline || run.slide_underline != Run::LinePattern::kSolid)) {
    run.underline = *underline;
    run.slide_underline = Run::LinePattern::kSolid;
    run.heavy_underline = false;
    changed = true;
  }
  if (strike && (run.strike != *strike || run.double_strike)) { run.double_strike = false; run.strike = *strike; changed = true; }
  if (baseline && run.baseline != *baseline) { run.baseline = *baseline; changed = true; }
  if (highlight && run.highlight != *highlight) { run.highlight = *highlight; changed = true; }
  if (rgb && (run.rgb != rgb || run.text_alpha != 255 || run.text_no_fill || run.HasTextBrush())) {
    run.rgb = rgb;
    run.text_alpha = 255;
    run.text_no_fill = false;
    run.text_gradient.reset();
    run.text_pattern.reset();
    run.text_picture.reset();
    changed = true;
  }
  if (bold || italic) {
    // DrawingML has one bold/italic attribute for all scripts in a run.
    bool latin = run.drawing_text || all_scripts, complex = latin;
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

bool Block::PreservesFieldRuns(base::span<const Run> updated) const {
  size_t index = 0;
  for (const auto& run : runs) {
    if (!run.IsProtectedField()) continue;
    while (index < updated.size() && !updated[index].IsProtectedField()) {
      if (updated[index].origin == run.origin) return false;
      ++index;
    }
    if (index == updated.size() || updated[index++] != run) return false;
  }
  return std::ranges::none_of(updated.subspan(index), &Run::IsProtectedField);
}

const Run& Block::CaretStyleAt(size_t offset) const {
  size_t run_index = 0, position = 0;
  for (const auto& end : control_ends) {
    while (run_index < runs.size() && runs[run_index].origin < end.after_origin)
      position += runs[run_index++].text.size();
    if (position == offset) return end.style;
    if (position > offset) break;
  }
  return TypingAt(offset);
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
  if (permission_text_only) typing = nullptr;
  size_t offset = 0;
  bool inserted = false;
  for (const auto& source : runs) {
    Run run = source;
    const size_t length = run.text.size();
    size_t left = std::clamp(start, offset, offset + length) - offset;
    size_t right = std::clamp(end, offset, offset + length) - offset;
    // At a boundary, a replacement belongs to the first selected run.
    if (source.permission_locked && before.GetMin() < offset + length && before.GetMax() > offset) return runs;
    if (source.IsProtectedField() && (right != left || (start > offset && start < offset + length && !insertion.empty()))) return runs;
    const bool owner = !source.IsProtectedField() && !inserted && start >= offset &&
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
  if (!inserted && !insertion.empty() && std::ranges::any_of(runs, &Run::IsProtectedField)) return runs;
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
  Change change{before, {before.block, after}, std::move(previous), block.runs};
  if (sheet_edit && text.starts_with(u'=') && !quoted) {
    const size_t original = block.cell_style;
    if (auto command = EnteredFormula(block)) ApplyFormulaNumberFormat(block, *command);
    if (block.cell_style != original) change.previous_cell_style = original;
  }
  Record(std::move(change));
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
  if ((format != "docx" && format != "pptx") || !block.editable || block.permission_range || block.DisplayAlignment() == alignment) return;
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
  if ((format != "docx" && format != "pptx") || !block.editable || block.permission_text_only || ranges.empty()) return;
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
  std::map<int, size_t> previous_numbered;
  for (size_t i = 0; i < blocks.size(); ++i) {
    const auto& block = blocks[i];
    collect(block, i);
    const int story = block.floating_text ? block.shape : block.endnote_paragraph ? -2 : -1;
    if (block.num_id > 0) previous_numbered[story] = i;
    if (std::ranges::any_of(block.runs, [](const Run& run) { return run.caption && run.caption->listnum; })) {
      auto previous = previous_numbered.find(story);
      if (previous != previous_numbered.end()) number_context.insert(previous->second);
    }
  }
  for (const auto& [part, story] : word_stories) for (const auto& block : story) collect(block, SIZE_MAX);
  std::map<std::pair<int, int>, size_t> last_sections;
  // Endnotes and text boxes have their own list counters.
  std::map<std::pair<int, int>, std::array<std::optional<int64_t>, 9>> counters;
  for (size_t index = 0; index < blocks.size(); ++index) {
    auto& block = blocks[index];
    block.paragraph_number.clear();
    block.list_number.reset();
    auto level = list_levels.find({block.num_id, block.level});
    block.word_bullet_image = level == list_levels.end() ? nullptr : level->second.picture;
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

namespace {
bool WordFieldWildcard(std::u16string_view value, std::u16string_view pattern) {
  // Work in Unicode scalars so a question mark can consume a supplementary character.
  auto scalars = [](std::u16string_view input) {
    std::u32string folded;
    for (base::i18n::UTF16CharIterator it(input); !it.end(); it.Advance())
      folded.push_back(static_cast<char32_t>(u_foldCase(it.get(), U_FOLD_CASE_DEFAULT)));
    return folded;
  };
  const auto text = scalars(value);
  const auto mask = scalars(pattern);
  size_t i = 0, j = 0, star = mask.npos, retry = 0;
  while (i < text.size()) {
    if (j < mask.size() && mask[j] == U'*') {
      if (text.size() - i > 128) return false;
      star = j++;
      retry = i;
    } else if (j < mask.size() && (mask[j] == U'?' || mask[j] == text[i])) {
      ++i;
      ++j;
    } else if (star != mask.npos) {
      j = star + 1;
      i = ++retry;
    } else return false;
  }
  return mask.find_first_not_of(U'*', j) == mask.npos;
}
}  // namespace

std::optional<std::u16string> WordFieldLocale::FormatReference(std::u16string_view value, std::string_view picture) const {
  auto number = Parse(base::UTF16ToUTF8(base::TrimWhitespace(value, base::TRIM_ALL)));
  return number ? OfficeDocument::FormatNumberCode(*number, picture, false) : std::optional(std::u16string(value));
}

const std::u16string& WordPropertyField::Condition::Choose(const std::u16string& left_value, const std::u16string& right_value,
                                                          const WordFieldLocale& locale) const {
  const auto first = left.numeric_picture.empty() ? std::nullopt : locale.FormatReference(left_value, left.numeric_picture);
  const auto second = right.numeric_picture.empty() ? std::nullopt : locale.FormatReference(right_value, right.numeric_picture);
  const auto& lhs = first ? *first : left_value;
  const auto& rhs = second ? *second : right_value;
  const auto a = locale.Parse(base::UTF16ToUTF8(lhs)), b = locale.Parse(base::UTF16ToUTF8(rhs));
  int cmp = a && b ? (*a > *b) - (*a < *b) : base::i18n::FoldCase(lhs).compare(base::i18n::FoldCase(rhs));
  if ((comparison == "=" || comparison == "<>") && right.quoted && rhs.find_first_of(u"*?") != rhs.npos)
    cmp = WordFieldWildcard(lhs, rhs) ? 0 : 1;
  const bool matches = comparison == "=" ? cmp == 0 : comparison == "<>" ? cmp != 0 : comparison == "<" ? cmp < 0 :
                       comparison == "<=" ? cmp <= 0 : comparison == ">" ? cmp > 0 : cmp >= 0;
  return matches ? yes : no;
}

std::u16string WordPropertyField::ResultSlice(const Run& run, const std::u16string& result_text) const {
  auto boundary = [&](size_t offset) {
    offset = std::min(offset, result_text.size());
    if (offset && offset < result_text.size() && U16_IS_TRAIL(result_text[offset]) && U16_IS_LEAD(result_text[offset-1])) --offset;
    return offset;
  };
  const size_t first = boundary(run.reference_offset);
  const size_t next = run.reference_offset + run.text.size();
  const bool last = next == cached_length &&
      (!run.text.empty() || (!next && run.field_code != "continuation"));
  return result_text.substr(first, last ? result_text.npos : boundary(next) - first);
}

std::u16string WordPropertyField::FileNameText(const base::FilePath& path) const {
  return (file_name == FileName::kPath ? path : path.BaseName()).LossyDisplayName();
}

WordFieldValues OfficeDocument::SavedPropertyValues(const std::vector<Block>& story, base::Time instant, const base::FilePath& path, std::optional<uint64_t> revision) {
  WordFieldValues values;
  if (instant.is_null()) return values;
  std::map<const WordPropertyField*, std::optional<std::u16string>> formatted;
  for (size_t i = 0; i < story.size(); ++i) {
    const auto& runs = story[i].runs;
    for (size_t j = 0; j < runs.size(); ++j) {
      const auto& field = runs[j].property_result;
      if (!field) continue;
      const bool filename = field->file_name != WordPropertyField::FileName::kNone && !path.empty();
      const bool revision_field = field->revision_number && revision.has_value();
      if (!revision_field && !filename && field->clock != WordPropertyField::Clock::kSaved) continue;
      auto [it, inserted] = formatted.try_emplace(field.get());
      if (inserted) it->second = revision_field ? std::optional(base::NumberToString16(*revision)) : filename ? std::optional(field->FileNameText(path)) : field->FormatClock(instant);
      if (it->second) values.emplace(std::pair{i, j}, field->ResultSlice(runs[j], *it->second));
    }
  }
  return values;
}

bool OfficeDocument::AcceptWordSaveTime(base::Time instant, std::optional<uint64_t> revision) {
  if (instant.is_null()) return false;
  last_word_save = instant;
  word_revision = revision;
  if (!has_property_fields || filling_forms) return false;
  bool changed = false;
  auto apply = [&](std::vector<Block>& story) {
    for (auto& [position, value] : SavedPropertyValues(story, instant, path, revision)) {
      auto& block = story[position.first];
      auto& run = block.runs[position.second];
      changed |= run.sequence_result.value_or(run.text) != value;
      run.sequence_result = value;
      if (run.origin < block.original.size()) block.original[run.origin].sequence_result = std::move(value);
    }
  };
  apply(blocks);
  for (auto& [part, story] : word_stories) apply(story);
  return changed;
}

std::u16string Run::ReferenceSlice(std::u16string_view value) const {
  const auto& cached = word_field_cache ? *word_field_cache : text;
  if (!text_reference || (cached.empty() && field_code == "continuation")) return {};
  std::optional<std::u16string> formatted;
  if (!table_number_format.empty()) {
    static const base::NoDestructor<WordFieldLocale> locale;
    formatted = locale->FormatReference(value, table_number_format);
    if (!formatted) return cached;
    value = *formatted;
  }
  auto boundary = [&](size_t offset) {
    offset = std::min(offset, value.size());
    if (offset && offset < value.size() && U16_IS_LEAD(value[offset - 1]) && U16_IS_TRAIL(value[offset])) --offset;
    return offset;
  };
  const size_t begin = boundary(reference_offset);
  const size_t end = reference_offset + cached.size();
  return std::u16string(value.substr(begin, end == *text_reference ? value.npos : boundary(end) - begin));
}

SlideObjectAnimation::SlideObjectAnimation() = default;
SlideObjectAnimation::SlideObjectAnimation(const SlideObjectAnimation&) = default;
SlideObjectAnimation& SlideObjectAnimation::operator=(const SlideObjectAnimation&) = default;
SlideObjectAnimation::~SlideObjectAnimation() = default;

bool SlideTransitionSettings::CanSetType(std::string_view name) {
  constexpr std::string_view types[] = {"none", "fade", "push", "wipe", "split", "cut", "cover", "pull", "wheel",
      "blinds", "checker", "dissolve", "strips", "randomBar", "plus", "zoom", "circle", "diamond", "wedge", "morph"};
  return std::ranges::contains(types, name);
}

std::u16string WordStatistics::ParagraphText(const Block& paragraph) {
  if (paragraph.merge_anchor) return {};
  std::u16string text;
  for (const auto& run : paragraph.runs) {
    if (run.hidden || run.footnote_mark || run.endnote_mark || run.footnote_id >= 0 || run.endnote_id >= 0) continue;
    if (run.property_result && (run.property_result->word_count || run.property_result->character_count)) {
      if (run.field_code == "NUMWORDS" || run.field_code == "NUMCHARS") text += u"0";
    } else if (run.assigned_reference) text += run.ReferenceSlice(*run.assigned_reference);
    else text += run.sequence_result.value_or(run.text);
  }
  return text;
}

void WordStatistics::AddText(std::u16string_view text) {
  if (text.empty()) return;
  for (int32_t i = 0; i < static_cast<int32_t>(text.size());) {
    UChar32 cp;
    U16_NEXT(text, i, static_cast<int32_t>(text.size()), cp);
    if (!u_iscntrl(cp)) {
      ++with_spaces;
      if (!u_isUWhiteSpace(cp)) ++characters;
    }
  }
  base::i18n::BreakIterator iterator(text, base::i18n::BreakIterator::BREAK_WORD);
  if (!iterator.Init()) return;
  while (iterator.Advance()) {
    if (!iterator.IsWord()) continue;
    const auto token = iterator.GetString();
    size_t east_asian = 0;
    for (int32_t i = 0; i < static_cast<int32_t>(token.size());) {
      UChar32 cp;
      U16_NEXT(token, i, static_cast<int32_t>(token.size()), cp);
      if (u_hasBinaryProperty(cp, UCHAR_IDEOGRAPHIC) || (cp >= 0x3041 && cp <= 0x30ff)) ++east_asian;
    }
    words += std::max<size_t>(1, east_asian);
  }
}

WordStatistics OfficeDocument::CountWordStatistics(bool include_notes) const {
  WordStatistics counts;
  auto count = [&](const Block& paragraph) { counts.AddText(WordStatistics::ParagraphText(paragraph)); };
  for (const auto& block : blocks) if (!block.endnote_paragraph || include_notes) count(block);
  if (include_notes) {
    for (const auto& [id, range] : footnote_ranges)
      for (size_t i = range.first; i < range.second; ++i) count(footnote_paragraphs[i]);
  }
  return counts;
}

std::optional<double> OfficeDocument::EvaluateWordExpression(const WordTableAggregate& formula,
    base::FunctionRef<std::optional<double>(const WordTableAggregate::Operand&)> resolve,
    base::FunctionRef<std::optional<double>(const WordTableInputs&, const std::vector<std::optional<double>>&)> evaluate_group) const {
  std::vector<std::optional<double>> computed;
  for (const auto& tokens : formula.expressions) {
    if (tokens.size() == 1 && std::holds_alternative<size_t>(tokens.front())) {
      computed.push_back(evaluate_group(formula.groups[std::get<size_t>(tokens.front())], computed));
      continue;
    }
    std::string expression;
    for (const auto& token : tokens) {
      if (auto* literal = std::get_if<std::string>(&token)) { expression += *literal; continue; }
      if (auto* index = std::get_if<size_t>(&token)) {
        auto value = evaluate_group(formula.groups[*index], computed);
        if (!value) { expression.clear(); break; }
        expression += "(" + base::NumberToString(*value) + ")";
        continue;
      }
      if (auto* probe = std::get_if<WordTableAggregate::Defined>(&token)) {
        expression += computed[probe->expression].has_value() ? "(1)" : "(0)";
        continue;
      }
      const auto& operand = std::get<WordTableAggregate::Operand>(token);
      auto number = resolve(operand);
      if (!number) { expression.clear(); break; }
      expression += "(" + base::NumberToString(*number) + ")";
    }
    auto command = ParseCellArithmetic(expression, *this, 0, true);
    auto result = command ? Evaluate(0, *command) : std::nullopt;
    auto calculated = result ? result->Number() : std::nullopt;
    if (result && std::holds_alternative<bool>(result->value)) calculated = std::get<bool>(result->value) ? 1 : 0;
    computed.push_back(calculated);
  }
  return computed.empty() ? std::nullopt : computed.back();
}

namespace {

void PrepareWordCalculator(OfficeDocument& calculator) {
  calculator.format = "xlsx";
  calculator.sections.emplace_back();
  calculator.worksheet_styles.emplace_back();
  calculator.reserved_cells.emplace_back();
}

}  // namespace

void OfficeDocument::UpdateWordFields(bool layout_results_changed, bool clocks_only, bool calculated_forms_only) {
  const auto instant = base::Time::Now();
  std::map<const WordPropertyField*, std::optional<std::u16string>> results;
  std::optional<WordFieldLocale> field_locale;
  std::unique_ptr<OfficeDocument> calculator;
  std::map<std::string, double> calculated_values;
  std::optional<std::map<std::string, std::string>> bookmark_names;
  auto evaluate = [&](const WordPropertyField::Condition& condition, const Run& run) -> std::optional<std::u16string> {
    auto resolve = [&](const WordPropertyField::Condition::Operand& operand) -> std::optional<std::u16string> {
      if (operand.date) return operand.date->FormatClock(instant);
      if (run.assigned_condition) {
        const auto& assigned = (*run.assigned_condition)[&operand == &condition.left ? 0 : 1];
        if (assigned) return *assigned;
      }
      if (operand.bookmark || (!operand.quoted && bookmarks.contains(operand.value))) return BookmarkText(operand.value);
      return base::UTF8ToUTF16(operand.value);
    };
    auto left = resolve(condition.left), right = resolve(condition.right);
    if (!left || !right) return {};
    if (!field_locale) field_locale.emplace();
    return condition.Choose(*left, *right, *field_locale);
  };
  std::optional<WordStatistics> statistics;
  bool result_changed = false;
  auto refresh = [&](auto& story) {
    for (auto& block : story) for (auto& run : block.runs) {
      if (!run.property_result) continue;
      const auto& field = *run.property_result;
      if ((calculated_forms_only && !field.form_calculation) ||
          (filling_forms && !field.form_clock && !field.form_calculation)) continue;
      const auto* text = field.value.get();
      if (field.form_calculation) {
        if (clocks_only) continue;
        auto [it, inserted] = results.try_emplace(&field);
        if (inserted) {
          if (!calculator) {
            calculator = std::make_unique<OfficeDocument>();
            PrepareWordCalculator(*calculator);
          }
          if (!field_locale) field_locale.emplace();
          auto resolve = [&](const WordTableAggregate::Operand& operand) -> std::optional<double> {
            const auto key = base::ToLowerASCII(operand.bookmark);
            auto form = form_bookmarks.find(key);
            if (form == form_bookmarks.end()) {
              if (auto it = calculated_values.find(key); it != calculated_values.end()) return it->second;
              if (!bookmark_names) {
                bookmark_names.emplace();
                for (const auto& [name, position] : bookmarks) bookmark_names->emplace(base::ToLowerASCII(name), name);
              }
              auto it = bookmark_names->find(key);
              if (it == bookmark_names->end()) return {};
              auto text = BookmarkText(it->second);
              return text ? field_locale->Parse(base::UTF16ToUTF8(base::TrimWhitespace(*text, base::TRIM_ALL))) : std::nullopt;
            }
            const auto& source = checkboxes[form->second];
            const auto& value = source.current;
            if (!source.choices) return value.value() ? 1. : 0.;
            const auto& label = source.choices->dropdown && value.selection < source.choices->labels.size() ?
                source.choices->labels[value.selection] : value.text;
            if (source.choices->input == WordFormChoices::Input::kNumber && !base::TrimWhitespace(label, base::TRIM_ALL).empty()) {
              double number = 0;
              if (source.choices->FormatInput(label, nullptr, &number)) return number;
            }
            return field_locale->Parse(base::UTF16ToUTF8(base::TrimWhitespace(label, base::TRIM_ALL)));
          };
          auto group = [](const WordTableInputs& inputs, const std::vector<std::optional<double>>& computed) -> std::optional<double> {
            if (!inputs.ranges.empty() || !inputs.axes.empty() || !inputs.directions.empty()) return {};
            auto values = inputs.literals;
            for (size_t child : inputs.computed) {
              if (!computed[child]) return {};
              values.push_back(*computed[child]);
            }
            if (values.empty()) return {};
            switch (inputs.kind) {
              case WordTableInputs::kMin: return std::ranges::min(values);
              case WordTableInputs::kMax: return std::ranges::max(values);
              case WordTableInputs::kCount: return values.size();
              case WordTableInputs::kProduct: return std::accumulate(values.begin(), values.end(), 1., std::multiplies<>());
              case WordTableInputs::kSum: return std::accumulate(values.begin(), values.end(), 0.);
              case WordTableInputs::kAverage: return std::accumulate(values.begin(), values.end(), 0.) / values.size();
            }
          };
          if (auto value = calculator->EvaluateWordExpression(*field.form_calculation, resolve, group)) {
            if (!field.calculated_form_name.empty()) calculated_values[field.calculated_form_name] = *value;
            auto raw = base::NumberToString16(*value);
            if (auto dot = raw.find(u'.'); dot != raw.npos) raw.replace(dot, 1, base::UTF8ToUTF16(field_locale->decimal));
            it->second = field.picture.empty() ? raw : FormatNumberCode(*value, field.picture, false).value_or(raw);
          }
        }
        if (!it->second) continue;
        text = &*it->second;
      } else if (field.file_name != WordPropertyField::FileName::kNone) {
        if (path.empty()) continue;
        auto [it, inserted] = results.try_emplace(&field);
        if (inserted) it->second = field.FileNameText(path);
        text = &*it->second;
      } else if (field.revision_number && word_revision) {
        auto [it, inserted] = results.try_emplace(&field);
        if (inserted) it->second = base::NumberToString16(*word_revision);
        text = &*it->second;
      } else if (field.word_count || field.character_count) {
        if (clocks_only) continue;
        if (!statistics) statistics = CountWordStatistics();
        auto [it, inserted] = results.try_emplace(&field);
        if (inserted) it->second = base::NumberToString16(field.character_count ? statistics->characters : statistics->words);
        text = &*it->second;
      } else if (field.clock != WordPropertyField::Clock::kNone || field.condition) {
        if (field.condition && (clocks_only || field.condition->UsesPage())) continue;
        if (field.metadata_time.is_null() && (field.clock == WordPropertyField::Clock::kCreated || field.clock == WordPropertyField::Clock::kPrinted ||
            (field.clock == WordPropertyField::Clock::kSaved && last_word_save.is_null()))) continue;
        auto [it, inserted] = results.try_emplace(&field);
        if (inserted) it->second = field.condition ? evaluate(*field.condition, run) : field.FormatClock(
            field.clock == WordPropertyField::Clock::kSaved && !last_word_save.is_null() ? last_word_save :
            field.metadata_time.is_null() ? instant : field.metadata_time);
        if (!it->second) continue;
        text = &*it->second;
      } else if (clocks_only) continue;
      const auto& value = *text;
      auto updated = field.ResultSlice(run, value);
      result_changed |= run.sequence_result != updated;
      run.sequence_result = std::move(updated);
      if (run.origin < block.original.size()) block.original[run.origin].sequence_result = run.sequence_result;
      layout_results_changed |= run.sequence_result != run.text;
    }
  };
  if (!clocks_only && !calculated_forms_only) RefreshCaptionFields();
  if (has_property_fields) {
    refresh(blocks);
    for (auto& [part, story] : word_stories) refresh(story);
  }

  if (result_changed || (layout_results_changed && !word_fields_updated)) {
    word_fields_updated = true;
    ++calculation_generation_;
  }
  if (clocks_only || calculated_forms_only) return;
  for (const auto& block : blocks)
    for (const auto& run : block.runs)
      if ((run.table_aggregate != nullptr || run.field_code == "AGGREGATE_CONTINUATION") &&
          run.sequence_result && *run.sequence_result != run.text) {
        if (!word_fields_updated) ++calculation_generation_;
        word_fields_updated = true;
        return;
      }
}

void OfficeDocument::RefreshWordTableAggregates(const std::set<size_t>& tables) {
  const WordFieldLocale locale;
  struct Cell {
    std::vector<size_t> paragraphs;
    std::array<size_t, 4> inputs{};
    std::array<bool, 4> uses{};
    size_t node = 0;
  };
  struct Values {
    double sum = 0, minimum = 0, maximum = 0, product = 1;
    size_t count = 0;
    void Include(const Values& other) {
      if (!other.count) return;
      minimum = count ? std::min(minimum, other.minimum) : other.minimum;
      maximum = count ? std::max(maximum, other.maximum) : other.maximum;
      sum += other.sum;
      product = product == 0 || other.product == 0 ? 0 : product * other.product;
      count += other.count;
    }
    double Result(WordTableInputs::Kind kind) const {
      switch (kind) {
        case WordTableInputs::kSum: return sum;
        case WordTableInputs::kProduct: return product;
        case WordTableInputs::kCount: return count;
        case WordTableInputs::kMin: return minimum;
        case WordTableInputs::kMax: return maximum;
        case WordTableInputs::kAverage: return count ? sum / count : 0;
      }
    }
  };
  struct Node {
    std::vector<size_t> users;
    size_t waiting = 0;
    Values values;
    Cell* cell = nullptr;
  };
  using Key = std::tuple<size_t, int, int>;
  using Line = std::pair<size_t, int>;
  std::map<Key, Cell> cells;
  struct LineSum { size_t node = 0, remaining = 0; };
  std::array<std::map<Line, LineSum>, 4> lines;
  bool has_ranges = false;
  std::vector<Node> nodes(1);  // Zero is the sum at the edge of a row or column.
  for (size_t i = 0; i < blocks.size(); ++i) {
    const auto& block = blocks[i];
    if (!tables.contains(block.formula_table) || block.merge_anchor) continue;
    auto& cell = cells[{block.formula_table, block.formula_row, block.column}];
    if (cell.paragraphs.empty()) {
      cell.node = nodes.size();
      nodes.emplace_back().cell = &cell;
    }
    cell.paragraphs.push_back(i);
    for (const auto& run : block.runs) {
      if (!run.table_aggregate) continue;
      for (const auto& expression : run.table_aggregate->expressions) for (const auto& token : expression)
        has_ranges |= std::holds_alternative<WordTableAggregate::Operand>(token);
      for (const auto& group : run.table_aggregate->groups) {
        has_ranges |= !group.ranges.empty() || !group.axes.empty();
        for (size_t d : group.directions) {
          if (!cell.uses[d]) ++lines[d][{block.formula_table, d < 2 ? block.formula_row : block.column}].remaining;
          cell.uses[d] = true;
        }
      }
    }
  }
  auto depend = [&](size_t user, size_t input) {
    if (!input) return;
    ++nodes[user].waiting;
    nodes[input].users.push_back(user);
  };
  std::map<const WordTableInputs*, std::vector<size_t>> range_inputs;
  std::map<const WordTableAggregate::Operand*, size_t> references;
  std::map<std::string, std::string> bookmark_names;
  OfficeDocument calculator;
  PrepareWordCalculator(calculator);
  if (has_ranges) {
    for (const auto& [name, start] : bookmarks) bookmark_names.emplace(base::ToUpperASCII(name), name);
    // Vertical merge continuations have grid addresses but share their anchor's value.
    std::map<size_t, const Cell*> anchors;
    std::map<Key, const Cell*> grid;
    for (const auto& [key, cell] : cells) {
      grid.emplace(key, &cell);
      for (auto i : cell.paragraphs) anchors.emplace(blocks[i].source_index, &cell);
    }
    for (const auto& block : blocks) {
      if (!block.merge_anchor || !tables.contains(block.formula_table)) continue;
      if (auto anchor = anchors.find(*block.merge_anchor); anchor != anchors.end())
        grid.emplace(Key{block.formula_table, block.formula_row, block.column}, anchor->second);
    }
    size_t visited = 0;
    for (const auto& [key, cell] : cells) {
      const auto table = std::get<0>(key);
      for (size_t i : cell.paragraphs) for (const auto& run : blocks[i].runs) {
        if (!run.table_aggregate) continue;
        for (const auto& expression : run.table_aggregate->expressions) for (const auto& token : expression) {
          auto* operand = std::get_if<WordTableAggregate::Operand>(&token);
          if (!operand) continue;
          const Cell* input = nullptr;
          if (operand->cell) {
            const auto address = *operand->cell;
            auto it = grid.upper_bound({table, address.row, address.column});
            if (it != grid.begin()) {
              --it;
              const auto& [owner, row, col] = it->first;
              if (owner == table && row == address.row &&
                  address.column < col + blocks[it->second->paragraphs.front()].grid_span) input = it->second;
            }
          } else if (auto name = bookmark_names.find(operand->bookmark); name != bookmark_names.end()) {
            size_t index = BookmarkBlock(bookmarks.at(name->second));
            if (index < blocks.size()) {
              auto it = anchors.find(blocks[index].source_index);
              if (it != anchors.end()) input = it->second;
            }
          }
          if (input) { references[operand] = input->node; depend(cell.node, input->node); }
        }
        for (const auto& group : run.table_aggregate->groups) {
          auto ranges = group.ranges;
          for (const auto& [row_axis, number] : group.axes) {
            const int axis = number ? number - !row_axis : row_axis ? std::get<1>(key) : std::get<2>(key);
            ranges.push_back(row_axis ? CellRange{{axis, 0}, {axis, 16383}} :
                                        CellRange{{1, axis}, {1048576, axis}});
          }
          for (const auto& range : ranges) {
            std::set<size_t> counted;
            auto it = grid.lower_bound({table, range.first.row, 0});
            while (it != grid.end()) {
              const auto& [owner, row, column] = it->first;
              if (owner != table || row > range.last.row) break;
              if (++visited > 5 * kMaxDocumentBlocks) return;
              if (column > range.last.column) {
                it = grid.lower_bound({table, row + 1, 0});
                continue;
              }
              const auto& input = *it->second;
              const auto& block = blocks[input.paragraphs.front()];
              if (input.node != cell.node &&
                  column + block.grid_span > range.first.column && counted.insert(input.node).second) {
                range_inputs[&group].push_back(input.node);
                depend(cell.node, input.node);
              }
              ++it;
            }
          }
        }
      }
    }
  }
  for (size_t d = 0; d < lines.size(); ++d) {
    if (lines[d].empty()) continue;
    auto visit = [&](auto& entry) {
      auto& [key, cell] = entry;
      const auto& [table, row, column] = key;
      const auto& block = blocks[cell.paragraphs.front()];
      const int first = d < 2 ? row : column;
      const int span = d < 2 ? 1 : block.grid_span;
      auto& axis = lines[d];
      for (auto it = axis.lower_bound({table, first}); it != axis.end() && it->first.first == table &&
           it->first.second < first + span;) {
        auto current = it++;
        auto& sum = current->second.node;
        if (cell.uses[d] && current->first.second == first) {
          cell.inputs[d] = sum;
          depend(cell.node, sum);
          if (!--current->second.remaining) { axis.erase(current); continue; }
        }
        if (block.repeat_header) continue;
        if (!sum) { sum = cell.node; continue; }
        if (nodes.size() >= 5 * kMaxDocumentBlocks) return false;
        size_t next = nodes.size();
        nodes.emplace_back();
        depend(next, sum);
        depend(next, cell.node);
        sum = next;
      }
      return true;
    };
    if (d % 2) {
      for (auto it = cells.rbegin(); it != cells.rend(); ++it) if (!visit(*it)) return;
    } else {
      for (auto& entry : cells) if (!visit(entry)) return;
    }
  }
  std::vector<size_t> ready;
  for (size_t i = 1; i < nodes.size(); ++i) if (!nodes[i].waiting) ready.push_back(i);
  while (!ready.empty()) {
    auto& node = nodes[ready.back()];
    ready.pop_back();
    if (const auto* cell = node.cell) {
      std::u16string text;
      bool keep_cached_field = false;
      for (auto i : cell->paragraphs) {
        auto& block = blocks[i];
        if (!text.empty()) text += u' ';
        for (auto& run : block.runs) {
          if (run.table_aggregate || run.field_code == "AGGREGATE_CONTINUATION") {
            std::u16string raw;
            if (run.table_aggregate) {
              keep_cached_field = false;
              auto evaluate_group = [&](const WordTableInputs& group, const std::vector<std::optional<double>>& computed) -> std::optional<double> {
                Values inputs;
                for (double n : group.literals) inputs.Include({n, n, n, n, 1});
                for (size_t argument : group.computed) {
                  if (!computed[argument]) return {};
                  double n = *computed[argument];
                  inputs.Include({n, n, n, n, 1});
                }
                for (size_t d : group.directions) inputs.Include(nodes[cell->inputs[d]].values);
                if (auto it = range_inputs.find(&group); it != range_inputs.end())
                  for (size_t input : it->second) inputs.Include(nodes[input].values);
                return inputs.Result(group.kind);
              };
              auto resolve = [&](const WordTableAggregate::Operand& operand) {
                std::optional<double> number;
                if (operand.cell) {
                  if (auto ref = references.find(&operand); ref != references.end() && nodes[ref->second].values.count)
                    number = nodes[ref->second].values.sum;
                } else if (auto name = bookmark_names.find(operand.bookmark); name != bookmark_names.end()) {
                  auto saved = BookmarkText(name->second);
                  if (saved) number = locale.Parse(base::UTF16ToUTF8(base::TrimWhitespace(*saved, base::TRIM_ALL)));
                }
                return number;
              };
              const auto calculated = calculator.EvaluateWordExpression(*run.table_aggregate, resolve, evaluate_group);
              if (!calculated) {
                keep_cached_field = true;
                if (!run.hidden) text += run.sequence_result.value_or(run.text);
                continue;
              }
              const double value = *calculated;
              raw = base::NumberToString16(value);
              if (auto dot = raw.find(u'.'); dot != raw.npos)
                raw.replace(dot, 1, base::UTF8ToUTF16(locale.decimal));
              run.sequence_result = run.table_number_format.empty() ? raw :
                  OfficeDocument::FormatNumberCode(value, run.table_number_format, false).value_or(raw);
            } else if (keep_cached_field) {
              if (!run.hidden) text += run.sequence_result.value_or(run.text);
              continue;
            } else run.sequence_result = std::u16string();
            if (!run.hidden) text += raw;
            if (run.origin < block.original.size()) block.original[run.origin].sequence_result = run.sequence_result;
          } else if (!run.hidden) text += run.sequence_result.value_or(run.text);
        }
      }
      if (auto n = locale.Parse(base::UTF16ToUTF8(base::TrimWhitespace(text, base::TRIM_ALL))))
        node.values = {*n, *n, *n, *n, 1};
    }
    for (size_t user : node.users) {
      if (!nodes[user].cell) nodes[user].values.Include(node.values);
      if (!--nodes[user].waiting) ready.push_back(user);
    }
  }
  // A circular field and the fields depending on it retain their stored results.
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
  std::set<size_t> formula_tables;
  for (const auto& block : blocks)
    if (block.formula_table && std::ranges::any_of(block.runs, [](const Run& run) {
          return run.table_aggregate != nullptr;
        })) formula_tables.insert(block.formula_table);
  has_table_formulas = !formula_tables.empty();
  struct Sequence { int64_t value = 0; size_t last = 0; };
  std::map<std::pair<int, std::string>, Sequence> sequences;
  struct InlineList {
    int level = 0;
    std::array<std::optional<int64_t>, 9> counters;
  };
  std::map<std::tuple<int, std::string, int>, InlineList> inline_lists;
  std::map<int, std::pair<std::string, int>> last_list;
  std::map<int, std::array<int, 10>> automatic_numbers;
  using Assignments = std::map<std::string, std::shared_ptr<const std::u16string>>;
  Assignments assigned;
  auto bind_reference = [&](Block& block, Run& run, Assignments& local) {
    if (run.set_bookmark_value) local[run.field_target] = run.set_bookmark_value;
    if (run.property_result && run.property_result->condition) {
      const auto& condition = *run.property_result->condition;
      auto lookup = [&](const auto& operand) -> std::shared_ptr<const std::u16string> {
        if (operand.quoted || operand.date || operand.page != WordPropertyField::Condition::Operand::Page::kNone) return {};
        const auto name = base::ToLowerASCII(operand.value);
        if (auto it = local.find(name); it != local.end()) return it->second;
        auto it = assigned.find(name);
        return it == assigned.end() ? nullptr : it->second;
      };
      Run::ConditionValues values{lookup(condition.left), lookup(condition.right)};
      if (!values[0] && !values[1]) run.assigned_condition.reset();
      else if (!run.assigned_condition || *run.assigned_condition != values)
        run.assigned_condition = std::make_shared<const Run::ConditionValues>(std::move(values));
      if (run.origin < block.original.size()) block.original[run.origin].assigned_condition = run.assigned_condition;
    }
    if (!run.text_reference || run.note_reference || run.relative_page_source ||
        run.reference_number != WordReferenceNumber::kText) return;
    auto name = base::ToLowerASCII(run.field_target);
    auto found = local.find(name);
    if (found != local.end()) run.assigned_reference = found->second;
    else {
      auto global = assigned.find(name);
      run.assigned_reference = global == assigned.end() ? nullptr : global->second;
    }
    if (run.origin < block.original.size()) block.original[run.origin].assigned_reference = run.assigned_reference;
  };
  std::array<size_t, 9> headings{};
  for (size_t i = 0; i < blocks.size(); ++i) {
    auto& block = blocks[i];
    const bool body = !block.floating_text && !block.endnote_paragraph;
    if (body && block.heading_style && block.outline < 9)
      std::fill(headings.begin() + block.outline, headings.end(), i + 1);
    const int story = body ? -1 : block.floating_text ? block.shape : -2;
    if (block.list_number) {
      last_list[story] = {{}, block.num_id};
      auto& list = inline_lists[{story, {}, block.num_id}];
      list.level = std::min(8, int(block.level) + 1);
      for (size_t n = 0; n < block.list_number->counters.size() && n < 9; ++n)
        list.counters[n] = block.list_number->counters[n];
      for (size_t n = block.level + 1; n < 9; ++n) {
        auto entry = list_levels.find({block.num_id, static_cast<int>(n)});
        if (entry == list_levels.end() || entry->second.restart > block.level) list.counters[n].reset();
      }
    }
    size_t position = 0;
    for (auto& run : block.runs) {
      const size_t field_position = position;
      position += run.text.size();
      bind_reference(block, run, assigned);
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
      } else if (field.autonum) {
        auto& numbers = automatic_numbers[story];
        int level = std::clamp(block.heading_style ? block.outline : 9, 0, 9);
        std::fill(numbers.begin() + level + 1, numbers.end(), 0);
        value = WordNumber(++numbers[level], "decimal") + field.number_suffix;
      } else if (field.listnum) {
        auto& selected = last_list[story];
        if (!field.target.empty()) selected = {field.list_definition ? std::string() : field.target, field.list_definition};
        if (selected.first.empty() && !selected.second) selected.first = "numberdefault";
        const auto& [name, id] = selected;
        auto& list = inline_lists[{story, name, id}];
        const int level = field.list_level >= 0 ? field.list_level : list.level;
        list.level = level;
        auto definition = list_levels.find({id, level});
        const int start = definition == list_levels.end() ? 1 : definition->second.start;
        for (int deeper = level + 1; deeper < 9; ++deeper) {
          auto entry = list_levels.find({id, deeper});
          if (entry == list_levels.end() || entry->second.restart > level) list.counters[deeper].reset();
        }
        auto& current = list.counters[level];
        current = field.reset ? *field.reset : current ? *current + 1 : start;
        constexpr std::array<std::string_view, 9> inline_formats{
            "decimal", "lowerLetter", "lowerRoman", "decimal", "lowerLetter", "lowerRoman", "decimal", "lowerLetter", "lowerRoman"};
        constexpr std::array<std::string_view, 9> outline_formats{
            "upperRoman", "upperLetter", "decimal", "lowerLetter", "decimal", "lowerLetter", "lowerRoman", "lowerLetter", "lowerRoman"};
        auto number = [&](int n) {
          auto entry = list_levels.find({id, n});
          auto number_format = name == "outlinedefault" ? outline_formats[n] : inline_formats[n];
          if (entry != list_levels.end()) number_format = entry->second.format;
          if (name == "legaldefault" || (definition != list_levels.end() && definition->second.legal)) number_format = "decimal";
          const auto initial = entry == list_levels.end() ? 1 : entry->second.start;
          return WordNumber(list.counters[n].value_or(initial), number_format);
        };
        std::u16string label;
        if (definition != list_levels.end()) {
          auto pattern = std::u16string_view(definition->second.pattern);
          for (size_t n = 0; n < pattern.size(); ++n) {
            if (pattern[n] == u'%' && n+1 < pattern.size() && pattern[n+1] >= u'1' && pattern[n+1] <= u'9')
              label += number(pattern[++n] - u'1');
            else label += pattern[n];
          }
        } else if (name == "legaldefault") {
          for (int n = 0; n <= level; ++n) { if (n) label += u'.'; label += number(n); }
          label += u'.';
        } else if (name == "outlinedefault") {
          label = (level >= 4 ? u"(" : u"") + number(level) + (level < 3 ? u"." : u")");
        } else {
          label = (level >= 3 && level < 6 ? u"(" : u"") + number(level) + (level >= 6 ? u"." : u")");
        }
        value = std::move(label);
      } else {
        auto& seq = sequences[{body ? -1 : block.floating_text ? block.shape : -2, field.target}];
        if (body && field.heading && headings[field.heading - 1] > seq.last) seq.value = 0;
        seq.last = i + 1;
        if (field.reset) seq.value = *field.reset;
        else if (!field.repeat) ++seq.value;
        if (field.hide) {
          run.hidden_sequence_number = seq.value;
          if (run.origin < block.original.size()) block.original[run.origin].hidden_sequence_number = seq.value;
        }
        value = field.hide ? std::u16string() : WordNumber(seq.value, field.format);
      }
      if (field.locked) continue;
      run.sequence_result = value.value_or(run.text);
      // This is derived display data. Source run comparisons still track user edits.
      if (run.origin < block.original.size() && block.original[run.origin].caption == run.caption)
        block.original[run.origin].sequence_result = run.sequence_result;
    }
  }
  for (auto& [part, story] : word_stories) {
    Assignments local;
    for (auto& block : story) for (auto& run : block.runs) bind_reference(block, run, local);
  }
  if (!formula_tables.empty()) RefreshWordTableAggregates(formula_tables);
}

void OfficeDocument::NumberSlideParagraphs(base::span<Block> paragraphs) {
  struct Counter { std::string scheme; int value = 0; };
  std::array<Counter, 9> numbers;
  size_t body = SIZE_MAX;
  for (auto& block : paragraphs) {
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
  if (format == "pptx") NumberSlideParagraphs(blocks);
}

namespace {
CharacterFormat DraftStyle(DraftRole role, const CharacterFormat* typing) {
  CharacterFormat style = typing ? *typing : CharacterFormat{};
  if (role == DraftRole::kTitle || role == DraftRole::kHeading) {
    style.bold = true;
    style.half_points = role == DraftRole::kTitle ? kDraftTitleHalfPoints : 28;
  }
  return style;
}
}  // namespace

std::optional<size_t> OfficeDocument::TitleParagraph(Cursor cursor) const {
  const bool has_cursor = cursor.block < blocks.size();
  if (has_cursor) {
    const auto& active = blocks[cursor.block];
    if (active.body_paragraph &&
        (active.title_style || (active.outline < 9 && !cursor.selection.is_empty()))) return cursor.block;
  }

  std::optional<size_t> first_text, title, heading;
  size_t titles = 0, headings = 0;
  for (size_t i = 0; i < blocks.size(); ++i) {
    const auto& block = blocks[i];
    if (!block.body_paragraph || block.floating_text || block.endnote_paragraph) continue;
    if (first_text && !block.title_style && block.outline >= 9) continue;
    if (std::ranges::none_of(block.runs, [](const Run& run) {
          return !run.hidden && !base::ContainsOnlyChars(run.text, base::kWhitespaceUTF16);
        })) continue;
    if (!first_text) first_text = i;
    if (block.title_style) { title = i; ++titles; }
    if (block.outline < 9) { heading = i; ++headings; }
  }
  if (titles == 1) return title;
  if (titles > 1) return {};
  if (has_cursor) {
    const auto& active = blocks[cursor.block];
    if (!cursor.selection.is_empty() || (active.body_paragraph && active.outline < 9)) return cursor.block;
  }
  // Word drafts use direct formatting on their opening title paragraph.
  if (first_text && std::ranges::all_of(blocks[*first_text].runs, [](const Run& run) {
        return run.hidden || base::ContainsOnlyChars(run.text, base::kWhitespaceUTF16) ||
               ((run.bold || run.complex_bold) && run.half_points == kDraftTitleHalfPoints);
      })) return first_text;
  if (headings == 1) return heading;
  return {};
}

Cursor OfficeDocument::InsertDraft(Cursor cursor, const WordDraft& draft, const CharacterFormat* typing) {
  if (format != "docx" || filling_forms || cursor.block >= blocks.size() ||
      !blocks[cursor.block].editable || !cursor.selection.IsValid() ||
      cursor.selection.GetMax() > blocks[cursor.block].Text().size() || draft.roles.empty()) return cursor;
  if (draft.roles.size() > 1) return Split(cursor, draft.text, typing, draft.roles);
  auto style = DraftStyle(draft.roles.front(), typing);
  gfx::Range range(cursor.selection.GetMin(), cursor.selection.GetMax());
  cursor.selection = ReplaceText(cursor, base::span_from_ref(range), draft.text, &style);
  return cursor;
}

Cursor OfficeDocument::Split(Cursor cursor, std::u16string_view pasted, const CharacterFormat* typing,
                             base::span<const DraftRole> roles) {
  const size_t boundaries = pasted.empty() ? 1 : std::ranges::count(pasted, u'\n');
  if (!boundaries || boundaries > kMaxDocumentBlocks - blocks.size() ||
      (!roles.empty() && roles.size() != boundaries + 1)) return cursor;
  const auto& source = blocks.at(cursor.block);
  if ((format != "docx" && format != "pptx") || !source.editable || source.permission_range ||
      std::ranges::any_of(source.runs, &Run::IsProtectedField)) return cursor;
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
      const auto style = roles.empty() ? std::nullopt :
          std::optional(DraftStyle(roles[change.new_paragraphs.size()], typing));
      paragraph.runs = paragraph.RunsWithText(gfx::Range(at), gfx::Range(at + value.size()), text,
                                              style ? &*style : typing);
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
  return anchor.editable && !anchor.permission_range && anchor.body_paragraph && rows > 0 && columns > 0 && columns <= 63 &&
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

bool InsertWordGridTrack(std::vector<int>& widths, int position, int donor) {
  if (position < 0 || size_t(position) > widths.size() || donor < 0 || size_t(donor) >= widths.size()) return false;
  const size_t first = position > 0 && widths.size() > 1 ? 1 : 0;
  int total = 0;
  for (size_t i = first; i < widths.size(); ++i) total += widths[i];
  if (total < static_cast<int>(widths.size() - first + 1)) return false;
  const int new_width = widths[donor];
  widths.insert(widths.begin() + position, new_width);
  const int weight = total + new_width;
  int used = 0, cumulative = 0;
  for (size_t i = first; i < widths.size(); ++i) {
    cumulative += widths[i];
    const int remaining = static_cast<int>(widths.size() - 1 - i);
    const int edge = std::clamp(static_cast<int>(int64_t{total} * cumulative / weight), used + 1, total - remaining);
    widths[i] = edge - used;
    used = edge;
  }
  return true;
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
      !blocks[right].editable || blocks[right].permission_range || blocks[right-1].permission_range || std::ranges::any_of(blocks[right].runs, &Run::IsProtectedField) ||
      std::ranges::any_of(blocks[right - 1].runs, &Run::IsProtectedField) || !blocks[right - 1].SameParagraphSource(blocks[right])) return cursor;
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
  return change.story_part.empty() && (!change.previous_auto_sizes.empty() || !change.script_sizes.empty() || change.resized_track || change.sheet_structure || !change.script_cells.empty() || !change.inserted.empty() || !change.new_paragraphs.empty());
}

std::string OfficeDocument::StoryHistory(bool redo) const {
  if (redo ? !can_redo() : !can_undo()) return {};
  return history_[redo ? position_ : position_ - 1].story_part;
}

namespace {

// Only copy character appearance. A fragment keeps its origin, text, field and link metadata.
bool ClearWordDirectFormatting(Run& run, const Block& block) {
  const auto* source = run.origin < block.word_run_bases.size() ? &block.word_run_bases[run.origin] : nullptr;
  const Run& inherited = run.cleared_word_base ? *run.cleared_word_base :
      source && source->style ? *source->style : block.mark;
  bool changed = source && source->has_direct && !run.cleared_word_base;
  auto restore = [&](auto member) {
    if (run.*member != inherited.*member) {
      run.*member = inherited.*member;
      changed = true;
    }
  };
  for (auto member : {&Run::bold, &Run::italic, &Run::complex_bold, &Run::complex_italic,
                      &Run::east_asian_hint, &Run::snap_to_grid, &Run::korean_language, &Run::chinese_language,
                      &Run::chinese_charset, &Run::heavy_underline, &Run::small_caps, &Run::all_caps,
                      &Run::double_strike, &Run::strike, &Run::hidden, &Run::no_proof,
                      &Run::complex_script, &Run::rtl, &Run::text_no_fill, &Run::rotated_text,
                      &Run::special_vanish}) restore(member);
  for (auto member : {&Run::size, &Run::half_points, &Run::complex_half_points, &Run::word_position,
                      &Run::kerning_threshold}) restore(member);
  for (auto member : {&Run::family, &Run::east_asian_family, &Run::high_ansi_family, &Run::complex_family,
                      &Run::language, &Run::east_asian_language, &Run::bidi_language}) restore(member);
  restore(&Run::underline);
  for (auto member : {&Run::underline_color, &Run::highlight, &Run::rgb}) restore(member);
  restore(&Run::slide_underline);
  restore(&Run::fit_text);
  restore(&Run::tracking);
  restore(&Run::baseline);
  restore(&Run::numeric_spacing);
  restore(&Run::numeric_form);
  restore(&Run::stylistic_sets);
  restore(&Run::contextual_alternates);
  restore(&Run::ligatures);
  restore(&Run::emphasis);
  restore(&Run::text_alpha);
  restore(&Run::text_line);
  restore(&Run::text_gradient);
  restore(&Run::outline_style);
  restore(&Run::character_border);
  restore(&Run::combined);
  if (changed && !run.cleared_word_base) {
    run.cleared_word_base = source && source->style ? source->style : std::make_shared<const Run>(block.mark);
    run.properties = Run::Properties::kLeaf;
  }
  return changed;
}

}  // namespace

bool OfficeDocument::RewriteRanges(Block& block, base::span<const gfx::Range> matches,
                                   std::u16string_view replacement, const CharacterFormat* format) {
  if (matches.empty()) return false;
  size_t field_offset = 0;
  for (const auto& run : block.runs) {
    if (run.IsProtectedField()) for (const auto& range : matches)
      if (range.GetMin() < field_offset + run.text.size() && range.GetMax() > field_offset) return false;
    field_offset += run.text.size();
  }
  // Each source leaf retains at least one run, even after deleting all of its
  // text. The writer uses those origins to preserve surrounding XML.
  bool changed = false;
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
        if (apply && format) formatted |= format->clear_direct_formatting ?
            ClearWordDirectFormatting(run, block) : format->Apply(run, part);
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
    changed |= formatted;
    offset = end;
  }
  while (tab < block.position_tabs.size()) block.position_tabs[tab++].before_run = result.size();
  block.runs = std::move(result);
  return !format || changed;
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

std::optional<std::u16string> OfficeDocument::BookmarkText(const std::string& name, bool note_mark_only) const {
  auto start = bookmarks.find(name), end = bookmark_ends.find(name);
  if (start == bookmarks.end() || end == bookmark_ends.end()) return {};
  const size_t first = BookmarkBlock(start->second), last = BookmarkBlock(end->second);
  if (first > last || first >= blocks.size()) return {};
  std::u16string text;
  for (size_t i = first; i <= last && i < blocks.size(); ++i) {
    if (blocks[i].floating_text != blocks[first].floating_text ||
        (blocks[i].floating_text && blocks[i].shape != blocks[first].shape) ||
        blocks[i].endnote_paragraph != blocks[first].endnote_paragraph) continue;
    bool custom_mark = false;
    if (!note_mark_only && i != first) text += u'\n';
    for (const auto& run : blocks[i].runs) {
      if (i == first && run.origin < start->second.first_run) continue;
      if (i == last && run.origin >= end->second.first_run) break;
      if (note_mark_only) {
        if (run.footnote_id >= 0 || run.endnote_id >= 0) {
          if (!run.text.empty()) return run.text;
          custom_mark = true;
        } else if (custom_mark && !run.text.empty()) return run.text;
        continue;
      }
      text += run.sequence_result ? *run.sequence_result : run.text;
    }
  }
  return note_mark_only ? std::nullopt : std::optional(std::move(text));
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
  if (format != "docx" || !source.editable || source.permission_range || patch.empty()) return;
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

gfx::Size WordRelativeSize::Resolve(const WordSection& section, int64_t page, gfx::Size original) const {
  auto extent = [&](const Axis& axis, bool horizontal, int fallback) {
    if (axis.fraction <= 0) return fallback;
    const int paper = horizontal ? section.paper_width : section.paper_height;
    const int before = horizontal ? section.LeftMargin(page) : section.margin_top;
    const int after = horizontal ? section.RightMargin(page) : section.margin_bottom;
    int basis;
    if (axis.from == "page") basis = paper;
    else if (axis.from == "margin") basis = paper - before - after;
    else if (axis.from == (horizontal ? "leftMargin" : "topMargin")) basis = before;
    else if (axis.from == (horizontal ? "rightMargin" : "bottomMargin")) basis = after;
    else if (axis.from == "insideMargin") basis = page % 2 ? before : after;
    else if (axis.from == "outsideMargin") basis = page % 2 ? after : before;
    else return fallback;
    return std::clamp(base::ClampRound(basis * axis.fraction), 1, 32768);
  };
  return {extent(width, true, original.width()), extent(height, false, original.height())};
}

gfx::Rect WordShapeAnchor::ResizedBounds(const WordSection& page, int64_t number, gfx::Rect bounds) const {
  const auto size = relative_size.Resolve(page, number, cell_drawing.size());
  if (size == cell_drawing.size()) return bounds;
  const double sx = cell_drawing.width() ? double(size.width()) / cell_drawing.width() : 1;
  const double sy = cell_drawing.height() ? double(size.height()) / cell_drawing.height() : 1;
  return {cell_drawing.x() + base::ClampRound((bounds.x() - cell_drawing.x()) * sx),
          cell_drawing.y() + base::ClampRound((bounds.y() - cell_drawing.y()) * sy),
          base::ClampRound(bounds.width() * sx), base::ClampRound(bounds.height() * sy)};
}

gfx::Vector2d WordShapeAnchor::Offset(const WordSection& page, gfx::Rect paragraph, int64_t number, bool table_cell) const {
  if (table_cell && layout_in_cell) {
    auto align = [number](const std::string& value, int space) {
      if (value == "center") return space / 2;
      if (value == "right" || value == "bottom" || (value == "outside" && number % 2) ||
          (value == "inside" && !(number % 2))) return space;
      return 0;
    };
    const auto size = relative_size.Resolve(page, number, cell_drawing.size());
    return {paragraph.x() + align(cell_x_align, paragraph.width() - size.width()),
            paragraph.y() + align(cell_y_align, paragraph.height() - size.height())};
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
  cell_fill.swap(block.cell_fill);
  edited_cell_fill.swap(block.edited_cell_fill);
  edited_cell_alignment.swap(block.edited_cell_alignment);
  if (link_targets) link_targets->swap(block.link_targets);
}

bool OfficeDocument::CommitSlideText(const std::map<size_t, Block>& paragraphs) {
  if (format != "pptx" || opening_viewport) return false;
  if (paragraphs.empty()) return true;
  Cursor anchor{paragraphs.begin()->first, gfx::Range(0)};
  Change change{anchor, anchor, {}, {}};
  for (const auto& [id, edited] : paragraphs) {
    if (id >= blocks.size()) return false;
    const auto& source = blocks[id];
    if (source.section != edited.section || source.slide_fixed || !source.editable || edited.shape != source.shape || !source.PreservesFieldRuns(edited.runs)) return false;
    if (source.runs != edited.runs)
      change.script.emplace(id, ScriptParagraph{edited.runs, source, source.paragraph_patch, source.position_tabs});
  }
  if (!change.script.empty()) {
    SwapScript(change, true);
    Record(std::move(change));
  }
  return true;
}

std::optional<DocumentEdits> OfficeDocument::WordScriptChanges(Cursor cursor, std::map<size_t, Block> paragraphs,
                                                             ScriptWordEdits edits) const {
  // Fold deferred script edits and the editor's unsaved paragraphs into the same
  // source-index representation used by Save, without touching live undo history.
  OfficeDocument draft;
  draft.format = format;
  draft.blocks = blocks;
  draft.word_sections = word_sections;
  draft.word_stories = word_stories;
  draft.default_word_paragraph = default_word_paragraph;
  draft.original_even_headers = original_even_headers;
  draft.even_headers = even_headers;
  draft.new_stories_ = new_stories_;
  draft.next_table_id_ = next_table_id_;
  if (cursor.block == SIZE_MAX) cursor = {0, gfx::Range(0)};
  if (!draft.CommitScriptEdits(cursor, cursor, std::move(paragraphs), std::move(edits))) return {};
  auto changes = draft.Changes();
  changes.refresh_bound_controls = refresh_bound_controls;
  for (size_t i = 0; i < checkboxes.size(); ++i)
    if (checkboxes[i].current != checkboxes[i].original) changes.checkboxes.emplace(i, checkboxes[i].current);
  return changes;
}

bool OfficeDocument::CommitScriptEdits(Cursor before, Cursor after, std::map<size_t, Block> paragraphs, ScriptWordEdits edits,
                                       std::map<size_t, std::vector<gfx::Range>>* feedback_ranges) {
  if (format != "docx" || before.block >= blocks.size() || after.block != before.block) return false;
  Change change{before, after, {}, {}};
  auto same = [](const Block& old, const Block& updated) {
    return old.cell_mark_format == updated.cell_mark_format && old.edited_cell_fill == updated.edited_cell_fill &&
           old.edited_cell_alignment == updated.edited_cell_alignment && old.runs == updated.runs && old.alignment == updated.alignment &&
           old.position_tabs == updated.position_tabs && old.paragraph_patch == updated.paragraph_patch;
  };
  auto& stories = edits.stories;
  std::erase_if(stories.parts, [&](const auto& entry) {
    auto it = word_stories.find(entry.first);
    return it != word_stories.end() && std::ranges::equal(it->second, entry.second, same);
  });
  change.script_stories = std::move(stories);
  for (auto& [index, updated] : paragraphs) {
    if (index >= blocks.size() || !blocks[index].editable || !blocks[index].PreservesFieldRuns(updated.runs)) return false;
    const auto& source = blocks[index];
    if (source.permission_range && (source.cell_mark_format != updated.cell_mark_format ||
        source.edited_cell_fill != updated.edited_cell_fill || source.edited_cell_alignment != updated.edited_cell_alignment ||
        source.alignment != updated.alignment ||
        source.position_tabs != updated.position_tabs || source.paragraph_patch != updated.paragraph_patch)) return false;
    if (!same(blocks[index], updated))
      change.script.emplace(index, ScriptParagraph{std::move(updated.runs), std::move(static_cast<ParagraphFormat&>(updated)),
                                                  std::move(updated.paragraph_patch),
                                                  std::move(updated.position_tabs), updated.cell_fill, updated.edited_cell_fill, updated.edited_cell_alignment,
                                                  updated.link_targets != source.link_targets ? std::optional(std::move(updated.link_targets)) : std::nullopt});
  }
  for (const auto& [section, page] : edits.pages) {
    if (section >= word_sections.size() || !word_sections[section].setup_editable) return false;
    if (page != word_sections[section].geometry) change.pages[section] = {word_sections[section].geometry, page};
  }
  change.inserted = std::move(edits.inserted);
  for (auto& [anchor, cells] : change.inserted) {
    if (anchor >= blocks.size() || !blocks[anchor].body_paragraph || !blocks[anchor].editable || blocks[anchor].permission_range) return false;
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
    if (feedback_ranges) {
      // Publish only committed paragraphs, in their final document order.
      auto snapshot_ranges = std::exchange(*feedback_ranges, {});
      auto inserted = change.inserted.begin();
      size_t shift = 0;
      auto add_inserted = [&] {
        for (size_t i = 0; i < inserted->second.size(); ++i) {
          ++shift;
          (*feedback_ranges)[inserted->first + shift].push_back(gfx::Range::InvalidRange());
        }
        ++inserted;
      };
      for (const auto& [block, paragraph] : change.script) {
        while (inserted != change.inserted.end() && inserted->first < block) add_inserted();
        auto& ranges = (*feedback_ranges)[block + shift];
        ranges = std::move(snapshot_ranges[block]);
        if (ranges.empty()) ranges.push_back(gfx::Range::InvalidRange());
      }
      while (inserted != change.inserted.end()) add_inserted();
    }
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
  lookup_candidates_.reset();
  const auto key = base::i18n::FoldCase(name);
  const size_t tab = workbook_tab_numbers.size() + 1;
  workbook_tab_numbers.emplace(key, tab);
  section_tab_numbers.push_back(tab);
  sheet_by_name.emplace(key, index);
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

bool OfficeDocument::ValidWorksheetName(std::u16string_view name) {
  return !name.empty() && name.size() <= 31 && name.find_first_of(u"[]:*?/\\") == name.npos &&
      name.front() != u'\'' && name.back() != u'\'' && base::i18n::FoldCase(name) != u"history" &&
      std::ranges::none_of(name, [](char16_t c) { return c < 32 || c == 0xfffe || c == 0xffff; });
}

bool OfficeDocument::CanAddNamedWorksheet(const std::u16string& name) const {
  const auto key = base::i18n::FoldCase(name);
  return CanAddWorksheet() && ValidWorksheetName(name) && !sheet_by_name.contains(key) && !other_tab_names.contains(key);
}

bool OfficeDocument::AddWorksheet(std::u16string name) {
  if (!CanAddNamedWorksheet(name)) return false;
  AppendWorksheet(name);
  if (script_revision_) {
    script_revision_ = ++next_revision_;
  } else {
    Change change{};
    change.added_worksheets.push_back(std::move(name));
    Record(std::move(change));
  }
  return true;
}

bool OfficeDocument::AddWorksheet() {
  if (!CanAddWorksheet()) return false;
  for (size_t suffix = sections.size() + 1;; ++suffix) {
    auto name = u"Sheet" + base::NumberToString16(suffix);
    if (CanAddNamedWorksheet(name)) return AddWorksheet(std::move(name));
  }
}

bool OfficeDocument::WorksheetHistory(bool redo) const {
  if (redo ? !can_redo() : !can_undo()) return false;
  return !history_[redo ? position_ : position_ - 1].added_worksheets.empty();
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
  if (base.appearance.foreground != style.appearance.foreground || base.explicit_font_color != style.explicit_font_color ||
      base.font_theme != style.font_theme) edit.font.color = SheetPaint{style.appearance.foreground, style.font_theme};
  if (base.appearance.fill != style.appearance.fill || base.fill_theme != style.fill_theme || base.has_fill != style.has_fill ||
      base.appearance.brush != style.appearance.brush)
    edit.fill = SheetPaint{style.appearance.fill, style.fill_theme};
  if (base.wrap_text != style.wrap_text || base.explicit_wrap != style.explicit_wrap) edit.wrap = style.wrap_text;
  if (base.horizontal != style.horizontal) edit.horizontal = style.horizontal;
  if (base.vertical != style.vertical) edit.vertical = style.vertical;
  return edit;
}
}  // namespace

void OfficeDocument::ApplyFormulaNumberFormat(Block& cell, const SheetCommand& formula) {
  if (cell_styles[cell.cell_style].number_format != 0) return;
  const SheetCommand* function = &formula;
  if (formula.operation == Aggregate::kArithmetic && formula.arguments.size() == 1) {
    auto* nested = std::get_if<SheetCommand::Subexpression>(&formula.arguments.front());
    if (nested) function = nested->get();
  }
  if (function->operation != Aggregate::kNow && function->operation != Aggregate::kTime) return;
  auto style = cell_styles[cell.cell_style];
  style.number_format = function->operation == Aggregate::kTime ? 19 : 22;
  style.explicit_number_format = true;
  const size_t original = cell.original_cell_style.value_or(cell.cell_style);
  auto edit = EditedCellStyle(original, cell_styles[original], style);
  auto [it, added] = derived_cell_styles_.try_emplace(edit, cell_styles.size());
  if (added) cell_styles.push_back(std::move(style));
  cell.original_cell_style = original;
  cell.cell_style = it->second;
}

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
      if (!font.rgb) break;
      [[fallthrough]];
    case C::kFontColor:
      style.appearance.foreground = font.rgb;
      style.font_theme = font.sheet_theme;
      style.explicit_font_color = true;
      break;
    case C::kFill:
      style.appearance.brush.reset();
      style.appearance.fill = font.rgb;
      style.has_fill = font.rgb.has_value();
      style.fill_theme = font.sheet_theme;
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
  const size_t next = InternCellStyle(original, std::move(style));
  if (next == cell.cell_style) return;
  Change change{cursor, cursor, {}, {}};
  cell.original_cell_style = original;
  change.previous_cell_style = std::exchange(cell.cell_style, next);
  Record(std::move(change));
}

size_t OfficeDocument::InternCellStyle(size_t original, CellStyle style) {
  const auto edit = EditedCellStyle(original, cell_styles[original], style);
  if (edit == CellStyleEdit{original}) return original;
  auto [it, added] = derived_cell_styles_.try_emplace(edit, cell_styles.size());
  if (added) cell_styles.push_back(std::move(style));
  return it->second;
}

bool OfficeDocument::SetScriptCellFormat(size_t sheet, CellAddress address, const CharacterFormat& font,
                                         std::optional<uint32_t> fill, bool& changed, const CellStyleEdit& layout) {
  changed = false;
  if (!script_revision_ || !CanFormatSheetCell(sheet) || worksheet_styles[sheet].Anchor(address) != address)
    return false;
  const auto index = OpenBlankCell(sheet, address, true);
  if (!index) return false;
  auto& cell = blocks[*index];
  auto style = cell_styles[cell.cell_style];
  if (layout.number) {
    style.number_format = *layout.number;
    style.explicit_number_format = true;
  }
  if (layout.wrap) {
    style.wrap_text = *layout.wrap;
    style.explicit_wrap = true;
  }
  if (!layout.horizontal.empty()) style.horizontal = layout.horizontal;
  if (!layout.vertical.empty()) style.vertical = layout.vertical;
  if (layout.font.underline) {
    style.underline = *layout.font.underline;
    style.explicit_underline = true;
  }
  if (font.family) {
    style.font_name = *font.family;
    style.explicit_family = true;
  }
  if (layout.font.points) {
    style.font_points = *layout.font.points;
    style.font_size = static_cast<int>(style.font_points * 4 / 3 + .5);
    style.explicit_size = true;
  }
  if (font.bold) style.appearance.bold = font.bold;
  if (font.italic) style.appearance.italic = font.italic;
  if (font.rgb) {
    style.appearance.foreground = font.rgb;
    style.font_theme.reset();
    style.explicit_font_color = true;
  }
  if (fill) {
    style.appearance.fill = fill;
    style.appearance.brush.reset();
    style.fill_theme.reset();
    style.has_fill = true;
  }
  const size_t original = cell.original_cell_style.value_or(cell.cell_style);
  const size_t next = InternCellStyle(original, std::move(style));
  if (cell.cell_style != next) {
    cell.original_cell_style = original;
    cell.cell_style = next;
    changed = true;
    transient_blank_.reset();
  }
  return true;
}

bool OfficeDocument::CopyScriptCellStyle(size_t sheet, CellAddress at, size_t style, size_t base_style, bool& changed) {
  changed = false;
  if (!script_revision_ || !CanFormatSheetCell(sheet) || worksheet_styles[sheet].Anchor(at) != at ||
      style >= cell_styles.size() || base_style >= cell_styles.size()) return false;
  const auto index = OpenBlankCell(sheet, at, true);
  if (!index) return false;
  auto& cell = blocks[*index];
  if (cell.cell_style == style) return true;
  if (worksheet_styles[sheet].protected_contents &&
      (cell_styles[style].locked != cell_styles[cell.cell_style].locked ||
       cell_styles[style].hidden != cell_styles[cell.cell_style].hidden)) return false;
  cell.cell_style = style;
  cell.original_cell_style = base_style;
  cell.copied_cell_style = true;
  transient_blank_.reset();
  changed = true;
  return true;
}

bool OfficeDocument::CanResizeTrack(SheetTrack track) const {
  if (track.sheet >= worksheet_styles.size() || sheet_locked.at(track.sheet)) return false;
  const auto& styles = worksheet_styles[track.sheet];
  return track.axis == SheetAxis::kRow ? track.index >= 1 && track.index <= 1048576 && styles.format_rows_allowed :
      track.index >= 0 && track.index < 16384 && styles.format_columns_allowed;
}

void OfficeDocument::SwapTrackSize(SheetTrack track, double& previous_size, bool& previous_size_overridden) {
  auto& styles = worksheet_styles[track.sheet];
  auto& sizes = track.axis == SheetAxis::kRow ? styles.resized_rows : styles.resized_columns;
  const auto it = sizes.find(track.index);
  const bool overridden = it != sizes.end();
  double current = overridden ? it->second : 0.;
  if (track.axis == SheetAxis::kRow)
    current = styles.row_geometry.SetHeight(track.index, previous_size);
  if (previous_size_overridden) sizes[track.index] = previous_size;
  else if (overridden) sizes.erase(it);
  previous_size = current;
  previous_size_overridden = overridden;
}

void OfficeDocument::SwapScriptSizes(Change& change) {
  for (auto& [track, state] : change.script_sizes)
    SwapTrackSize(track, state.first, state.second);
}

bool OfficeDocument::ResizeTrack(SheetTrack track, double size) {
  if (!CanResizeTrack(track) || !std::isfinite(size) || size <= 0 ||
      size > (track.axis == SheetAxis::kRow ? 409.5 : 255.)) return false;
  Change change{};
  change.resized_track = track;
  change.previous_size = size;
  change.previous_size_overridden = true;
  SwapTrackSize(track, change.previous_size, change.previous_size_overridden);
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

gfx::Insets OfficeDocument::SlideTextInsets(const Block& block, gfx::Size size) const {
  auto rect = slide_text_rects.find(block.shape);
  if (rect == slide_text_rects.end()) return block.slide_insets;
  auto adjustment = connector_bends.find(block.shape);
  return block.slide_insets + rect->second(size, adjustment == connector_bends.end() ? SlideAdjustments{} : adjustment->second);
}

gfx::Vector2dF OfficeDocument::SlideResizeShift(const Block& block, gfx::Size fitted) const {
  auto basis = slide_resize_bases.find(block.shape);
  if (basis == slide_resize_bases.end()) return {};
  const int dx = fitted.width() - block.bounds.width(), dy = fitted.height() - block.bounds.height();
  return {dx * basis->second.x.x() + dy * basis->second.y.x(), dx * basis->second.x.y() + dy * basis->second.y.y()};
}

gfx::PointF OfficeDocument::SlideEndpoint(const SlideConnection& connection, bool start) const {
  int shape = start ? connection.start_shape : connection.end_shape;
  gfx::Size size;
  if (auto it = fitted_slide_sizes.find(shape); it != fitted_slide_sizes.end()) size = it->second;
  if (auto it = picture_edits.find(shape); it != picture_edits.end() && picture_sizes.at(shape) != it->second.original)
    size = picture_sizes.at(shape);
  auto resolver = slide_sites.find(shape);
  auto bend = connector_bends.find(shape);
  if (resolver != slide_sites.end() && (!size.IsEmpty() || (bend != connector_bends.end() && !bend->second.empty()))) {
    auto point = resolver->second(start ? connection.start_site : connection.end_site,
                                  size,
                                  bend == connector_bends.end() ? SlideAdjustments{} : bend->second);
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

bool OfficeDocument::PictureEdit::Allows(gfx::Size size) const {
  if (!resize || size.IsEmpty() || size.width() > 100000 || size.height() > 100000) return false;
  return !lock_aspect || std::abs(int64_t(size.width()) * original.height() - int64_t(size.height()) * original.width())
                            <= std::max(original.width(), original.height()) / 2;
}

void OfficeDocument::SetPictureSize(int shape, gfx::Size size) {
  auto it = picture_edits.find(shape);
  if (it == picture_edits.end() || !it->second.Allows(size) || picture_sizes.at(shape) == size) return;
  Change change{};
  change.picture_size.emplace(shape, std::exchange(picture_sizes.at(shape), size));
  Record(std::move(change));
}

gfx::Transform OfficeDocument::PictureTransform(int shape, int padding) const {
  auto matrix = slide_transforms.at(shape);
  if (auto it = picture_edits.find(shape); it != picture_edits.end()) {
    const auto& edit = it->second;
    const auto size = picture_sizes.at(shape);
    const int dw = size.width() - edit.original.width(), dh = size.height() - edit.original.height();
    matrix.PostTranslate(dw * edit.shift_x.x() + dh * edit.shift_y.x(), dw * edit.shift_x.y() + dh * edit.shift_y.y());
    matrix.Scale(double(size.width()) / edit.original.width(), double(size.height()) / edit.original.height());
  }
  matrix.Translate(-padding, -padding);
  return matrix;
}

void OfficeDocument::SetShapeOffset(int shape, gfx::Vector2d offset) {
  auto found = shape_offsets.find(shape);
  if (found == shape_offsets.end() || found->second == offset) return;
  Change change{};
  change.shape_offset.emplace(shape, offset);
  SwapShapeOffset(change);
  Record(std::move(change));
}

void OfficeDocument::SetConnectorBend(int shape, const SlideAdjustments& adjustment) {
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

namespace {
bool HasXmlTime(std::string_view date) {
  static const base::NoDestructor<re2::RE2> suffix(
      R"(T(?:(?:[01][0-9]|2[0-3]):[0-5][0-9]:[0-5][0-9](?:\.[0-9]+)?|24:00:00(?:\.0+)?)(?:Z|[+-](?:(?:0[0-9]|1[0-3]):[0-5][0-9]|14:00))?)");
  return date.size() > 10 && date[10] == 'T' && re2::RE2::FullMatch(date.substr(10), *suffix);
}
}  // namespace

std::string WordCheckboxValue::FullDate() const {
  if (iso_date.empty()) return {};
  if (full_date.starts_with(iso_date)) return full_date;
  return iso_date + (HasXmlTime(full_date) ? full_date.substr(10) : "T00:00:00Z");
}

std::vector<float> DrawingLinePattern::ScaledIntervals(float width) const {
  if (!intervals.empty()) {
    auto scaled = intervals;
    for (auto& length : scaled) length *= width;
    return scaled;
  }
  const auto dash = preset;
  if (dash == Dash::kSolid) return {};
  bool system = dash == Dash::kSystemDot || dash == Dash::kSystemDash ||
                dash == Dash::kSystemDashDot || dash == Dash::kSystemDashDotDot;
  int count = 2;
  float length = 4;
  switch (dash) {
    case Dash::kDot: case Dash::kSystemDot: length = 1; break;
    case Dash::kLongDash: length = 8; break;
    case Dash::kLongDashDot: length = 8; count = 4; break;
    case Dash::kLongDashDotDot: length = 8; count = 6; break;
    case Dash::kDashDot: case Dash::kSystemDashDot: count = 4; break;
    case Dash::kSystemDashDotDot: count = 6; break;
    default: break;
  }
  const float gap = (system ? 1 : 3) * width;
  const std::array<float, 6> lengths = {length * width, gap, width, gap, width, gap};
  return {lengths.begin(), lengths.begin() + count};
}

std::string WordFormChoices::MappedText(const WordCheckboxValue& value) const {
  if (checkbox_control) {
    if (value.mapped_text == "0" || value.mapped_text == "1") return value.value() ? "1" : "0";
    return value.value() ? "true" : "false";
  }
  if (date_picker && !value.iso_date.empty()) {
    if (date_storage == "date") return value.iso_date;
    if (date_storage == "dateTime") {
      auto stamp = value.FullDate();
      return HasXmlTime(stamp) ? stamp : value.iso_date + "T00:00:00Z";
    }
  }
  if (value.selection < item_values.size()) return item_values[value.selection];
  return base::UTF16ToUTF8(value.text);
}

bool WordFormChoices::ReadMappedText(std::string_view raw, WordCheckboxValue& value) const {
  if (checkbox_control) {
    auto flag = base::TrimWhitespaceASCII(raw, base::TRIM_ALL);
    if (flag == "1" || flag == "true") value.checked = true;
    else if (flag == "0" || flag == "false") value.checked = false;
    else return false;
    value.mapped_text = raw;
    return true;
  }
  auto text = base::UTF8ToUTF16(raw);
  if (content_list && text_input && !dropdown && !date_picker) {
    base::ReplaceSubstringsAfterOffset(&text, 0, u"\r\n", u"\n");
    std::ranges::replace(text, u'\r', u'\n');
    if (!multiline) std::ranges::replace(text, u'\n', u' ');
  }
  size_t selection = ItemCount();
  if (date_picker) {
    const bool timestamp = raw.size() > 10 && raw[4] == '-' && raw[7] == '-' && raw[10] == 'T';
    if (timestamp) {
      if (!HasXmlTime(raw)) return false;
      text = base::UTF8ToUTF16(raw.substr(0, 10));
    }
    auto display = FormatInput(text, &value.iso_date);
    if (!display) return false;
    if (timestamp) value.full_date = raw;
    else value.full_date = value.FullDate();
    text = std::move(*display);
  } else {
    auto it = std::ranges::find(item_values, raw);
    if (it != item_values.end()) {
      selection = it - item_values.begin();
      text = labels[selection];
    }
  }
  if (value.text != text) std::ranges::fill(value.run_ends, text.size());
  value.text = std::move(text);
  value.selection = selection;
  value.mapped_text = raw;
  return true;
}

bool OfficeDocument::SetCheckbox(size_t id, WordCheckboxValue value, size_t common_prefix_limit) {
  if (id >= checkboxes.size() || opening_viewport) return false;
  auto& field = checkboxes[id];
  if (field.choices && field.choices->date_picker) {
    value.full_date = field.current.full_date;
    value.full_date = value.FullDate();
  }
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
  if (field.choices && field.choices->temporary && value.text != field.current.text) value.unwrapped = true;
  if (field.choices && field.choices->mapping_group != SIZE_MAX && !field.current.unwrapped) {
    value.mapped_text = field.choices->MappedText(value);
    for (size_t peer : mapped_forms.at(field.choices->mapping_group)) {
      if (peer == id) continue;
      const auto& other = checkboxes[peer];
      auto next = other.current;
      if (next.mapped_text == value.mapped_text) continue;
      if (next.unwrapped) next.mapped_text = value.mapped_text;
      else if (!other.choices->ReadMappedText(value.mapped_text, next) || !other.Allows(next, filling_forms, true)) return false;
      change.form_changes.emplace_back(peer, std::move(next));
    }
  }
  // Keep the initiating field first so undo can restore keyboard focus.
  change.form_changes.insert(change.form_changes.begin(), {id, std::move(value)});
  for (auto& [field_id, next] : change.form_changes) std::swap(checkboxes[field_id].current, next);
  Record(std::move(change));
  return true;
}

std::optional<size_t> OfficeDocument::CheckboxHistory(bool redo) const {
  if (redo ? !can_redo() : !can_undo()) return {};
  const auto& fields = history_[redo ? position_ : position_ - 1].form_changes;
  return fields.empty() ? std::nullopt : std::optional(fields.front().first);
}

double CellStyle::StackedHeight(std::u16string_view text, double default_points, double row_minimum) const {
  base::i18n::BreakIterator chars(text, base::i18n::BreakIterator::BREAK_CHARACTER);
  if (!chars.Init()) return row_minimum;
  const double line = std::max(row_minimum, 1.25 * (font_points > 0 ? font_points : default_points));
  double height = 0;
  bool previous_break = true;
  while (height < 409.5 && chars.Advance()) {
    const bool line_break = text[chars.prev()] == u'\r' || text[chars.prev()] == u'\n';
    if (!line_break || previous_break) height += line;
    previous_break = line_break;
  }
  if (previous_break) height += line;
  return std::min(409.5, height);
}

void OfficeDocument::FitCellTrack(const Block& cell, Change& change) {
  if (!cell_styles[cell.cell_style].stacked_text) {
    GrowBestFitColumn(cell, change);
    return;
  }
  auto& styles = worksheet_styles[cell.section];
  auto fit = styles.stacked_rows.find(cell.row);
  const SheetTrack track{cell.section, SheetAxis::kRow, cell.row};
  if (fit == styles.stacked_rows.end() || styles.resized_rows.contains(cell.row) ||
      change.previous_auto_sizes.contains(track) || !CanResizeTrack(track)) return;
  double height = fit->second.minimum;
  VisitStoredSheetCells(cell.section, {{cell.row, 0}, {cell.row, 16383}}, [&](const Block& entry) {
    if (entry.merge_covered || entry.grid_span > 1 || entry.merge_end_row > entry.row) return true;
    const auto& style = cell_styles[entry.cell_style];
    if (style.stacked_text) {
      const auto value = CellDisplay(entry, nullptr, CalculatedValue(entry));
      height = std::max(height, style.StackedHeight(value, normal_font_points, fit->second.minimum));
    } else if (style.wrap_text || entry.reading_style) {
      height = std::max(height, fit->second.original);
    }
    return height < 409.5;
  });
  const double previous = styles.row_geometry.SetHeight(cell.row, height);
  if (height != previous) change.previous_auto_sizes.emplace(track, previous);
}

int OfficeDocument::SheetDigitWidth() const {
  const int normal = std::max(1, base::ClampRound(normal_font_points * 4 / 3));
  gfx::FontList font({normal_font}, gfx::Font::NORMAL, normal, gfx::Font::Weight::NORMAL);
  int digit = 1;
  for (char16_t ch : std::u16string_view(u"0123456789"))
    digit = std::max(digit, gfx::GetStringWidth(std::u16string_view(&ch, 1), font));
  return digit;
}

gfx::FontList OfficeDocument::SheetCellFont(size_t id) const {
  const auto& style = cell_styles.at(id);
  const int normal = std::max(1, base::ClampRound(normal_font_points * 4 / 3));
  return gfx::FontList({style.font_name.empty() ? normal_font : style.font_name},
      style.appearance.italic.value_or(false) ? gfx::Font::ITALIC : gfx::Font::NORMAL,
      style.font_size ? style.font_size : normal,
      style.appearance.bold.value_or(false) ? gfx::Font::Weight::BOLD : gfx::Font::Weight::NORMAL);
}

double OfficeDocument::ColumnWidthForText(std::u16string_view text, const gfx::FontList& font, int digit) {
  int pixels = 0;
  for (;;) {
    const size_t end = text.find_first_of(u"\r\n");
    pixels = std::max(pixels, gfx::GetStringWidth(text.substr(0, end), font));
    if (end == text.npos) break;
    text.remove_prefix(end + 1);
  }
  return std::ceil((pixels + 5.) * 256 / digit) / 256;
}

bool OfficeDocument::AutoFitRows(size_t sheet, CellRange range, double maximum,
                                 base::FunctionRef<std::u16string(const Block&)> display,
                                 std::map<SheetTrack, double>& sizes) const {
  if (opening_viewport || !range.IsValid() || !std::isfinite(maximum) || maximum <= 0 || maximum > 409.5 ||
      !CanResizeTrack({sheet, SheetAxis::kRow, range.first.row})) return false;
  const auto& styles = worksheet_styles.at(sheet);
  const int digit = SheetDigitWidth();
  std::map<size_t, gfx::FontList> fonts;
  std::map<int, double> heights;
  if (!VisitStoredSheetCells(sheet, range, [&](const Block& cell) {
        const CellAddress at{cell.row, cell.column};
        if (styles.Hidden(at) || styles.filtered_rows.contains(cell.row) || styles.MergeAt(at)) return true;
        const auto text = display(cell);
        if (text.empty()) return true;
        auto& tallest = heights[cell.row];
        if (tallest >= maximum) return true;
        auto font = fonts.find(cell.cell_style);
        if (font == fonts.end()) font = fonts.emplace(cell.cell_style, SheetCellFont(cell.cell_style)).first;
        const auto& style = cell_styles.at(cell.cell_style);
        const int line = std::max(1, font->second.GetHeight());
        double points;
        if (style.stacked_text) {
          points = style.StackedHeight(text, normal_font_points, line * .75);
        } else {
          const auto column = styles.column_widths.lower_bound(cell.column);
          double width = column != styles.column_widths.end() && column->second.first <= cell.column ?
              column->second.second : styles.default_column_width.value_or(styles.base_column_width + 5. / digit);
          if (auto it = styles.auto_widths.find(cell.column); it != styles.auto_widths.end()) width = it->second;
          if (auto it = styles.resized_columns.find(cell.column); it != styles.resized_columns.end()) width = it->second;
          if (auto it = sizes.find({sheet, SheetAxis::kColumn, cell.column}); it != sizes.end()) width = it->second;
          const auto table = styles.TableStyleAt(at);
          const bool wrap = style.explicit_wrap ? style.wrap_text : table.wrap.value_or(style.wrap_text);
          const bool indent = style.horizontal == "left" || style.horizontal == "right" || style.horizontal == "distributed";
          const int inset = indent ? base::ClampRound(style.indent * 3 * gfx::GetStringWidthF(u" ", font->second)) : 0;
          const int pixels = std::max(1, static_cast<int>((256 * width + 128 / digit) * digit / 256) - 5 - inset);
          std::u16string_view rest(text);
          size_t count = 0;
          for (;;) {
            const auto end = rest.find_first_of(u"\r\n");
            std::vector<std::u16string> lines;
            if (wrap && end != 0)
              gfx::ElideRectangleText(rest.substr(0, end), font->second, pixels, 550 + line, gfx::WRAP_LONG_WORDS, &lines);
            count += std::max<size_t>(1, lines.size());
            if (end == rest.npos || count * line * .75 >= maximum) break;
            rest.remove_prefix(end + (rest.substr(end).starts_with(u"\r\n") ? 2 : 1));
          }
          points = (count * line + 2) * .75;
        }
        tallest = std::max(tallest, std::min(maximum, points));
        return true;
      })) return false;
  for (const auto& [row, height] : heights) sizes[{sheet, SheetAxis::kRow, row}] = height;
  return true;
}

bool OfficeDocument::AutoFitColumns(size_t sheet, CellRange range, double maximum,
                                    base::FunctionRef<std::u16string(const Block&)> display,
                                    std::map<SheetTrack, double>& sizes) const {
  if (opening_viewport || !range.IsValid() || !std::isfinite(maximum) || maximum <= 0 || maximum > 255 ||
      !CanResizeTrack({sheet, SheetAxis::kColumn, range.first.column})) return false;
  const auto& styles = worksheet_styles.at(sheet);
  const int digit = SheetDigitWidth();
  std::map<size_t, gfx::FontList> fonts;
  std::map<int, double> widths;
  if (!VisitStoredSheetCells(sheet, range, [&](const Block& cell) {
        const CellAddress at{cell.row, cell.column};
        if (styles.Hidden(at) || styles.MergeAt(at)) return true;
        auto width = widths.find(cell.column);
        if (width != widths.end() && width->second >= maximum) return true;
        const auto text = display(cell);
        if (text.empty()) return true;
        auto font = fonts.find(cell.cell_style);
        if (font == fonts.end()) font = fonts.emplace(cell.cell_style, SheetCellFont(cell.cell_style)).first;
        auto& widest = widths[cell.column];
        widest = std::max(widest, std::min(maximum, ColumnWidthForText(text, font->second, digit)));
        return true;
      })) return false;
  for (const auto& [column, width] : widths) sizes[{sheet, SheetAxis::kColumn, column}] = width;
  return true;
}

void OfficeDocument::GrowBestFitColumn(const Block& cell, Change& change) {
  auto& styles = worksheet_styles[cell.section];
  const SheetTrack track{cell.section, SheetAxis::kColumn, cell.column};
  if (!styles.IsBestFit(cell.column) || !CanResizeTrack(track) || cell.grid_span > 1 ||
      !CellNumber(cell) || styles.Hidden({cell.row, cell.column})) return;
  const int digit = SheetDigitWidth();
  const double required = std::min(255., ColumnWidthForText(CellDisplay(cell), SheetCellFont(cell.cell_style), digit));
  auto range = styles.column_widths.lower_bound(cell.column);
  const auto original = range != styles.column_widths.end() && range->second.first <= cell.column ?
      range->second.second : styles.default_column_width.value_or(styles.base_column_width + 5. / digit);
  auto it = styles.auto_widths.find(cell.column);
  const double previous = it == styles.auto_widths.end() ? 0 : it->second;
  if (required <= std::max(original, previous)) return;
  change.previous_auto_sizes.try_emplace(track, previous);
  styles.auto_widths[cell.column] = required;
}

void OfficeDocument::SwapAutoSizes(Change& change) {
  for (auto& [track, previous] : change.previous_auto_sizes) {
    if (track.axis == SheetAxis::kRow) {
      previous = worksheet_styles[track.sheet].row_geometry.SetHeight(track.index, previous);
      continue;
    }
    auto& widths = worksheet_styles[track.sheet].auto_widths;
    double current = widths.contains(track.index) ? widths.at(track.index) : 0;
    if (previous) widths[track.index] = previous;
    else widths.erase(track.index);
    previous = current;
  }
}

void OfficeDocument::RecalculateAfterEdit(uint64_t previous_revision) {
  if (force_full_calculation && !manual_calculation && previous_revision != CellValueRevision())
    RecalculateWorkbook(true, false);
}

void OfficeDocument::Record(Change change) {
  const auto previous_revision = CellValueRevision();
  if (format == "xlsx" && !change.resized_track && change.script_sizes.empty() && change.added_worksheets.empty() && change.script_cells.empty()) {
    const auto& cell = blocks.at(change.after.block);
    if (change.previous != change.next) FitCellTrack(cell, change);
    change.sheet_cell.emplace(cell.section, CellAddress{cell.row, cell.column});
    if (lookup_candidates_) lookup_candidates_->insert(*change.sheet_cell);
    if (transient_blank_ == change.sheet_cell) transient_blank_.reset();
  }
  change.revision = ++next_revision_;
  change.cell_value_revision = (change.resized_track || (!change.script_sizes.empty() && change.script_cells.empty() && change.added_worksheets.empty())) ? CellValueRevision() : change.revision;
  history_.erase(history_.begin() + position_, history_.end());
  history_.push_back(std::move(change));
  ++position_;
  RecalculateAfterEdit(previous_revision);
}

std::optional<Cursor> OfficeDocument::Undo() {
  if (!can_undo())
    return {};
  absl::Cleanup recalculate = [this, before = CellValueRevision()] { RecalculateAfterEdit(before); };
  auto& edit = history_[--position_];
  if (edit.sheet_cell && lookup_candidates_) lookup_candidates_->insert(*edit.sheet_cell);
  if (!edit.added_worksheets.empty()) lookup_candidates_.reset();
  SwapScriptSizes(edit);
  SwapAutoSizes(edit);
  if (edit.shape_offset) {
    SwapShapeOffset(edit);
    return {};
  }
  if (edit.picture_size) {
    std::swap(picture_sizes.at(edit.picture_size->first), edit.picture_size->second);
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
  if (!edit.form_changes.empty()) {
    for (auto& [id, value] : edit.form_changes) std::swap(checkboxes[id].current, value);
    return {};
  }
  if (!edit.added_worksheets.empty()) {
    if (!edit.script_cells.empty()) SwapSheetCells(edit.script_cells);
    const size_t first_sheet = sections.size() - edit.added_worksheets.size();
    const size_t first = CellPosition(first_sheet, {1, 0});
    edit.new_paragraphs.assign(std::make_move_iterator(blocks.begin() + first), std::make_move_iterator(blocks.end()));
    blocks.resize(first);
    if (transient_blank_ && transient_blank_->first >= first_sheet) transient_blank_.reset();
    conditional_syntax_.clear();
    conditional_expressions_.Clear();
    formula_syntax_.Clear();
    parsed_formulas_.Clear();
    for (const auto& name : edit.added_worksheets) {
      const auto key = base::i18n::FoldCase(name);
      sheet_by_name.erase(key);
      workbook_tab_numbers.erase(key);
      section_tab_numbers.pop_back();
      sections.pop_back();
      visible_sheets.pop_back();
      worksheet_styles.pop_back();
      reserved_cells.pop_back();
      sheet_locked.pop_back();
      --added_worksheets_;
    }
    return {};
  }
  if (edit.sheet_cell)
    edit.before.block = edit.after.block = edit.first_block = CellPosition(edit.sheet_cell->first, edit.sheet_cell->second);
  if (edit.previous_cell_style) {
    std::swap(blocks[edit.before.block].cell_style, *edit.previous_cell_style);
    if (edit.previous == edit.next) return edit.before;
  }
  if (edit.resized_track) {
    SwapTrackSize(*edit.resized_track, edit.previous_size, edit.previous_size_overridden);
    return {};
  }
  if (!edit.script_cells.empty()) {
    SwapSheetCells(edit.script_cells);
  } else if (!edit.script_sizes.empty()) {
    return {};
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
  absl::Cleanup recalculate = [this, before = CellValueRevision()] { RecalculateAfterEdit(before); };
  auto& edit = history_[position_++];
  if (edit.sheet_cell && lookup_candidates_) lookup_candidates_->insert(*edit.sheet_cell);
  for (const auto& name : edit.added_worksheets) AppendWorksheet(name);
  SwapAutoSizes(edit);
  SwapScriptSizes(edit);
  if (edit.shape_offset) {
    SwapShapeOffset(edit);
    return {};
  }
  if (edit.picture_size) {
    std::swap(picture_sizes.at(edit.picture_size->first), edit.picture_size->second);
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
  if (!edit.form_changes.empty()) {
    for (auto& [id, value] : edit.form_changes) std::swap(checkboxes[id].current, value);
    return {};
  }
  if (!edit.added_worksheets.empty()) {
    blocks.insert(blocks.end(), std::make_move_iterator(edit.new_paragraphs.begin()),
                  std::make_move_iterator(edit.new_paragraphs.end()));
    edit.new_paragraphs.clear();
    if (!edit.script_cells.empty()) SwapSheetCells(edit.script_cells);
    return {};
  }
  if (edit.sheet_cell)
    edit.before.block = edit.after.block = edit.first_block = CellPosition(edit.sheet_cell->first, edit.sheet_cell->second);
  if (transient_blank_ && transient_blank_ == edit.sheet_cell) transient_blank_.reset();
  if (edit.previous_cell_style) {
    std::swap(blocks[edit.before.block].cell_style, *edit.previous_cell_style);
    if (edit.previous == edit.next) return edit.before;
  }
  if (edit.resized_track) {
    SwapTrackSize(*edit.resized_track, edit.previous_size, edit.previous_size_overridden);
    return {};
  }
  if (!edit.script_cells.empty()) {
    SwapSheetCells(edit.script_cells);
  } else if (!edit.script_sizes.empty()) {
    return {};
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

DocumentEdits DocumentEdits::ReviewRevision(const WordRevisionDecision& decision) {
  DocumentEdits action;
  action.review_id = decision.id;
  action.review_kind = decision.kind;
  switch (decision.kind) {
    case WordRevision::kSectionFormat: action.accept_section_formatting = decision.accept; break;
    case WordRevision::kCellMerge: action.accept_cell_merge = decision.accept; break;
    case WordRevision::kInsertCell:
    case WordRevision::kInsertRow:
    case WordRevision::kInsert: action.accept_insertions = decision.accept; break;
    case WordRevision::kDeleteCell:
    case WordRevision::kDeleteRow:
    case WordRevision::kDelete: action.accept_deletions = decision.accept; break;
    case WordRevision::kRunFormat: action.accept_run_formatting = decision.accept; break;
    case WordRevision::kParagraphFormat: action.accept_paragraph_formatting = decision.accept; break;
  }
  return action;
}

DocumentEdits OfficeDocument::Changes(const std::map<size_t, Block>* slide_text) const {
  DocumentEdits changes;
  changes.previous_word_revision = word_revision;
  changes.range_grants = range_grants;
  for (const auto& [shape, offset] : shape_offsets)
    if (!offset.IsZero()) changes.shape_offsets.emplace(shape, offset);
  for (const auto& [shape, size] : picture_sizes)
    if (size != picture_edits.at(shape).original) changes.picture_sizes.emplace(shape, size);
  for (const auto& [shape, bend] : connector_bends)
    if (!bend.empty()) changes.connector_bends.emplace(shape, bend);
  for (const auto& [shape, rgb] : shape_fills)
    if (rgb) changes.shape_fills.emplace(shape, *rgb);
  changes.refresh_bound_controls = refresh_bound_controls;
  changes.added_worksheets.assign(sections.end() - added_worksheets_, sections.end());
  for (size_t i = 0; i < checkboxes.size(); ++i)
    if (checkboxes[i].current != checkboxes[i].original) changes.checkboxes.emplace(i, checkboxes[i].current);
  changes.enable_even_headers = even_headers && !original_even_headers;
  changes.new_stories = new_stories_;
  for (size_t sheet = 0; sheet < worksheet_styles.size(); ++sheet) {
    const auto& styles = worksheet_styles[sheet];
    if ((styles.selection_changed || styles.zoom_edited) && !sheet_locked[sheet] && !opening_viewport)
      changes.sheet_selections.try_emplace(sheet, styles.active_cell, styles.split_pane, styles.leading_origin,
          styles.pane_origin, styles.zoom_edited ? std::optional(styles.zoom_percent) : std::nullopt,
          styles.selection_changed, styles.selected_ranges, styles.panes);
    for (auto [row, height] : worksheet_styles[sheet].resized_rows)
      changes.track_sizes.emplace(SheetTrack{sheet, SheetAxis::kRow, row}, height);
    for (const auto& [row, fit] : styles.stacked_rows) {
      const double height = styles.row_geometry.Height(row);
      if (styles.resized_rows.contains(row) || height == fit.original) continue;
      const SheetTrack track{sheet, SheetAxis::kRow, row};
      changes.track_sizes.emplace(track, height);
      changes.automatic_track_sizes.insert(track);
    }
    for (auto [column, width] : worksheet_styles[sheet].auto_widths) {
      if (worksheet_styles[sheet].resized_columns.contains(column)) continue;
      SheetTrack track{sheet, SheetAxis::kColumn, column};
      changes.track_sizes.emplace(track, width);
      changes.automatic_track_sizes.insert(track);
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
    if (first.original_cell_style && (first.copied_cell_style || first.cell_style != *first.original_cell_style)) {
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
    auto script_runs = [&](size_t index) -> const std::vector<Run>& {
      if (slide_text) {
        auto it = slide_text->find(index);
        if (it != slide_text->end()) return it->second.runs;
      }
      return blocks[index].runs;
    };
    if (!split && !first.cell_mark_format && !first.edited_cell_fill && !first.edited_cell_alignment && first.paragraph_patch.empty() && first.alignment == first.original_alignment && script_runs(i) == first.original) continue;
    if (format == "xlsx" && first.source_index >= kMaxDocumentBlocks && first.Text().empty() && first.runs.front().input_type != CellInputType::kText &&
        !worksheet_styles[first.section].scalars->contains({first.row, first.column})) continue;
    auto& edit = edits[first.source_index];
    edit.cell_fill = first.edited_cell_fill;
    edit.cell_alignment = first.edited_cell_alignment;
    if (format == "xlsx" && first.source_index >= kMaxDocumentBlocks)
      edit.new_cell.emplace(first.section, CellAddress{first.row, first.column});
    edit.runs = script_runs(i);
    auto append_properties = [&](const Block& paragraph) {
      if (format == "docx" || format == "pptx")
        edit.paragraphs.push_back({paragraph.alignment == paragraph.original_alignment ? "" : paragraph.alignment,
                                   paragraph.paragraph_patch, paragraph.bidi, paragraph.cell_mark_format});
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
      const auto& runs = script_runs(i);
      edit.runs.insert(edit.runs.end(), runs.begin(), runs.end());
      append_properties(right);
      previous = &right;
    }
  }
  if (format == "xlsx" && (!edits.empty() || !held_calculations_.empty() || calculation_generation_ != saved_calculation_generation_)) {
    RefreshLookupArrays();
    RefreshStoredFormulaCaches(edits);
    changes.lookup_arrays = lookup_arrays_;
  }
  changes.save_completed_calculation = format == "xlsx" && sequence_ranges_.empty() && fully_calculated_revision_ == CellValueRevision() &&
      (calculation_flags_changed_ || !edits.empty() || !changes.lookup_arrays.empty());
  return changes;
}

bool OfficeDocument::HasUnsavedSheetSelection() const {
  if (opening_viewport) return false;
  for (size_t sheet = 0; sheet < worksheet_styles.size(); ++sheet) {
    const auto& styles = worksheet_styles[sheet];
    if (!sheet_locked[sheet] && styles.saved_zoom_percent != styles.zoom_percent) return true;
    if (sheet_locked[sheet] || !styles.selection_changed) continue;
    if (styles.saved_panes != styles.panes || styles.saved_active_cell != styles.active_cell || styles.saved_split_pane != styles.split_pane) return true;
    // An omitted sqref and an explicit singleton both select the active cell.
    auto ranges = [&](base::span<const CellRange> value) -> base::span<const CellRange> {
      if (value.size() == 1 && value.front() == CellRange{styles.active_cell, styles.active_cell}) return {};
      return value;
    };
    if (ranges(styles.saved_ranges) != ranges(styles.selected_ranges)) return true;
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
