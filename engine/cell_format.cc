#include "crOffice/office_document.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/time/time.h"
#include "base/strings/utf_string_conversions.h"
#include "third_party/icu/source/common/unicode/locid.h"
#include "third_party/icu/source/common/unicode/unistr.h"
#include "third_party/icu/source/common/unicode/stringoptions.h"
#include "third_party/icu/source/common/unicode/uloc.h"
#include "third_party/icu/source/i18n/unicode/unumberformatter.h"
#include "third_party/icu/source/i18n/unicode/udat.h"
#include "third_party/icu/source/i18n/unicode/gregocal.h"
#include "third_party/icu/source/i18n/unicode/timezone.h"
#include "third_party/icu/source/i18n/unicode/unum.h"

namespace croffice {
namespace {

std::string_view Builtin(int id) {
  if (id >= 30 && id <= 33) {
    const auto& locale = icu::Locale::getDefault();
    const std::string_view language = locale.getLanguage();
    if (language == "ko") {
      constexpr std::array<std::string_view, 4> formats = {"mm-dd-yy", R"(yyyy"년" mm"월" dd"일")",
          R"(h"시" mm"분")", R"(h"시" mm"분" ss"초")"};
      return formats[id - 30];
    }
    if (language == "zh" || language == "ja") {
      const std::string_view country = locale.getCountry(), script = locale.getScript();
      const bool traditional = language == "zh" && (script == "Hant" || country == "TW" || country == "HK" || country == "MO");
      const bool simplified = language == "zh" && !traditional;
      if (id == 30) return simplified ? "m-d-yy" : "m/d/yy";
      if (id == 31) return R"(yyyy"年"m"月"d"日")";
      if (id == 32) return simplified ? R"(h"时"mm"分")" : traditional ? R"(hh"時"mm"分")" : R"(h"時"mm"分")";
      return simplified ? R"(h"时"mm"分"ss"秒")" : traditional ? R"(hh"時"mm"分"ss"秒")" : R"(h"時"mm"分"ss"秒")";
    }
  }
  switch (id) {
    case 1: return "0";
    case 2: return "0.00";
    case 3: return "#,##0";
    case 4: return "#,##0.00";
    case 5: return R"fmt("$"#,##0;("$"#,##0))fmt";
    case 6: return R"fmt("$"#,##0;[Red]("$"#,##0))fmt";
    case 7: return R"fmt("$"#,##0.00;("$"#,##0.00))fmt";
    case 8: return R"fmt("$"#,##0.00;[Red]("$"#,##0.00))fmt";
    case 9: return "0%";
    case 10: return "0.00%";
    case 11: return "0.00E+00";
    case 12: return "# ?/?";
    case 13: return "# ??/??";
    case 14: return "m/d/yyyy";
    case 15: return "d-mmm-yy";
    case 16: return "d-mmm";
    case 17: return "mmm-yy";
    case 18: return "h:mm AM/PM";
    case 19: return "h:mm:ss AM/PM";
    case 20: return "h:mm";
    case 21: return "h:mm:ss";
    case 22: return "m/d/yyyy h:mm";
    case 37: return "#,##0 ;(#,##0)";
    case 38: return "#,##0 ;[Red](#,##0)";
    case 39: return "#,##0.00;(#,##0.00)";
    case 40: return "#,##0.00;[Red](#,##0.00)";
    case 41: return R"fmt(_(* #,##0_);_(* (#,##0);_(* "-"_);_(@_))fmt";
    case 42: return R"fmt(_("$"* #,##0_);_("$"* (#,##0);_("$"* "-"_);_(@_))fmt";
    case 43: return R"fmt(_(* #,##0.00_);_(* (#,##0.00);_(* "-"??_);_(@_))fmt";
    case 44: return R"fmt(_("$"* #,##0.00_);_("$"* (#,##0.00);_("$"* "-"??_);_(@_))fmt";
    case 45: return "mm:ss";
    case 46: return "[h]:mm:ss";
    case 47: return "mm:ss.0";
    case 48: return "##0.0E+0";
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

// Word's Korean calendar uses Gregorian months and the Dangun year numbering.
class KoreanSolarCalendar final : public icu::GregorianCalendar {
 public:
  using GregorianCalendar::GregorianCalendar;
  KoreanSolarCalendar* clone() const override { return new KoreanSolarCalendar(*this); }
 protected:
  int32_t handleGetExtendedYear(UErrorCode& status) override {
    if (newerField(UCAL_EXTENDED_YEAR, UCAL_YEAR) == UCAL_EXTENDED_YEAR)
      return internalGet(UCAL_EXTENDED_YEAR, 1970);
    const int32_t year = internalGet(UCAL_YEAR, 1970 + 2333);
    if (year < 1) { status = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
    return year - 2333;
  }
  void handleComputeFields(int32_t julian, UErrorCode& status) override {
    GregorianCalendar::handleComputeFields(julian, status);
    if (U_SUCCESS(status)) internalSet(UCAL_YEAR, internalGet(UCAL_EXTENDED_YEAR) + 2333);
  }
};

// Word distinguishes month (M) from minute (m), and 12-hour from 24-hour time.
std::u16string WordDatePattern(std::string_view code, bool era_calendar) {
  std::string pattern;
  bool has_field = false;
  for (size_t i = 0; i < code.size();) {
    if (base::StartsWith(code.substr(i), "AM/PM", base::CompareCase::INSENSITIVE_ASCII)) {
      pattern += 'a';
      i += 5;
      has_field = true;
      continue;
    }
    if (code.substr(i).starts_with("tt")) {
      pattern += 'a';
      i += 2;
      has_field = true;
      continue;
    }
    const char field = code[i++];
    if (field == '\'') {
      const auto end = code.find('\'', i);
      if (end == code.npos) pattern += "''";
      else {
        pattern.append(code.substr(i - 1, end - i + 2));
        i = end + 1;
      }
    } else if (era_calendar && (field == 'g' || field == 'e')) {
      size_t start = i - 1;
      while (i < code.size() && code[i] == field) ++i;
      const size_t length = i - start;
      if (field == 'g') pattern.append(length == 1 ? 5 : length == 2 ? 1 : 4, 'G');
      else pattern.append(length, 'y');
      has_field = true;
    } else if (std::string_view("yYdDMmHhs").contains(field)) {
      const auto start = i - 1;
      while (i < code.size() && code[i] == field) ++i;
      const auto count = i - start;
      if (count > 4) return {};
      const bool day = field == 'd' || field == 'D';
      pattern.append(count, day ? (count >= 3 ? 'E' : 'd') : field == 'Y' ? 'y' : field);
      has_field = true;
    } else {
      if (base::IsAsciiAlpha(field) || field == '`') return {};
      pattern += field;
    }
  }
  return has_field ? base::UTF8ToUTF16(pattern) : std::u16string();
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
    else if ((ch == u'_' || ch == u'*') && i + 1 < pattern.size()) ++i;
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
    } else if (c == '_' || c == '*') {
      // Accounting layout reserves the width of a character or uses it to fill the cell.
      if (i == code.size()) return {};
      ++i;
      while (i < code.size() && (static_cast<unsigned char>(code[i]) & 0xc0) == 0x80) ++i;
      if (c == '_') pattern += ' ';
    } else if (c == '[' && i < code.size() && code[i] == '$') {
      const size_t end = code.find(']', ++i);
      if (end == code.npos) return {};
      auto symbol = code.substr(i, end - i);
      symbol = symbol.substr(0, symbol.find('-'));
      if (!symbol.empty()) {
        pattern += '\'';
        for (char unit : symbol) {
          if (unit == '\'') pattern += '\'';
          pattern += unit;
        }
        pattern += '\'';
      }
      i = end + 1;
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

  int palette_index = -1;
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
        section.palette_index = palette - 1;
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

std::optional<std::u16string> FormatCell(double number, std::string_view code, bool date1904, double* rounded, const char* locale);

// Split a space-filled accounting section at its elastic gap. Keep the widths
// reserved by underscores and optional digits separate from the visible text.
std::optional<OfficeDocument::AccountingNumber> AccountingSection(double number, std::string_view code, bool date1904,
                                                                  double* rounded, const char* locale) {
  if (!code.starts_with("_") || !code.contains("* ")) return {};
  OfficeDocument::AccountingNumber layout;
  auto pattern = base::UTF8ToUTF16(code);
  if (pattern.size() < 4 || pattern[1] == u'"') return {};
  layout.left_space = pattern.substr(1, 1);
  size_t gap = 2;
  bool quoted = false;
  for (; gap + 1 < pattern.size(); ++gap) {
    if (!quoted && pattern[gap] == u'\\') ++gap;
    else if (pattern[gap] == u'"') quoted = !quoted;
    else if (!quoted && pattern[gap] == u'*') break;
  }
  if (gap + 1 >= pattern.size() || pattern[gap + 1] != u' ') return {};
  const std::u16string_view tokens(pattern);
  auto prefix = TextSection(base::UTF16ToUTF8(tokens.substr(2, gap - 2)), {});
  if (!prefix) return {};
  layout.prefix = std::move(*prefix);
  auto value = tokens.substr(gap + 2);
  if (value.size() >= 2 && value[value.size() - 2] == u'_') {
    layout.right_space = value.back();
    value.remove_suffix(2);
  }
  if (value.starts_with(u"\"-\"")) {
    while (value.ends_with(u'?')) {
      layout.right_space.insert(layout.right_space.begin(), u'0');
      value.remove_suffix(1);
    }
  }
  if (value.empty() || value.find(u'*') != value.npos) return {};
  auto text = FormatCell(number, base::UTF16ToUTF8(value), date1904, rounded, locale);
  if (!text) return {};
  layout.value = std::move(*text);
  return layout;
}

std::optional<std::u16string> FormatCell(double number, std::string_view code, bool date1904, double* rounded, const char* locale) {
  if (code.empty()) return std::u16string();
  if (auto accounting = AccountingSection(number, code, date1904, rounded, locale))
    return accounting->prefix + accounting->value;
  if (base::EqualsCaseInsensitiveASCII(code, "General")) return base::NumberToString16(number);
  if (code.starts_with('[') && !code.starts_with("[$")) {
    if (!date1904 && number < 0 && Elapsed(0, code, nullptr, locale)) return u"#####";
    return Elapsed(number, code, rounded, locale);
  }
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
      if (code == "##0.0E+0") {
        auto* engineering = unumf_openForSkeletonAndLocale(u"engineering/sign-always .0 rounding-mode-half-up", -1, locale, &status);
        auto* output = unumf_openResult(&status);
        unumf_formatDouble(engineering, number, output, &status);
        length = unumf_resultToString(output, text.data(), text.size(), &status);
        unumf_closeResult(output);
        unumf_close(engineering);
      } else length = unum_formatDouble(format, number, text.data(), text.size(), nullptr, &status);
      if (rounded && U_SUCCESS(status) && length > 0 && static_cast<size_t>(length) < text.size()) {
        int32_t consumed = 0;
        double parsed = unum_parseDouble(format, text.data(), length, &consumed, &status) * scale;
        if (U_SUCCESS(status) && consumed == length && std::isfinite(parsed)) *rounded = parsed;
      }
    }
    unum_close(format);
  } else {
    int fractional_digits = 0;
    const bool leap_day = !date1904 && std::floor(number) == 60;
    auto pattern = base::UTF8ToUTF16(DatePattern(code, leap_day, fractional_digits, locale));
    if (pattern.empty()) return {};
    if (!date1904 && number < 0) return u"#####";
    if (number < 0 || number >= (date1904 ? 2957004.0 : 2958466.0)) return {};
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

std::optional<std::u16string> WordPropertyField::FormatClock(base::Time instant) const {
  UErrorCode status = U_ZERO_ERROR;
  icu::Locale locale(language.empty() ? nullptr : language.c_str());
  const char* calendar_name = calendar == "h" ? (std::string_view(locale.getLanguage()) == "he" ? "hebrew" : "islamic-civil")
                              : calendar == "s" ? "indian" : "gregorian";
  if (!calendar.empty() || (clock != Clock::kSaved && clock != Clock::kCreated && clock != Clock::kPrinted))
    locale.setKeywordValue("calendar", calendar_name, status);
  const auto pattern = WordDatePattern(picture, false);
  if (!picture.empty() && pattern.empty()) return {};
  const bool date = clock != Clock::kTime;
  auto formatter = std::unique_ptr<UDateFormat, decltype(&udat_close)>(udat_open(
      pattern.empty() ? (date ? UDAT_NONE : UDAT_SHORT) : UDAT_PATTERN,
      pattern.empty() ? (date ? UDAT_SHORT : UDAT_NONE) : UDAT_PATTERN,
      locale.getName(), nullptr, 0, pattern.data(), pattern.size(), &status), udat_close);
  if (U_FAILURE(status)) return {};
  std::array<char16_t, 1024> buffer;
  const int length = udat_format(formatter.get(), instant.InMillisecondsFSinceUnixEpochIgnoringNull(),
      buffer.data(), buffer.size(), nullptr, &status);
  if (U_FAILURE(status)) return {};
  return std::u16string(buffer.data(), length);
}

std::optional<std::u16string> WordFormChoices::FormatInput(std::u16string_view value, std::string* iso_date, double* parsed_number, bool displayed_date) const {
  if (iso_date) iso_date->clear();
  if (input == Input::kText || value.empty()) return std::u16string(value);
  if (input == Input::kUpper || input == Input::kLower || input == Input::kTitle || input == Input::kFirstCapital) {
    if (value.size() > 32767) return {};
    const icu::Locale locale(language.empty() ? nullptr : language.c_str());
    icu::UnicodeString text(value.data(), static_cast<int32_t>(value.size()));
    if (input == Input::kUpper) text.toUpper(locale);
    else if (input == Input::kLower) text.toLower(locale);
    else if (input == Input::kFirstCapital) text.toTitle(nullptr, locale, U_TITLECASE_WHOLE_STRING);
    else text.toTitle(nullptr, locale);
    if (text.isBogus() || text.length() > 32767) return {};
    return std::u16string(text.getBuffer(), text.length());
  }
  value = base::TrimWhitespace(value, base::TRIM_ALL);
  if (value.empty()) return std::u16string();
  if (value.size() > 32767 || format.size() > 256) return {};
  const char* locale = language.empty() ? nullptr : language.c_str();
  UErrorCode status = U_ZERO_ERROR;
  std::array<char16_t, 1024> buffer;
  int32_t count = 0;
  if (input == Input::kNumber) {
    const auto picture = base::UTF8ToUTF16(format);
    auto make = [&](bool use_picture) {
      return std::unique_ptr<UNumberFormat, decltype(&unum_close)>(unum_open(
          use_picture ? UNUM_PATTERN_DECIMAL : UNUM_DECIMAL, use_picture ? picture.data() : nullptr,
          use_picture ? picture.size() : 0, locale, nullptr, &status), unum_close);
    };
    auto target = make(!format.empty());
    if (U_FAILURE(status)) return {};
    int32_t pos = 0;
    double number = unum_parseDouble(target.get(), value.data(), value.size(), &pos, &status);
    if ((U_FAILURE(status) || pos != int32_t(value.size())) && !format.empty()) {
      status = U_ZERO_ERROR;
      pos = 0;
      auto plain = make(false);
      if (U_FAILURE(status)) return {};
      number = unum_parseDouble(plain.get(), value.data(), value.size(), &pos, &status);
    }
    if (U_FAILURE(status) || pos != int32_t(value.size()) || !std::isfinite(number)) return {};
    if (parsed_number) *parsed_number = number;
    if (format.empty()) return std::u16string(value);
    unum_setAttribute(target.get(), UNUM_ROUNDING_MODE, UNUM_ROUND_HALFUP);
    count = unum_formatDouble(target.get(), number, buffer.data(), buffer.size(), nullptr, &status);
  } else {
    const bool japanese = calendar == Calendar::kJapanese;
    const bool taiwan = calendar == Calendar::kTaiwan;
    const bool korean = calendar == Calendar::kKorean, thai = calendar == Calendar::kThai;
    icu::Locale date_locale(locale ? locale : korean ? "ko_KR" : thai ? "th_TH" : japanese ? "ja_JP" : taiwan ? "zh_TW" : calendar == Calendar::kHijri ? "ar" : nullptr);
    if (date_picker) date_locale.setKeywordValue("calendar", thai ? "buddhist" : japanese ? "japanese" : taiwan ? "roc" : calendar == Calendar::kHijri ? "islamic-civil" : "gregorian", status);
    const auto picture = WordDatePattern(format, japanese || taiwan);
    if (!format.empty() && picture.empty()) return {};
    auto make = [&](std::u16string_view pattern) {
      auto formatter = std::unique_ptr<UDateFormat, decltype(&udat_close)>(udat_open(
          pattern.empty() ? UDAT_NONE : UDAT_PATTERN, pattern.empty() ? UDAT_SHORT : UDAT_PATTERN,
          date_locale.getName(), u"GMT", 3, pattern.data(), pattern.size(), &status), udat_close);
      if (korean && U_SUCCESS(status)) {
        KoreanSolarCalendar solar(*icu::TimeZone::getGMT(), date_locale, status);
        solar.setGregorianChange(-8.64e15, status);
        if (U_SUCCESS(status)) {
          UDate century = udat_get2DigitYearStart(formatter.get(), &status);
          udat_setCalendar(formatter.get(), reinterpret_cast<const UCalendar*>(&solar));
          udat_set2DigitYearStart(formatter.get(), century, &status);
        }
      }
      return formatter;
    };
    auto target = make(picture);
    if (U_FAILURE(status)) return {};
    auto parse = [&](UDateFormat* parser) -> std::optional<UDate> {
      udat_setLenient(parser, false);
      int32_t pos = 0;
      const auto parsed = udat_parse(parser, value.data(), value.size(), &pos, &status);
      if (U_FAILURE(status) || pos != int32_t(value.size())) return {};
      return parsed;
    };
    std::optional<UDate> date;
    // Text typed into the control uses its display calendar, even for yyyy-MM-dd.
    // Package values and selections from the date picker use ISO civil dates.
    if (displayed_date && (thai || korean)) {
      date = parse(target.get());
      status = U_ZERO_ERROR;
    }
    if (!date && date_picker && value.size() == 10 && value[4] == u'-' && value[7] == u'-') {
      int year, month, day;
      if (base::StringToInt(value.substr(0, 4), &year) && base::StringToInt(value.substr(5, 2), &month) &&
          base::StringToInt(value.substr(8, 2), &day)) {
        auto civil = std::chrono::year(year) / month / day;
        if (year < 1 || !civil.ok()) return {};
        date = double(std::chrono::sys_days(civil).time_since_epoch().count()) * 86400000.;
      }
    }
    if (!date) date = parse(target.get());
    // Accept the field's displayed date, the user's short date and ISO input.
    for (auto pattern : {std::u16string_view(), std::u16string_view(u"yyyy-MM-dd")}) {
      if (date) break;
      status = U_ZERO_ERROR;
      auto fallback = make(pattern);
      if (U_SUCCESS(status)) date = parse(fallback.get());
    }
    if (!date) return {};
    if (iso_date) {
      const auto instant = base::Time::UnixEpoch() + base::Milliseconds(*date);
      base::Time::Exploded day;
      instant.UTCExplode(&day);
      if (day.year < 1 || day.year > 9999) return {};
      *iso_date = base::StringPrintf("%04d-%02d-%02d", day.year, day.month, day.day_of_month);
    }
    count = udat_format(target.get(), *date, buffer.data(), buffer.size(), nullptr, &status);
  }
  if (U_FAILURE(status) || count <= 0 || size_t(count) >= buffer.size()) return {};
  return std::u16string(buffer.data(), count);
}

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
  return NumberFormatCode(cell_styles[style].number_format);
}

std::optional<OfficeDocument::AccountingNumber> OfficeDocument::AccountingDisplay(double number, std::string_view code, bool date1904) {
  if (code.size() > 256 || !code.contains("* ")) return {};
  auto sections = Sections(code);
  if (sections.empty()) return {};
  auto active = NumericSection(sections, number);
  return active ? AccountingSection(number, active->pattern, date1904, nullptr, active->Locale()) : std::nullopt;
}

std::string_view OfficeDocument::NumberFormatCode(int id) const {
  auto it = number_formats.find(id);
  if (!id && it == number_formats.end()) return "General";
  return it == number_formats.end() ? Builtin(id) : std::string_view(it->second);
}

std::string OfficeDocument::DecimalFormatForCell(const Block& cell) const {
  std::string current(CellFormatCode(cell.cell_style));
  if (!cell_styles[cell.cell_style].explicit_number_format) {
    const auto table = worksheet_styles[cell.section].TableStyleAt({cell.row, cell.column});
    if (table.number_format) {
      const int id = table.number_format->id;
      if (!table.number_format->code.empty()) current = table.number_format->code;
      else if (auto it = number_formats.find(id); it != number_formats.end()) current = it->second;
      else current = id ? Builtin(id) : std::string_view("General");
    }
  }
  if (base::EqualsCaseInsensitiveASCII(current, "General")) {
    const auto calculated = (cell.HasStoredFormula() || EnteredFormula(cell)) ? CalculatedValue(cell) : Calculation{};
    const auto number = calculated ? calculated->Number() : CellNumber(cell);
    const auto value = base::NumberToString(number.value_or(0));
    const size_t dot = value.find('.');
    const size_t exp = value.find_first_of("eE");
    const size_t end = exp == value.npos ? value.size() : exp;
    current = "0";
    if (dot < end) current += "." + std::string(std::min<size_t>(30, end - dot - 1), '0');
    if (exp != value.npos) current += "E+00";
  }
  return current;
}

std::optional<std::string> OfficeDocument::AdjustDecimalPlaces(std::string_view code, bool increase) {
  if (code.empty() || code.size() > 256) return {};
  std::string result;
  bool changed = false;
  const auto sections = Sections(code);
  for (size_t index = 0; index < sections.size(); ++index) {
    if (index) result += ';';
    const auto section = sections[index];
    const auto pattern = ReadSection(section).pattern;
    if (index == 3 || pattern.empty() || TextSection(pattern, {}).has_value()) {
      result += section;
      continue;
    }
    if (!DecimalPattern(pattern)) return {};
    // Ignore placeholders inside quoted literals, spacing directives and currency tags.
    auto next_digit = [&](size_t pos) {
      while (pos < pattern.size()) {
        const char c = pattern[pos];
        if (c == '#' || c == '0' || c == '.') break;
        if (c == '"' || c == '[') pos = pattern.find(c == '[' ? ']' : '"', pos + 1);
        else if (c == '\\' || c == '_' || c == '*') ++pos;
        ++pos;
      }
      return pos;
    };
    const size_t first = next_digit(0);
    if (first == pattern.size()) return {};
    size_t decimal = first;
    while (decimal < pattern.size()) {
      const char c = pattern[decimal];
      if (c != '#' && c != '0' && !(c == ',' && decimal + 1 < pattern.size() &&
          (pattern[decimal + 1] == '#' || pattern[decimal + 1] == '0'))) break;
      ++decimal;
    }
    const bool point = decimal < pattern.size() && pattern[decimal] == '.';
    const size_t fraction = decimal + (point ? 1 : 0);
    size_t end = fraction;
    if (point) while (end < pattern.size() && (pattern[end] == '#' || pattern[end] == '0')) ++end;
    // A scientific exponent is a separate integer field. Other split digit
    // patterns (such as phone numbers) have no single decimal precision.
    size_t suffix = end;
    if (suffix < pattern.size() && (pattern[suffix] == 'E' || pattern[suffix] == 'e')) {
      ++suffix;
      if (suffix < pattern.size() && (pattern[suffix] == '+' || pattern[suffix] == '-')) ++suffix;
      const size_t exponent = suffix;
      while (suffix < pattern.size() && pattern[suffix] == '0') ++suffix;
      if (suffix == exponent) return {};
    }
    if (next_digit(suffix) != pattern.size()) return {};
    result += section.substr(0, section.size() - pattern.size() + decimal);
    if (increase && end - fraction < 30) {
      result += ".0";
      result += pattern.substr(fraction, end - fraction);
      changed = true;
    } else if (!increase && end > fraction) {
      if (end > fraction + 1) result += pattern.substr(decimal, end - decimal - 1);
      else if (first == decimal) result += '0';
      changed = true;
    } else {
      result += pattern.substr(decimal, end - decimal);
    }
    result += pattern.substr(end);
  }
  if (!changed || result.size() > 256) return {};
  return result;
}

namespace {
std::optional<std::string> DefaultCurrencyCode() {
  UErrorCode status = U_ZERO_ERROR;
  char locale[ULOC_FULLNAME_CAPACITY];
  uloc_addLikelySubtags(uloc_getDefault(), locale, sizeof(locale), &status);
  if (U_FAILURE(status)) return {};
  auto* currency = unum_open(UNUM_CURRENCY, nullptr, 0, locale, nullptr, &status);
  if (U_FAILURE(status)) return {};
  std::array<UChar, 32> symbol;
  std::array<UChar, 128> pattern;
  const int length = unum_getSymbol(currency, UNUM_CURRENCY_SYMBOL, symbol.data(), symbol.size(), &status);
  const int count = unum_toPattern(currency, false, pattern.data(), pattern.size(), &status);
  unum_close(currency);
  if (U_FAILURE(status) || length <= 0 || count <= 0) return {};
  std::string code = base::UTF16ToUTF8(std::u16string_view(pattern.data(), count));
  if (!code.contains("¤")) return {};
  const auto name = base::UTF16ToUTF8(std::u16string_view(symbol.data(), length));
  base::ReplaceSubstringsAfterOffset(&code, 0, "¤", "\"" + name + "\"");
  return code;
}
}  // namespace

std::optional<int> OfficeDocument::ToolbarNumberFormat(const Block& cell, CellFormatCommand command) {
  std::optional<std::string> next;
  if (command == CellFormatCommand::kCurrency) {
    next = DefaultCurrencyCode();
  } else {
    next = AdjustDecimalPlaces(DecimalFormatForCell(cell), command == CellFormatCommand::kIncreaseDecimals);
  }
  return next ? InternNumberFormat(std::move(*next)) : std::nullopt;
}

std::optional<int> OfficeDocument::InternNumberFormat(std::string value) {
  if (value.empty() || value.size() > 256) return {};
  if (base::EqualsCaseInsensitiveASCII(value, "General")) return 0;
  for (int id = 1; id <= 49; ++id)
    if (!number_formats.contains(id) && Builtin(id) == value) return id;
  for (const auto& [id, code] : number_formats)
    if (code == value) return id;
  int id = 164;
  while (id <= 65535 && number_formats.contains(id)) ++id;
  if (id > 65535) return {};
  number_formats.emplace(id, std::move(value));
  return id;
}

bool OfficeDocument::IsCalendarFormat(std::string_view code) {
  if (code.empty() || code.size() > 256) return false;
  auto parts = Sections(code);
  if (parts.empty()) return false;
  double serial = 1;
  auto section = NumericSection(parts, serial);
  if (!section) return false;
  int fraction = 0;
  const auto pattern = DatePattern(section->pattern, false, fraction, section->Locale());
  bool quoted = false;
  for (char c : pattern) {
    if (c == '\'') quoted = !quoted;
    else if (!quoted && (c == 'y' || c == 'M' || c == 'd' || c == 'E')) return true;
  }
  return false;
}

std::optional<std::u16string> OfficeDocument::FormatNumberCode(double value, std::string_view code, bool date1904) {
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
    if (parts.size() != 4 || !text) return raw;
    const auto section = ReadSection(parts[3]);
    if (color) *color = section.palette_index >= 0 ? number_format_colors[section.palette_index] : section.color;
    return TextSection(section.pattern, raw).value_or(raw);
  }
  double display = *number;
  auto chosen = NumericSection(parts, display);
  if (!chosen) return parts.size() == 1 ? raw : u"#####";
  const auto& section = *chosen;
  if (color) *color = section.palette_index >= 0 ? number_format_colors[section.palette_index] : section.color;
  if (section.pattern.empty() && (section.color || section.palette_index >= 0) && !section.comparison.empty()) return base::NumberToString16(display);
  return FormatCell(display, section.pattern, date1904, nullptr, section.Locale()).value_or(raw);
}
}  // namespace croffice
