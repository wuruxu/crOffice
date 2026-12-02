#include "crOffice/office_document.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "third_party/icu/source/common/unicode/uloc.h"
#include "third_party/icu/source/i18n/unicode/udat.h"
#include "third_party/icu/source/i18n/unicode/unum.h"

namespace croffice {
namespace {

std::string_view Builtin(int id) {
  switch (id) {
    case 1: return "0";
    case 2: return "0.00";
    case 3: return "#,##0";
    case 4: return "#,##0.00";
    case 9: return "0%";
    case 10: return "0.00%";
    case 11: return "0.00E+00";
    case 12: return "# ?/?";
    case 13: return "# ??/??";
    case 14: return "m/d/yy";
    case 15: return "d-mmm-yy";
    case 16: return "d-mmm";
    case 17: return "mmm-yy";
    case 18: return "h:mm AM/PM";
    case 19: return "h:mm:ss AM/PM";
    case 20: return "h:mm";
    case 21: return "h:mm:ss";
    case 22: return "m/d/yy h:mm";
    case 37: return "#,##0 ;(#,##0)";
    case 38: return "#,##0 ;[Red](#,##0)";
    case 39: return "#,##0.00;(#,##0.00)";
    case 40: return "#,##0.00;[Red](#,##0.00)";
    case 45: return "mm:ss";
    case 46: return "[h]:mm:ss";
    case 47: return "mm:ss.0";
    default: return {};
  }
}

std::u16string TimeDecimalSeparator(const char* locale) {
  UErrorCode status = U_ZERO_ERROR;
  auto* format = unum_open(UNUM_DECIMAL, nullptr, 0, locale, nullptr, &status);
  UChar symbol[8];
  int length = U_SUCCESS(status) ? unum_getSymbol(format, UNUM_DECIMAL_SEPARATOR_SYMBOL, symbol, 8, &status) : 0;
  unum_close(format);
  return U_SUCCESS(status) && length > 0 && length < 8 ? std::u16string(symbol, length) : u".";
}

// Translate supported Excel date fields into ICU pattern letters.
std::string DatePattern(std::string_view code, bool leap_day, int& fractional_digits, const char* locale) {
  std::string pattern;
  bool has_field = false;
  const std::string lower = base::ToLowerASCII(code);
  const bool am_pm = lower.contains("am/pm");
  char previous = 0;
  for (size_t i = 0; i < lower.size();) {
    if (lower.compare(i, 5, "am/pm") == 0) {
      pattern += 'a';
      i += 5;
      continue;
    }
    char c = lower[i++];
    if (c == '"' || c == '\\') {
      size_t end = c == '"' ? lower.find('"', i) : std::min(i + 1, lower.size());
      if (end == lower.npos || end == i) return {};
      pattern += '\'';
      for (; i < end; ++i) {
        if (code[i] == '\'') pattern += '\'';
        pattern += code[i];
      }
      pattern += '\'';
      if (c == '"') ++i;
      continue;
    }
    if (c == '.' && i >= 2 && lower[i - 2] == 's' && i < lower.size() && lower[i] == '0') {
      size_t start = i;
      while (i < lower.size() && lower[i] == '0') ++i;
      if (i - start > 3) return {};
      fractional_digits = static_cast<int>(i - start);
      pattern += base::UTF16ToUTF8(TimeDecimalSeparator(locale));
      pattern.append(fractional_digits, 'S');
      continue;
    }
    if (std::string_view("ymdhs").find(c) == code.npos) {
      if (std::string_view(" /-:.,").find(c) == code.npos) return {};
      pattern += c;
      continue;
    }
    has_field = true;
    size_t start = i - 1;
    while (i < lower.size() && lower[i] == c) ++i;
    size_t count = i - start;
    if (count > 5) return {};
    char field = c;
    if (c == 'm' && previous != 'h' && !lower.substr(i).starts_with(":s") && !lower.substr(i).starts_with('s')) field = 'M';
    if (c == 'h' && !am_pm) field = 'H';
    if (c == 'd' && count >= 3) field = 'E';
    if (leap_day && c == 'd' && count <= 2) pattern += "'29'";
    else pattern.append(count, field);
    previous = c;
  }
  return has_field ? pattern : std::string();
}

// A semicolon inside a quoted or escaped literal belongs to its section.
std::vector<std::string_view> Sections(std::string_view code) {
  std::vector<std::string_view> parts;
  bool quoted = false;
  size_t start = 0;
  for (size_t i = 0; i < code.size(); ++i) {
    if (!quoted && code[i] == '\\') { if (++i == code.size()) return {}; }
    else if (code[i] == '"') quoted = !quoted;
    else if (!quoted && code[i] == ';') {
      parts.push_back(code.substr(start, i - start));
      if (parts.size() == 4) return {};
      start = i + 1;
    }
  }
  if (quoted) return {};
  parts.push_back(code.substr(start));
  return parts;
}

std::optional<std::u16string> TextSection(std::string_view code, std::u16string_view value) {
  auto pattern = base::UTF8ToUTF16(code);
  bool quoted = false;
  std::u16string out;
  for (size_t i = 0; i < pattern.size(); ++i) {
    char16_t ch = pattern[i];
    if (ch == u'"') quoted = !quoted;
    else if (quoted || ch == u' ') out += ch;
    else if (ch == u'@') {
      if (out.size() + value.size() > std::max<size_t>(32767, value.size() + 256)) return {};
      out += value;
    }
    else if (ch == u'\\' && i + 1 < pattern.size()) out += pattern[++i];
    else return {};
  }
  return out;
}

std::optional<std::u16string> Elapsed(double days, std::string_view pattern, double* rounded, const char* locale) {
  auto code = base::ToLowerASCII(pattern);
  if (days < 0 || days >= 3000000) return {};
  int unit;
  if (code.starts_with("[h]")) unit = 3600;
  else if (code.starts_with("[m]")) unit = 60;
  else if (code.starts_with("[s]")) unit = 1;
  else return {};
  std::string_view rest(code);
  rest.remove_prefix(3);
  const bool minutes = rest.starts_with(":mm") && unit == 3600;
  if (minutes) rest.remove_prefix(3);
  const bool seconds = rest.starts_with(":ss") && (minutes || unit == 60);
  if (seconds) rest.remove_prefix(3);
  int scale = 1;
  if (!rest.empty()) {
    if ((!seconds && unit != 1) || !rest.starts_with('.') || rest.size() < 2 || rest.size() > 4) return {};
    for (char digit : rest.substr(1)) {
      if (digit != '0') return {};
      scale *= 10;
    }
  }
  const int precision = seconds ? 1 : minutes ? 60 : unit;
  const int units_per_day = (86400 / precision) * scale;
  const int64_t units = std::llround(days * units_per_day);
  const int64_t ticks = units * precision / scale;
  if (rounded) *rounded = double(units) / units_per_day;
  auto out = base::NumberToString16(ticks / unit);
  auto component = [&](int n) {
    out += u':';
    out += static_cast<char16_t>(u'0' + n / 10);
    out += static_cast<char16_t>(u'0' + n % 10);
  };
  if (minutes) component((ticks / 60) % 60);
  if (seconds) component(ticks % 60);
  if (scale > 1) {
    out += TimeDecimalSeparator(locale);
    out += base::NumberToString16(scale + units % scale).substr(1);
  }
  return out;
}

// Quote Excel literals for ICU's decimal pattern syntax. Reject other Excel
// directives here so the date parser or the raw-value fallback can handle them.
std::optional<std::u16string> DecimalPattern(std::string_view code) {
  std::string pattern;
  bool digits = false;
  for (size_t i = 0; i < code.size();) {
    char c = code[i++];
    if (c == '"' || c == '\\') {
      size_t end = c == '"' ? code.find('"', i) : i + 1;
      if (end == code.npos || end > code.size()) return {};
      if (end != i) {
        pattern += '\'';
        for (; i < end; ++i) {
          if (code[i] == '\'') pattern += '\'';
          pattern += code[i];
        }
        pattern += '\'';
      }
      if (c == '"') ++i;
    } else {
      if (std::string_view("#0,.% +-()$Ee").find(c) == code.npos &&
          static_cast<unsigned char>(c) < 128) return {};
      digits |= c == '#' || c == '0';
      pattern += c;
    }
  }
  return digits ? std::optional(base::UTF8ToUTF16(pattern)) : std::nullopt;
}

struct NumberSection {
  std::string_view pattern;
  std::string_view comparison;
  double threshold = 0;
  std::optional<uint32_t> color;

  std::string locale;
  const char* Locale() const { return locale.empty() ? nullptr : locale.c_str(); }

  bool Matches(double value) const {
    if (comparison == "<") return value < threshold;
    if (comparison == ">") return value > threshold;
    if (comparison == "<=") return value <= threshold;
    if (comparison == ">=") return value >= threshold;
    if (comparison == "<>") return value != threshold;
    return value == threshold;
  }
};

NumberSection ReadSection(std::string_view code) {
  NumberSection section{code, {}, 0, {}};
  while (section.pattern.starts_with('[')) {
    auto end = section.pattern.find(']');
    if (end == code.npos) break;
    auto tag = section.pattern.substr(1, end - 1);
    if (tag.starts_with("$-")) {
      auto id = tag.substr(2);
      char name[ULOC_FULLNAME_CAPACITY];
      UErrorCode status = U_ZERO_ERROR;
      uint32_t lcid;
      int32_t length;
      const bool language = id.size() == 2 && base::IsAsciiAlpha(id[0]) && base::IsAsciiAlpha(id[1]);
      if (!language && base::HexStringToUInt(id, &lcid)) {
        length = uloc_getLocaleForLCID(lcid, name, sizeof(name), &status);
      } else {
        int32_t consumed = 0;
        length = uloc_forLanguageTag(std::string(id).c_str(), name, sizeof(name), &consumed, &status);
        if (static_cast<size_t>(consumed) != id.size()) break;
      }
      if (U_FAILURE(status) || length <= 0 || length >= static_cast<int>(sizeof(name))) break;
      section.locale.assign(name, length);
    } else if (tag.starts_with('<') || tag.starts_with('>') || tag.starts_with('=')) {
      size_t length = tag.starts_with("<=") || tag.starts_with(">=") || tag.starts_with("<>") ? 2 : 1;
      auto number = ParseSheetNumber(tag.substr(length));
      if (!number || !section.comparison.empty()) break;
      section.comparison = tag.substr(0, length);
      section.threshold = *number;
    } else {
      constexpr std::pair<std::string_view, uint32_t> colors[] = {
        {"black", 0}, {"white", 0xffffff}, {"red", 0xff0000}, {"blue", 0xff},
        {"green", 0x00ff00}, {"magenta", 0xff00ff}, {"cyan", 0xffff}, {"yellow", 0xffff00}};
      auto it = std::ranges::find(colors, base::ToLowerASCII(tag), [](const auto& item) { return item.first; });
      if (it != std::end(colors)) section.color = it->second;
      else {
        int palette;
        const auto lower = base::ToLowerASCII(tag);
        if (!lower.starts_with("color") || !base::StringToInt(std::string_view(lower).substr(5), &palette) ||
            palette < 1 || palette > 56) break;
      }
    }
    section.pattern.remove_prefix(end + 1);
  }
  return section;
}

std::optional<NumberSection> NumericSection(const std::vector<std::string_view>& parts, double& display) {
  const size_t count = std::min<size_t>(3, parts.size());
  std::array<NumberSection, 3> formats{};
  bool conditional = false;
  for (size_t i = 0; i < count; ++i) {
    formats[i] = ReadSection(parts[i]);
    conditional |= !formats[i].comparison.empty();
  }
  size_t selected = 0;
  if (conditional) {
    for (; selected < count; ++selected) {
      const auto& section = formats[selected];
      if (!section.comparison.empty()) {
        if (section.Matches(display)) break;
      } else if (selected || display >= 0) break;
    }
    if (selected == count) return {};
  } else if (display < 0 && count >= 2) {
    selected = 1;
    display = -display;
  } else if (display == 0 && count == 3) selected = 2;
  return formats[selected];
}

// Consecutive continued-fraction convergents bound the best approximation
// representable with the requested number of denominator digits.
std::pair<int, int> NearestFraction(double value, int limit) {
  int n0 = 1, d0 = 0, n1 = 0, d1 = 1;
  double remainder = value;
  while (remainder > 0) {
    const auto per_level = 1 / remainder;
    const int capacity = (limit - d0) / d1;
    if (per_level >= capacity + 1.) {
      const int n = n0 + capacity * n1, d = d0 + capacity * d1;
      if (std::abs(value - double(n) / d) < std::abs(value - double(n1) / d1)) return {n, d};
      break;
    }
    const int step = static_cast<int>(per_level);
    const int n = n0 + step * n1, d = d0 + step * d1;
    n0 = n1; d0 = d1; n1 = n; d1 = d;
    remainder = per_level - step;
  }
  return {n1, d1};
}

std::optional<std::u16string> Fraction(double number, std::string_view code, double* rounded) {
  size_t first = 0;
  bool quoted = false;
  for (; first < code.size(); ++first) {
    if (code[first] == '"') quoted = !quoted;
    else if (!quoted && code[first] == '\\' && first + 1 < code.size()) ++first;
    else if (!quoted && (code[first] == '#' || code[first] == '?')) break;
  }
  if (first == code.size()) return {};
  auto prefix = TextSection(code.substr(0, first), {});
  if (!prefix) return {};
  code.remove_prefix(first);
  const bool mixed = code.starts_with("# ");
  if (mixed) code.remove_prefix(2);
  const auto slash = code.find('/');
  if (slash == code.npos || slash == 0) return {};
  const auto before = code.substr(0, slash);
  auto after = code.substr(slash + 1);
  const auto end = after.find_first_not_of("?0123456789");
  std::u16string suffix;
  if (end != after.npos) {
    auto literal = TextSection(after.substr(end), {});
    if (!literal) return {};
    suffix = std::move(*literal);
    after = after.substr(0, end);
  }
  if (before.find_first_not_of('?') != before.npos || after.empty() || after.size() > 8 ||
      !std::isfinite(number) || std::abs(number) >= 0x1p53) return {};
  auto whole = static_cast<int64_t>(std::abs(number));
  const double part = std::abs(number) - whole;
  int numerator, denominator;
  const bool exact = after.find_first_not_of('?') != after.npos;
  if (exact) {
    if (after.find_first_not_of("0123456789") != after.npos || !base::StringToInt(after, &denominator) ||
        denominator <= 0) return {};
    numerator = std::lround(part * denominator);
  } else {
    int limit = 0;
    for (size_t i = 0; i < after.size(); ++i) limit = 10 * limit + 9;
    const auto fraction = NearestFraction(part, limit);
    numerator = fraction.first;
    denominator = fraction.second;
  }
  if (numerator == denominator) { ++whole; numerator = 0; }
  if (rounded) *rounded = std::copysign(whole + double(numerator) / denominator, number);
  std::u16string out = number < 0 && (whole || numerator) ? u"-" : u"";
  if (mixed && (whole || !numerator)) out += base::NumberToString16(whole);
  if (mixed && !numerator) return *prefix + out + suffix;
  if (mixed && whole) out += u' ';
  if (!mixed && whole > (INT64_MAX - numerator) / denominator) return {};
  const auto digits = base::NumberToString16(mixed ? numerator : whole * denominator + numerator);
  if (digits.size() < before.size()) out.append(before.size() - digits.size(), u' ');
  out += digits;
  out += u'/';
  auto low = base::NumberToString16(denominator);
  out += low;
  if (!exact && low.size() < after.size()) out.append(after.size() - low.size(), u' ');
  return *prefix + out + suffix;
}

std::optional<std::u16string> FormatCell(double number, std::string_view code, bool date1904, double* rounded, const char* locale) {
  if (code.empty()) return std::u16string();
  if (base::EqualsCaseInsensitiveASCII(code, "General")) return base::NumberToString16(number);
  if (code.starts_with('[')) return Elapsed(number, code, rounded, locale);
  if (code.contains('/'))
    if (auto fraction = Fraction(number, code, rounded)) return fraction;
  if (code.find_first_of("#0") == code.npos) {
    if (auto literal = TextSection(code, {})) return literal;
  }
  UErrorCode status = U_ZERO_ERROR;
  std::array<UChar, 512> text;
  int length = 0;
  // Commas following the last digit placeholder scale the displayed value.
  // A comma inside a quoted suffix, or escaped by a backslash, is literal.
  double scale = 1;
  std::string scaled;
  size_t last_digit = code.npos;
  bool quoted = false;
  for (size_t i = 0; i < code.size(); ++i) {
    if (code[i] == '"') quoted = !quoted;
    else if (!quoted && code[i] == '\\') ++i;
    else if (!quoted && (code[i] == '#' || code[i] == '0')) last_digit = i;
  }
  if (last_digit != code.npos) {
    size_t end = last_digit + 1;
    while (end < code.size() && code[end] == ',') { scale *= 1000; number /= 1000; ++end; }
    if (end > last_digit + 1) {
      scaled = std::string(code.substr(0, last_digit + 1)) + std::string(code.substr(end));
      code = scaled;
    }
  }
  if (auto decimal = DecimalPattern(code)) {
    auto* format = unum_open(UNUM_PATTERN_DECIMAL, decimal->data(), decimal->size(), locale, nullptr, &status);
    if (U_SUCCESS(status)) {
      unum_setAttribute(format, UNUM_ROUNDING_MODE, UNUM_ROUND_HALFUP);
      length = unum_formatDouble(format, number, text.data(), text.size(), nullptr, &status);
      if (rounded && U_SUCCESS(status) && length > 0 && static_cast<size_t>(length) < text.size()) {
        int32_t consumed = 0;
        double parsed = unum_parseDouble(format, text.data(), length, &consumed, &status) * scale;
        if (U_SUCCESS(status) && consumed == length && std::isfinite(parsed)) *rounded = parsed;
      }
    }
    unum_close(format);
  } else {
    if (number < 0 || number >= (date1904 ? 2957004.0 : 2958466.0)) return {};
    int fractional_digits = 0;
    const bool leap_day = !date1904 && std::floor(number) == 60;
    auto pattern = base::UTF8ToUTF16(DatePattern(code, leap_day, fractional_digits, locale));
    if (pattern.empty()) return {};
    const int step_ms = fractional_digits == 1 ? 100 : fractional_digits == 2 ? 10 : 1;
    double serial_ms = number * 86400000.;
    if (fractional_digits) {
      serial_ms = std::llround(number * (86400000 / step_ms)) * step_ms;
      if (rounded) *rounded = serial_ms / 86400000.;
    }
    const int day = static_cast<int>(fractional_digits ? serial_ms / 86400000. : number);
    if (!date1904 && (day == 60) != leap_day)
      pattern = base::UTF8ToUTF16(DatePattern(code, day == 60, fractional_digits, locale));
    // Serial 60 is Excel's fictitious February 29, 1900.
    const int epoch = date1904 ? 24107 : day < 60 ? 25568 : 25569;
    const double unix_ms = fractional_digits ? serial_ms - int64_t{epoch} * 86400000 : (number - epoch) * 86400000.;
    auto* format = udat_open(UDAT_PATTERN, UDAT_PATTERN, locale, u"GMT", 3,
                             pattern.data(), pattern.size(), &status);
    if (U_SUCCESS(status))
      length = udat_format(format, unix_ms, text.data(), text.size(), nullptr, &status);
    udat_close(format);
  }
  if (U_FAILURE(status) || length <= 0 || static_cast<size_t>(length) >= text.size()) return {};
  return std::u16string(text.data(), length);
}

}  // namespace

bool OfficeDocument::MayEnterPercentage(size_t style) const {
  if (style >= cell_styles.size()) return false;
  const int id = cell_styles[style].number_format;
  auto custom = number_formats.find(id);
  return custom == number_formats.end() ? id == 9 || id == 10 :
      custom->second.size() <= 256 && custom->second.contains('%');
}

std::optional<double> OfficeDocument::EnteredPercentage(const Block& cell, std::u16string_view input) const {
  if (input.empty() || !MayEnterPercentage(cell.cell_style)) return {};
  const int id = cell_styles[cell.cell_style].number_format;
  auto custom = number_formats.find(id);
  std::string_view code = custom == number_formats.end() ? Builtin(id) : std::string_view(custom->second);
  input = base::TrimWhitespace(input, base::TRIM_ALL);
  const bool explicit_sign = input.ends_with(u'%');
  if (explicit_sign) input = base::TrimWhitespace(input.substr(0, input.size() - 1), base::TRIM_TRAILING);
  else if (!cell.Text().empty()) return {};
  auto raw = base::UTF16ToUTF8(input);
  auto number = ParseSheetNumber(raw);
  if (!number) {
    auto decimal = base::UTF16ToUTF8(TimeDecimalSeparator(nullptr));
    if (decimal == "." || raw.contains('.') || !raw.contains(decimal)) return {};
    base::ReplaceSubstringsAfterOffset(&raw, 0, decimal, ".");
    number = ParseSheetNumber(raw);
  }
  if (!number) return {};
  double value = explicit_sign || std::abs(*number) >= 1 ? *number / 100 : *number;
  double display = value;
  auto parts = Sections(code);
  if (parts.empty()) return {};
  auto section = NumericSection(parts, display);
  if (!section) return {};
  bool quoted = false;
  for (size_t i = 0; i < section->pattern.size(); ++i) {
    char c = section->pattern[i];
    if (c == '"') quoted = !quoted;
    else if (!quoted && (c == '\\' || c == '_' || c == '*')) ++i;
    else if (!quoted && c == '%') return value;
  }
  return {};
}

std::optional<double> OfficeDocument::ParseCellNumber(size_t style, std::string_view input) const {
  if (auto n = ParseSheetNumber(input)) return n;
  input = base::TrimWhitespaceASCII(input, base::TRIM_ALL);
  if (!input.contains('/') || style >= cell_styles.size()) return {};
  bool negative = input.starts_with('-');
  if (negative || input.starts_with('+')) input = base::TrimWhitespaceASCII(input.substr(1), base::TRIM_LEADING);
  auto digits = [](std::string_view part, int64_t& value) {
    return !part.empty() && part.find_first_not_of("0123456789") == part.npos && base::StringToInt64(part, &value);
  };
  int64_t whole = 0, numerator, denominator;
  auto space = input.find(' ');
  if (space != input.npos) {
    if (!digits(input.substr(0, space), whole)) return {};
    input = base::TrimWhitespaceASCII(input.substr(space), base::TRIM_LEADING);
  }
  auto slash = input.find('/');
  if (slash == input.npos || !digits(input.substr(0, slash), numerator) ||
      !digits(input.substr(slash + 1), denominator) || !denominator) return {};
  double value = whole + double(numerator) / denominator;
  if (negative) value = -value;
  const int id = cell_styles[style].number_format;
  auto custom = number_formats.find(id);
  std::string_view code = custom == number_formats.end() ? Builtin(id) : std::string_view(custom->second);
  if (code.empty() || code.size() > 256) return {};
  const auto parts = Sections(code);
  if (parts.empty()) return {};
  double display = value;
  auto section = NumericSection(parts, display);
  if (!section || !Fraction(display, section->pattern, nullptr)) return {};
  return value;
}

std::string_view OfficeDocument::CellFormatCode(size_t style) const {
  if (style >= cell_styles.size()) return {};
  const int id = cell_styles[style].number_format;
  auto it = number_formats.find(id);
  if (!id && it == number_formats.end()) return "General";
  return it == number_formats.end() ? Builtin(id) : std::string_view(it->second);
}

std::optional<std::u16string> OfficeDocument::FormatChartTick(double value, std::string_view code, bool date1904) {
  if (code.empty() || code.size() > 256) return {};
  const auto parts = Sections(code);
  if (parts.empty()) return {};
  auto chosen = NumericSection(parts, value);
  if (!chosen) return {};
  return FormatCell(value, chosen->pattern, date1904, nullptr, chosen->Locale());
}

double OfficeDocument::DisplayPrecision(size_t style, double value) const {
  if (full_precision || style >= cell_styles.size()) return value;
  const int id = cell_styles[style].number_format;
  auto custom = number_formats.find(id);
  std::string_view code = custom == number_formats.end() ? Builtin(id) : std::string_view(custom->second);
  if (code.empty() || code.size() > 256 || base::EqualsCaseInsensitiveASCII(code, "General")) return value;
  const auto parts = Sections(code);
  if (parts.empty()) return value;
  double display = value;
  auto section = NumericSection(parts, display);
  if (!section) return value;
  if (section->pattern.contains('/')) {
    double per_unit = display;
    if (Fraction(display, section->pattern, &per_unit)) return std::copysign(std::abs(per_unit), value);
  }
  if (!DecimalPattern(section->pattern) && !section->pattern.contains(".0")) return value;
  double rounded = display;
  FormatCell(display, section->pattern, date1904, &rounded, section->Locale());
  return std::copysign(std::abs(rounded), value);
}

std::u16string OfficeDocument::CellDisplay(const Block& cell, std::optional<uint32_t>* color,
                                          const Calculation& calculated, const DifferentialStyle* conditional) const {
  if (color) color->reset();
  const auto number = calculated ? calculated->Number() : CellNumber(cell);
  const auto* result_text = calculated ? std::get_if<std::u16string>(&calculated->value) : nullptr;
  auto raw = result_text ? *result_text : calculated ? base::UTF8ToUTF16(calculated->Serialize()) : cell.CellValueText();
  if (calculated && !number && !result_text) return raw;
  auto num_format = conditional ? conditional->number_format : ConditionalStyle(cell, calculated).number_format;
  if (!num_format && !cell_styles[cell.cell_style].explicit_number_format)
    num_format = worksheet_styles[cell.section].TableStyleAt({cell.row, cell.column}).number_format;
  const int id = num_format ? num_format->id : cell_styles[cell.cell_style].number_format;
  auto it = number_formats.find(id);
  std::string_view code = it == number_formats.end() ? Builtin(id) : std::string_view(it->second);
  if (num_format && !num_format->code.empty()) code = num_format->code;
  if (!worksheet_styles[cell.section].show_zeros && number == 0.0) return {};
  const bool text_result = result_text || (cell.HasStoredFormula() && cell.string_cache);
  if (code.empty() || code.size() > 256 || (raw.empty() && !text_result && cell.sheet_value != SheetValue::kText))
    return raw;
  const auto parts = Sections(code);
  if (parts.empty()) return raw;
  if (!number) {
    const bool stored = cell.HasStoredFormula();
    const bool text = text_result || cell.sheet_value == SheetValue::kText ||
                      (!stored && !cell.boolean_cell && cell.runs != cell.original);
    return parts.size() == 4 && text ? TextSection(parts[3], raw).value_or(raw) : raw;
  }
  double display = *number;
  auto chosen = NumericSection(parts, display);
  if (!chosen) return parts.size() == 1 ? raw : u"#####";
  const auto& section = *chosen;
  if (color) *color = section.color;
  if (section.pattern.empty() && section.color && !section.comparison.empty()) return base::NumberToString16(display);
  return FormatCell(display, section.pattern, date1904, nullptr, section.Locale()).value_or(raw);
}
}  // namespace croffice
