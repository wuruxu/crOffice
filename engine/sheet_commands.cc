#include "crOffice/engine/sheet_commands.h"

#include "third_party/re2/src/re2/re2.h"
#include "base/hash/hash.h"
#include "base/rand_util.h"
#include "base/i18n/rtl.h"
#include "base/i18n/icu_string_conversions.h"
#include "crypto/hash.h"
#include "crypto/secure_util.h"
#include "base/auto_reset.h"
#include "base/i18n/string_compare.h"
#include "third_party/icu/source/i18n/unicode/coll.h"
#include "third_party/icu/source/i18n/unicode/dcfmtsym.h"
#include "third_party/icu/source/i18n/unicode/udat.h"
#include "third_party/icu/source/i18n/unicode/udatpg.h"
#include "third_party/icu/source/i18n/unicode/unum.h"
#include "third_party/icu/source/common/unicode/normalizer2.h"
#include "third_party/icu/source/common/unicode/uchar.h"

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iterator>
#include <numeric>
#include <tuple>

#include "base/strings/string_number_conversions.h"
#include "base/time/time.h"
#include "base/command_line.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/i18n/case_conversion.h"
#include "base/i18n/char_iterator.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "crOffice/office_document.h"
#include "crOffice/engine/model.h"

namespace croffice {
namespace {
thread_local uint64_t indirect_local = 0, indirect_general = 0;
thread_local uint64_t lookup_scans = 0, lookup_blocks_scanned = 0;
thread_local uint64_t formula_parses = 0, calculation_candidates = 0;
thread_local uint64_t conditional_parses = 0;
thread_local uint64_t conditional_evaluations = 0;
thread_local uint64_t formula_evaluations = 0;


// Copy A1 references by the displacement from the shared formula's master.
enum class RefKind { kCell, kColumn, kRow };

struct FormulaReference {
  RefKind kind;
  CellAddress cell;
  bool fixed_column;
  bool fixed_row;
  static std::optional<FormulaReference> Parse(std::string_view token) {
    bool first_fixed = token.starts_with('$');
    if (first_fixed) token.remove_prefix(1);
    size_t split = 0;
    while (split < token.size() && base::IsAsciiAlpha(token[split])) ++split;
    auto column = token.substr(0, split);
    auto row = token.substr(split);
    const bool row_fixed = row.starts_with('$');
    if (row_fixed) row.remove_prefix(1);
    if ((column.empty() && row.empty()) || (row_fixed && (column.empty() || row.empty())) ||
        column.size() > 3 || row.size() > 7) return {};
    std::string ref(column.empty() ? "A" : column);
    ref.append(row.empty() ? "1" : row);
    auto cell = CellAddress::Parse(ref);
    if (!cell) return {};
    return FormulaReference{column.empty() ? RefKind::kRow : row.empty() ? RefKind::kColumn : RefKind::kCell,
                            *cell, first_fixed, column.empty() ? first_fixed : row_fixed};
  }
  std::string Shift(int dr, int dc, bool wrap = false) const {
    auto shifted = cell;
    if (kind != RefKind::kRow && !fixed_column) shifted.column += dc;
    if (kind != RefKind::kColumn && !fixed_row) shifted.row += dr;
    if (wrap) {
      shifted.column = (shifted.column + 16384) % 16384;
      shifted.row = (shifted.row - 1 + 1048576) % 1048576 + 1;
    }
    if (!CellRange{shifted, shifted}.IsValid()) return "#REF!";
    auto ref = shifted.Name();
    size_t split = ref.find_first_of("0123456789");
    std::string result;
    if (kind != RefKind::kRow) {
      if (fixed_column) result += '$';
      result.append(ref, 0, split);
    }
    if (kind != RefKind::kColumn) {
      if (fixed_row) result += '$';
      result.append(ref, split);
    }
    return result;
  }
};

size_t TableTokenLength(std::string_view input);

// Stop at the operand boundary without treating quoted text, table selectors,
// or operators inside an argument list as part of the surrounding expression.
size_t IntersectionOperandLength(std::string_view input, bool whole_expression = false) {
  int parens = 0, braces = 0;
  char quote = 0;
  for (size_t i = 0; i < input.size(); ++i) {
    const char c = input[i];
    if (quote) {
      if (c == quote) {
        if (i + 1 < input.size() && input[i + 1] == quote) ++i;
        else quote = 0;
      }
    } else if (c == '"' || c == '\'') quote = c;
    else if (c == '[') {
      const size_t length = TableTokenLength(input.substr(i));
      if (!length) return 0;
      i += length - 1;
    } else if (c == '(') ++parens;
    else if (c == ')' && parens) --parens;
    else if (c == '{') ++braces;
    else if (c == '}' && braces) --braces;
    else if (!parens && !braces) {
      if (c == ')' || c == ',' || c == ';' || c == '}') return i;
      if (whole_expression) continue;
      if ((c == '+' || c == '-') && i >= 2 && (input[i-1] == 'e' || input[i-1] == 'E') &&
          base::IsAsciiDigit(input[i-2]) && i + 1 < input.size() && base::IsAsciiDigit(input[i+1])) continue;
      if (c == '/' && (input.substr(0, i) == "#DIV" || input.substr(0, i) == "#N")) continue;
      if (std::string_view("+-*/^%&=<>").contains(c)) return i;
    }
  }
  return quote || parens || braces ? 0 : input.size();
}

bool IsLambda(std::string_view name) {
  return base::EqualsCaseInsensitiveASCII(name, "LAMBDA") ||
         base::EqualsCaseInsensitiveASCII(name, "_xlfn.LAMBDA");
}

// Consume one parenthesized argument list, retaining views into the formula.
bool FormulaArguments(std::string_view& input, std::vector<std::string_view>& parts) {
  input = base::TrimWhitespaceASCII(input, base::TRIM_LEADING);
  if (!input.starts_with('(')) return false;
  input.remove_prefix(1);
  for (;;) {
    size_t length = IntersectionOperandLength(input, true);
    if (length >= input.size() || parts.size() >= 255) return false;
    auto part = base::TrimWhitespaceASCII(input.substr(0, length), base::TRIM_ALL);
    const char separator = input[length];
    if (separator != ',' && separator != ')') return false;
    if (!parts.empty() || !part.empty() || separator == ',') parts.push_back(part);
    input.remove_prefix(length + 1);
    if (separator == ')') return true;
  }
}

bool IsTextConversion(Aggregate operation) {
  return operation == Aggregate::kUpper || operation == Aggregate::kLower ||
         operation == Aggregate::kDateValue || operation == Aggregate::kTimeValue;
}

enum class FormulaUse { kDisplay, kStorage, kCopy, kDefinedName };
std::string RewriteFormula(std::string_view formula, CellAddress master, CellAddress cell, FormulaUse use, bool* relative = nullptr) {
  std::string result = use == FormulaUse::kDisplay ? "=" : "";
  auto name_char = [](char c) {
    return base::IsAsciiAlpha(c) || base::IsAsciiDigit(c) || c == '$' || c == '_' ||
           c == '.' || c == '\\' || static_cast<unsigned char>(c) >= 128;
  };
  auto token_end = [&](size_t i) {
    while (i < formula.size() && name_char(formula[i])) ++i;
    return i;
  };
  auto skip_space = [&](size_t i) {
    while (i < formula.size() && base::IsAsciiWhitespace(formula[i])) ++i;
    return i;
  };
  const int dr = cell.row - master.row, dc = cell.column - master.column;
  auto shift = [&](const FormulaReference& ref) {
    if (relative && ((ref.kind != RefKind::kRow && !ref.fixed_column) ||
                     (ref.kind != RefKind::kColumn && !ref.fixed_row))) *relative = true;
    return ref.Shift(dr, dc, use == FormulaUse::kDefinedName);
  };
  constexpr std::string_view anchor = "_xlfn.ANCHORARRAY(";
  auto qualified_cell = [&](size_t start, size_t& ref_start) {
    size_t end = token_end(start);
    if (start < formula.size() && formula[start] == '\'') {
      end = start + 1;
      while (end < formula.size()) {
        if (formula[end++] != '\'') continue;
        if (end == formula.size() || formula[end] != '\'') break;
        ++end;
      }
    }
    ref_start = start;
    if (end < formula.size() && formula[end] == '!') {
      ref_start = end + 1;
      end = token_end(ref_start);
    }
    return end;
  };
  std::vector<size_t> single_ends, omitted_closes;
  struct LambdaScope { size_t end; std::set<std::string> parameters; };
  std::vector<LambdaScope> lambda_scopes;
  for (size_t i = 0; i < formula.size();) {
    while (!single_ends.empty() && single_ends.back() == i) {
      result += ')';
      single_ends.pop_back();
    }
    if (!omitted_closes.empty() && omitted_closes.back() == i) {
      omitted_closes.pop_back();
      ++i;
      continue;
    }
    const size_t start = i;
    const char c = formula[i++];
    if (use == FormulaUse::kStorage && c == '@') {
      const size_t first = skip_space(i);
      const size_t length = IntersectionOperandLength(formula.substr(first));
      if (length) {
        const auto operand = base::TrimWhitespaceASCII(formula.substr(first, length), base::TRIM_ALL);
        if (operand.starts_with('(') && operand.ends_with(')') &&
            IntersectionOperandLength(operand.substr(1), true) == operand.size() - 2) {
          result += "_xlfn.SINGLE";
        } else {
          result += "_xlfn.SINGLE(";
          single_ends.push_back(first + length);
        }
        continue;
      }
    }
    if (use == FormulaUse::kDisplay && base::StartsWith(formula.substr(start), anchor, base::CompareCase::INSENSITIVE_ASCII)) {
      size_t first = start + anchor.size(), address;
      size_t end = qualified_cell(first, address);
      auto ref = FormulaReference::Parse(formula.substr(address, end - address));
      if (ref && ref->kind == RefKind::kCell && end < formula.size() && formula[end] == ')') {
        result.append(formula.substr(first, address - first));
        result += shift(*ref) + "#";
        i = end + 1;
        continue;
      }
    }
    if (use == FormulaUse::kStorage && (name_char(c) || c == '\'')) {
      size_t address;
      size_t end = qualified_cell(start, address);
      if (end < formula.size() && formula[end] == '#' && CellBoundReference::Parse(formula.substr(address, end - address))) {
        result.append(anchor).append(formula.substr(start, end - start)).append(")");
        i = end + 1;
        continue;
      }
    }
    if (c == '"' || c == '\'') {
      while (i < formula.size()) {
        if (formula[i++] != c) continue;
        if (i == formula.size() || formula[i] != c) break;
        ++i;
      }
    } else if (c == '[') {
      int depth = 1;
      while (depth && i < formula.size()) {
        char ch = formula[i++];
        if (ch == '\'' && i < formula.size()) ++i;
        else if (ch == '[') ++depth;
        else if (ch == ']') --depth;
      }
    } else if (name_char(c)) {
      i = token_end(i);
      const auto token = formula.substr(start, i - start);
      const char next = i < formula.size() ? formula[i] : 0;
      const size_t after = skip_space(i);
      while (!lambda_scopes.empty() && start >= lambda_scopes.back().end) lambda_scopes.pop_back();
      if ((use == FormulaUse::kStorage || use == FormulaUse::kDisplay) && IsLambda(token) && lambda_scopes.size() < 64) {
        auto tail = formula.substr(after);
        std::vector<std::string_view> parts;
        if (FormulaArguments(tail, parts) && !parts.empty()) {
          LambdaScope scope{formula.size() - tail.size(), {}};
          parts.pop_back();
          for (auto parameter : parts) scope.parameters.insert(base::ToLowerASCII(parameter));
          lambda_scopes.push_back(std::move(scope));
        }
      }
      if (use == FormulaUse::kDisplay && !lambda_scopes.empty() && base::StartsWith(token, "_xlpm.", base::CompareCase::INSENSITIVE_ASCII)) {
        result.append(token.substr(6));
        continue;
      }
      if (use == FormulaUse::kStorage && !lambda_scopes.empty() && next != '!' && next != '[' &&
          (!start || formula[start - 1] != '!') && !base::StartsWith(token, "_xlpm.", base::CompareCase::INSENSITIVE_ASCII)) {
        const auto folded = base::ToLowerASCII(token);
        if (std::ranges::any_of(lambda_scopes, [&](const auto& scope) { return scope.parameters.contains(folded); })) {
          result.append("_xlpm.").append(token);
          continue;
        }
      }
      if ((use == FormulaUse::kDisplay || use == FormulaUse::kStorage) &&
          after < formula.size() && formula[after] == '(') {
        if (use == FormulaUse::kDisplay && base::EqualsCaseInsensitiveASCII(token, "_xlfn.SINGLE")) {
          result += '@';
          // Keep parentheses for compound operands. Simple operands use Excel's @ spelling.
          const size_t inner = after + 1;
          const size_t length = IntersectionOperandLength(formula.substr(inner));
          if (length && inner + length < formula.size() && formula[inner + length] == ')') {
            i = inner;
            omitted_closes.push_back(inner + length);
          }
          continue;
        }
        constexpr std::string_view functions[] = {"_xlfn.SHEET", "_xlfn.SHEETS", "_xlfn.DAYS", "_xlfn.CEILING.MATH", "_xlfn.FLOOR.MATH", "_xlfn.NUMBERVALUE", "_xlfn._xlws.FILTER", "_xlfn._xlws.SORT", "_xlfn.XMATCH", "_xlfn.FORMULATEXT", "_xlfn.MAXIFS", "_xlfn.MINIFS",
            "_xlfn.RANK.EQ", "_xlfn.RANK.AVG", "_xlfn.PERCENTILE.INC", "_xlfn.PERCENTILE.EXC", "_xlfn.PERCENTRANK.INC", "_xlfn.PERCENTRANK.EXC", "_xlfn.ISFORMULA", "_xlfn.QUARTILE.INC", "_xlfn.QUARTILE.EXC", "_xlfn.STDEV.S", "_xlfn.STDEV.P", "_xlfn.VAR.S", "_xlfn.VAR.P", "_xlfn.ISOWEEKNUM", "_xlfn.CONCAT", "_xlfn.WORKDAY.INTL", "_xlfn.NETWORKDAYS.INTL", "_xlfn.TEXTJOIN", "_xlfn.TEXTSPLIT", "_xlfn.LET", "_xlfn.MAP", "_xlfn.SCAN", "_xlfn.REDUCE", "_xlfn.BYROW", "_xlfn.BYCOL", "_xlfn.LAMBDA", "_xlfn.AGGREGATE", "_xlfn.UNIQUE", "_xlfn.SORTBY", "_xlfn.RANDARRAY", "_xlfn.SEQUENCE", "_xlfn.HSTACK", "_xlfn.VSTACK", "_xlfn.TOROW", "_xlfn.TOCOL", "_xlfn.EXPAND", "_xlfn.WRAPROWS", "_xlfn.WRAPCOLS", "_xlfn.TEXTBEFORE", "_xlfn.TEXTAFTER", "_xlfn.CHOOSEROWS", "_xlfn.CHOOSECOLS", "_xlfn.TAKE", "_xlfn.DROP", "_xlfn.IFS", "_xlfn.SWITCH", "_xlfn.IFNA", "_xlfn.XLOOKUP", "_xlfn.REGEXTEST", "_xlfn.REGEXEXTRACT", "_xlfn.REGEXREPLACE"};
        bool rewritten = false;
        for (auto stored : functions) {
          const auto name = stored.substr(stored.starts_with("_xlfn._xlws.") ? 12 : 6);
          if (!base::EqualsCaseInsensitiveASCII(token, use == FormulaUse::kDisplay ? stored : name)) continue;
          result += use == FormulaUse::kDisplay ? name : stored;
          rewritten = true;
          break;
        }
        if (rewritten) continue;
      }
      if (use == FormulaUse::kStorage) {
        result.append(token);
        continue;
      }
      auto ref = FormulaReference::Parse(token);
      if (ref && next != '!' && next != '[' && (after == formula.size() || formula[after] != '(')) {
        if (after < formula.size() && formula[after] == ':') {
          const size_t last_start = skip_space(after + 1);
          size_t end = token_end(last_start);
          if (end < formula.size() && formula[end] == '!') {
            // Both tokens qualify a three-dimensional sheet reference.
            i = end;
            result.append(formula.substr(start, i - start));
            continue;
          }
          auto last = FormulaReference::Parse(formula.substr(last_start, end - last_start));
          if (ref->kind != RefKind::kCell && last && ref->kind == last->kind) {
            result += shift(*ref);
            result.append(formula.substr(i, last_start - i));
            result += shift(*last);
            i = end;
            continue;
          }
        }
        if (ref->kind == RefKind::kCell) {
          result += shift(*ref);
          continue;
        }
      }
    }
    result.append(formula.substr(start, i - start));
  }
  result.append(single_ends.size(), ')');
  return result;
}
}  // namespace


base::ScopedClosureRunner ProfileSheetFormulas(const char* phase) {
  static const bool enabled = base::CommandLine::InitializedForCurrentProcess() &&
      base::CommandLine::ForCurrentProcess()->HasSwitch("profile-sheet-formulas");
  if (!enabled) return {};
  return base::ScopedClosureRunner(base::BindOnce([](const char* phase, uint64_t parses, uint64_t evaluations, uint64_t candidates,
                                                      uint64_t rule_parses, uint64_t rule_evaluations, uint64_t scans, uint64_t blocks, uint64_t local, uint64_t general, base::TimeTicks start) {
    LOG(INFO) << "Sheet formula profile " << phase << " parses=" << formula_parses - parses
              << " evaluations=" << formula_evaluations - evaluations
              << " calculation_candidates=" << calculation_candidates - candidates
              << " conditional_parses=" << conditional_parses - rule_parses
              << " conditional_evaluations=" << conditional_evaluations - rule_evaluations
              << " lookup_scans=" << lookup_scans - scans << " lookup_blocks=" << lookup_blocks_scanned - blocks
              << " indirect_local=" << indirect_local - local << " indirect_general=" << indirect_general - general
              << " elapsed_us=" << (base::TimeTicks::Now() - start).InMicroseconds();
  }, phase, formula_parses, formula_evaluations, calculation_candidates, conditional_parses, conditional_evaluations, lookup_scans, lookup_blocks_scanned, indirect_local, indirect_general, base::TimeTicks::Now()));
}

std::string CopyColumnFormula(std::string_view expression, CellAddress origin, CellAddress target) {
  return RewriteFormula(expression, origin, target, FormulaUse::kCopy);
}

std::u16string DisplayCellFormula(std::string_view expression) {
  // Most ordinary formulas can keep their original spelling verbatim.
  if (expression.find('_') == expression.npos) return u"=" + base::UTF8ToUTF16(expression);
  const auto lower = base::ToLowerASCII(expression);
  if (!lower.contains("_xlfn."))
    return u"=" + base::UTF8ToUTF16(expression);
  return base::UTF8ToUTF16(RewriteFormula(expression, {}, {}, FormulaUse::kDisplay));
}

const SheetTable* OfficeDocument::TableToExtend(size_t sheet, CellAddress selection) const {
  if (sheet >= sheet_locked.size() || sheet_locked[sheet] || worksheet_styles[sheet].protected_contents) return nullptr;
  for (const auto& [name, table] : sheet_tables) {
    if (table.sheet != sheet || !table.range.Contains(selection) || table.range.last.row >= 1048576) continue;
    const int row = table.range.last.row + 1;
    auto overlaps = [&](const CellRange& r) {
      return r.first.row <= row && row - table.totals <= r.last.row && r.first.column <= table.range.last.column &&
             table.range.first.column <= r.last.column;
    };
    const auto& styles = worksheet_styles[sheet];
    if (std::ranges::any_of(sheet_tables, [&](const auto& item) { return &item.second != &table && item.second.sheet == sheet && overlaps(item.second.range); }) ||
        std::ranges::any_of(styles.merges, overlaps) || std::ranges::any_of(reserved_cells[sheet], [&](const CellRange& r) {
          if (!overlaps(r)) return false;
          auto total = table.total_columns.find(r.first.column);
          return !(r.first == r.last && r.first.row == table.range.last.row && total != table.total_columns.end() &&
                   total->second.formula && total->second.formula->array && !styles.data_tables.contains(r.first));
        }) ||
        std::ranges::any_of(styles.pivots, [&](const auto& p) { return overlaps(p.result); })) return nullptr;
    if (table.totals) {
      auto note = styles.notes.lower_bound({row - 1, table.range.first.column});
      if (note != styles.notes.end() && note->first.row == row - 1 && table.range.Contains(note->first)) return nullptr;
    }
    return &table;
  }
  return nullptr;
}

template <typename Char>
static std::optional<CellAddress> ParseCellAddress(std::basic_string_view<Char> text, bool allow_lowercase) {
  int column = 0, row = 0;
  size_t n = 0;
  while (n < text.size() && base::IsAsciiAlpha(text[n])) {
    if (n == 3 || (!allow_lowercase && base::IsAsciiLower(text[n]))) return {};
    column = column * 26 + base::ToUpperASCII(text[n++]) - 'A' + 1;
  }
  text.remove_prefix(n);
  if (!column || column > 16384 || text.empty() || text.front() == '0') return {};
  for (Char digit : text) {
    if (!base::IsAsciiDigit(digit)) return {};
    row = row * 10 + digit - '0';
    if (row > 1048576) return {};
  }
  return CellAddress{row, column - 1};
}

std::optional<CellAddress> CellAddress::Parse(std::string_view text, bool allow_lowercase) {
  return ParseCellAddress(text, allow_lowercase);
}

std::string CellAddress::Name() const {
  std::string letters;
  for (int i = column + 1; i > 0; i = (i - 1) / 26) letters += char('A' + (i - 1) % 26);
  std::ranges::reverse(letters);
  return letters + base::NumberToString(row);
}

std::optional<CellRange> CellRange::Parse(std::string_view text) {
  size_t colon = text.find(':');
  auto a = CellAddress::Parse(text.substr(0, colon));
  auto b = colon == text.npos ? a : CellAddress::Parse(text.substr(colon + 1));
  if (!a || !b || a->row > b->row || a->column > b->column) return {};
  return CellRange{*a, *b};
}

bool CellRange::IsValid() const {
  return first.row >= 1 && first.row <= last.row && last.row <= 1048576 &&
         first.column >= 0 && first.column <= last.column && last.column < 16384;
}

std::chrono::year_month_day ExcelCalendarDate(double serial, bool date1904) {
  using namespace std::chrono;
  const auto epoch = date1904 ? year(1904)/1/1 : year(1899)/12/31;
  return year_month_day(sys_days(epoch) + days(int(serial) - (!date1904 && serial >= 60)));
}

std::optional<std::string> ExcelTimestamp(double serial, bool date1904) {
  using namespace std::chrono;
  if (!std::isfinite(serial) || serial < 0 || serial >= (date1904 ? 2957004. : 2958466.) ||
      (!date1904 && int(serial) == 60)) return {};
  const auto fraction = nanoseconds(std::llround((serial - std::floor(serial)) * 86400000000000.));
  const auto carry = floor<days>(fraction);
  const year_month_day date(sys_days(ExcelCalendarDate(serial, date1904)) + carry);
  if (int(date.year()) > 9999) return {};
  const hh_mm_ss clock(fraction - carry);
  return base::StringPrintf("%04d-%02u-%02uT%02d:%02d:%02d.%09d", int(date.year()), unsigned(date.month()),
      unsigned(date.day()), int(clock.hours().count()), int(clock.minutes().count()), int(clock.seconds().count()),
      int(clock.subseconds().count()));
}

// Keep the original ISO representation for editing and serialization. Only
// calculations and display need the workbook's numeric day count.
std::optional<double> ExcelDateSerial(std::string_view iso, bool date1904) {
  auto digits = [&](size_t offset, size_t count) -> int {
    if (offset + count > iso.size()) return -1;
    const auto part = iso.substr(offset, count);
    int value;
    return part.find_first_not_of("0123456789") == part.npos && base::StringToInt(part, &value) ? value : -1;
  };
  if (iso.size() < 10 || iso[4] != '-' || iso[7] != '-') return {};
  int y = digits(0, 4), m = digits(5, 2), d = digits(8, 2);
  using namespace std::chrono;
  if (y < 1 || m < 1 || d < 1) return {};
  const auto date = year(y) / m / d;
  if (!date.ok()) return {};
  double seconds = 0;
  size_t pos = 10;
  if (pos < iso.size() && iso[pos] == 'T') {
    int h = digits(11, 2), min = digits(14, 2), sec = digits(17, 2);
    if (iso.size() < 19 || iso[13] != ':' || iso[16] != ':' ||
        h < 0 || h > 24 || min < 0 || min > 59 || sec < 0 || sec > 59) return {};
    pos = 19;
    double fraction = 0;
    if (pos < iso.size() && iso[pos] == '.') {
      size_t first = ++pos;
      while (pos < iso.size() && base::IsAsciiDigit(iso[pos])) ++pos;
      if (pos == first || !base::StringToDouble(iso.substr(first - 1, pos - first + 1), &fraction)) return {};
    }
    if (h == 24 && (min || sec || fraction)) return {};
    seconds = h * 3600 + min * 60 + sec + fraction;
  }
  auto zone = iso.substr(pos);
  if (!zone.empty() && zone != "Z") {
    if (zone.size() != 6 || (zone[0] != '+' && zone[0] != '-') || zone[3] != ':') return {};
    int h = digits(pos + 1, 2), min = digits(pos + 4, 2);
    if (h < 0 || h > 14 || min < 0 || min > 59 || (h == 14 && min)) return {};
    seconds -= (zone[0] == '+' ? 1 : -1) * (h * 3600 + min * 60);
  }
  const auto epoch = date1904 ? year(1904) / 1 / 1 : year(1899) / 12 / 31;
  double serial = (sys_days(date) - sys_days(epoch)).count() + seconds / 86400.;
  if (!date1904 && serial >= 60) ++serial;
  return serial;
}

std::optional<double> ParseSheetNumber(std::string_view text) {
  double number;
  if (text.empty() || text.find_first_not_of("+-0123456789.Ee") != text.npos ||
      !base::StringToDouble(text, &number) || !std::isfinite(number)) return {};
  return number;
}

CellAddress CellBoundReference::Resolve(CellAddress origin, CellAddress target) const {
  return {address.row + (fixed_row ? 0 : target.row - origin.row),
          address.column + (fixed_column ? 0 : target.column - origin.column)};
}

std::optional<CellRange> CellValidation::ListSource::Resolve(CellAddress origin, CellAddress target) const {
  const auto a = first.Resolve(origin, target), b = last.Resolve(origin, target);
  CellRange range{{std::min(a.row, b.row), std::min(a.column, b.column)},
                  {std::max(a.row, b.row), std::max(a.column, b.column)}};
  return range.IsValid() ? std::optional(range) : std::nullopt;
}

std::optional<CellBoundReference> CellBoundReference::Parse(std::string_view token) {
  if (token.starts_with('=')) token.remove_prefix(1);
  auto ref = FormulaReference::Parse(token);
  if (!ref || ref->kind != RefKind::kCell) return {};
  return CellBoundReference{ref->cell, ref->fixed_row, ref->fixed_column};
}

bool CellRange::Contains(CellAddress c) const {
  return c.row >= first.row && c.row <= last.row && c.column >= first.column && c.column <= last.column;
}

std::optional<double> FormulaResult::Number() const {
  if (const auto* number = std::get_if<double>(&value)) return *number;
  return {};
}

std::optional<SheetOperand> FormulaResult::Operand() const {
  if (auto n = Number()) return *n;
  if (auto* text = std::get_if<std::u16string>(&value)) return *text;
  if (auto* flag = std::get_if<bool>(&value)) return *flag;
  return {};
}

std::string FormulaResult::Serialize() const {
  if (auto* text = std::get_if<std::u16string>(&value)) return base::UTF16ToUTF8(*text);
  if (auto* flag = std::get_if<bool>(&value)) return *flag ? "1" : "0";
  if (auto n = Number()) return base::NumberToString(*n);
  return std::get<std::string>(value);
}

std::string SheetCommand::StorageFormula() const {
  return RewriteFormula(Formula(), {}, {}, FormulaUse::kStorage);
}

bool SheetCommand::MaySpill() const {
  if (operation == Aggregate::kScan || operation == Aggregate::kMap || operation == Aggregate::kByRow || operation == Aggregate::kByCol || operation == Aggregate::kMmult) return true;
  if (operation == Aggregate::kIsRef) return false;
  if (operation == Aggregate::kLetVariable) return variable_may_spill;
  if ((operation == Aggregate::kLet || operation == Aggregate::kReduce) && !arguments.empty())
    return std::get<Subexpression>(arguments.back())->MaySpill();
  if ((operation == Aggregate::kVLookup || operation == Aggregate::kHLookup) && !arguments.empty()) {
    if (auto* literal = std::get_if<ArrayArgument>(&arguments.front())) return (*literal)->cells.size() > 1;
    const auto* key = std::get_if<Subexpression>(&arguments.front());
    return key && (*key)->MaySpill();
  }
  if (operation == Aggregate::kIsFormula && arguments.size() == 1) {
    if (auto* ref = std::get_if<RangeArgument>(&arguments.front())) return ref->spill_anchor || ref->cells.first != ref->cells.last;
    return std::holds_alternative<Subexpression>(arguments.front());
  }
  if (operation == Aggregate::kRow || operation == Aggregate::kColumn) {
    if (arguments.empty()) return false;
    const auto* ref = std::get_if<RangeArgument>(&arguments.front());
    return ref ? ref->spill_anchor || (operation == Aggregate::kRow ? ref->cells.Height() : ref->cells.Width()) > 1 :
                 std::holds_alternative<Subexpression>(arguments.front());
  }
  if (operation == Aggregate::kRegexExtract) return arguments.size() >= 3;
  if (operation == Aggregate::kFrequency || operation == Aggregate::kToRow || operation == Aggregate::kExpand || operation == Aggregate::kWrapRows || operation == Aggregate::kWrapCols || operation == Aggregate::kToCol || operation == Aggregate::kChooseRows || operation == Aggregate::kChooseCols || operation == Aggregate::kTranspose || operation == Aggregate::kSort || operation == Aggregate::kSortBy || operation == Aggregate::kTake || operation == Aggregate::kDrop || operation == Aggregate::kHStack || operation == Aggregate::kVStack || operation == Aggregate::kTextSplit || operation == Aggregate::kRandArray || operation == Aggregate::kSequence || operation == Aggregate::kUnique || operation == Aggregate::kFilter || operation == Aggregate::kIndex || operation == Aggregate::kXLookup || operation == Aggregate::kIndirect || operation == Aggregate::kOffset || operation == Aggregate::kRange)
    return true;
  if (!IsElementwiseMath(operation) && !IsTypePredicate(operation) && !IsTextConversion(operation) && operation != Aggregate::kArithmetic && operation != Aggregate::kIfError && operation != Aggregate::kIfNa && operation != Aggregate::kIf && operation != Aggregate::kIfs && operation != Aggregate::kChoose && operation != Aggregate::kSwitch) return false;
  for (const auto& arg : arguments) {
    if (auto* literal = std::get_if<ArrayArgument>(&arg); literal && (*literal)->cells.size() > 1) return true;
    if (auto* ref = std::get_if<RangeArgument>(&arg); ref && (ref->spill_anchor || ref->cells.first != ref->cells.last))
      return true;
    if (auto* nested = std::get_if<Subexpression>(&arg); nested && (*nested)->MaySpill()) return true;
  }
  return false;
}

std::string SheetCommand::Formula() const {
  if (!expression.empty()) return expression;
  std::string function;
  switch (operation) {
    case Aggregate::kExact:
    case Aggregate::kUpper:
    case Aggregate::kLower:
    case Aggregate::kDateValue:
    case Aggregate::kTimeValue:
    case Aggregate::kTextValue:
    case Aggregate::kNumberValue:
    case Aggregate::kDatabaseSum:
    case Aggregate::kDatabaseGet:
    case Aggregate::kDatabaseCountA:
    case Aggregate::kDatabaseAverage:
    case Aggregate::kDatabaseCount:
    case Aggregate::kMmult:
    case Aggregate::kSumProduct:
    case Aggregate::kAnd:
    case Aggregate::kOr:
    case Aggregate::kLen:
    case Aggregate::kLookup:
    case Aggregate::kXLookup:
    case Aggregate::kIndex:
    case Aggregate::kXMatch:
    case Aggregate::kMatch:
    case Aggregate::kToRow:
    case Aggregate::kToCol:
    case Aggregate::kExpand:
    case Aggregate::kWrapRows:
    case Aggregate::kWrapCols:
    case Aggregate::kTextBefore:
    case Aggregate::kTextAfter:
    case Aggregate::kChooseRows:
    case Aggregate::kChooseCols:
    case Aggregate::kTranspose:
    case Aggregate::kGetPivotData:
    case Aggregate::kTake:
    case Aggregate::kDrop:
    case Aggregate::kRows:
    case Aggregate::kColumns:
    case Aggregate::kHStack:
    case Aggregate::kVStack:
    case Aggregate::kTextSplit:
    case Aggregate::kRandArray:
    case Aggregate::kSequence:
    case Aggregate::kSortBy:
    case Aggregate::kSort:
    case Aggregate::kUnique:
    case Aggregate::kFilter:
    case Aggregate::kHLookup:
    case Aggregate::kVLookup:
    case Aggregate::kColumn:
    case Aggregate::kRow:
    case Aggregate::kIndexAreas:
    case Aggregate::kRange:
    case Aggregate::kOffset:
    case Aggregate::kIndirect:
    case Aggregate::kToday:
    case Aggregate::kNow:
    case Aggregate::kWeekday:
    case Aggregate::kWeekNum:
    case Aggregate::kIsoWeekNum:
    case Aggregate::kSubstitute:
    case Aggregate::kDay:
    case Aggregate::kWorkday:
    case Aggregate::kNetworkdays:
    case Aggregate::kWorkdayIntl:
    case Aggregate::kNetworkdaysIntl:
    case Aggregate::kEDate:
    case Aggregate::kDateDif:
    case Aggregate::kSheet:
    case Aggregate::kSheets:
    case Aggregate::kCorrel:
    case Aggregate::kDays:
    case Aggregate::kCeilingMath:
    case Aggregate::kMRound:
    case Aggregate::kPower:
    case Aggregate::kIsOdd:
    case Aggregate::kIsEven:
    case Aggregate::kSqrt:
    case Aggregate::kFloorMath:
    case Aggregate::kDays360:
    case Aggregate::kYearFrac:
    case Aggregate::kEoMonth:
    case Aggregate::kTime:
    case Aggregate::kHour:
    case Aggregate::kMinute:
    case Aggregate::kSecond:
    case Aggregate::kDate:
    case Aggregate::kMonth:
    case Aggregate::kYear:
    case Aggregate::kLeft:
    case Aggregate::kRight:
    case Aggregate::kMid:
    case Aggregate::kReplace:
    case Aggregate::kRegexReplace:
    case Aggregate::kRegexExtract:
    case Aggregate::kSingle:
    case Aggregate::kRegexTest:
    case Aggregate::kSearch:
    case Aggregate::kFind:
    case Aggregate::kHyperlink:
    case Aggregate::kTrim:
    case Aggregate::kPhonetic:
    case Aggregate::kFrequency:
    case Aggregate::kIsFormula:
    case Aggregate::kRankEq:
    case Aggregate::kRankAvg:
    case Aggregate::kPercentRankInc:
    case Aggregate::kPercentRankExc:
    case Aggregate::kFormulaText:
    case Aggregate::kIsBlank:
    case Aggregate::kIsNumber:
    case Aggregate::kIsRef:
    case Aggregate::kIsLogical:
    case Aggregate::kIsNonText:
    case Aggregate::kIsText:
    case Aggregate::kIsErr:
    case Aggregate::kErrorType:
    case Aggregate::kIsError:
    case Aggregate::kIsNa:
    case Aggregate::kNot:
    case Aggregate::kSubtotal:
    case Aggregate::kAggregate:
    case Aggregate::kLet:
    case Aggregate::kScan:
    case Aggregate::kReduce:
    case Aggregate::kMirr:
    case Aggregate::kMap:
    case Aggregate::kByCol:
    case Aggregate::kNpv:
    case Aggregate::kIrr:
    case Aggregate::kXnpv:
    case Aggregate::kXirr:
    case Aggregate::kByRow:
    case Aggregate::kLetVariable:
    case Aggregate::kConcat:
    case Aggregate::kTextJoin:
    case Aggregate::kIfs:
    case Aggregate::kChoose:
    case Aggregate::kSwitch:
    case Aggregate::kIf:
    case Aggregate::kCountIf:
    case Aggregate::kCountBlank:
    case Aggregate::kAverageIf:
    case Aggregate::kMaxIfs:
    case Aggregate::kMinIfs:
    case Aggregate::kAverageIfs:
    case Aggregate::kCountIfs:
    case Aggregate::kSumIfs:
    case Aggregate::kSumIf:
    case Aggregate::kPv:
    case Aggregate::kFv:
    case Aggregate::kRand:
    case Aggregate::kRandBetween:
    case Aggregate::kRate:
    case Aggregate::kNper:
    case Aggregate::kPmt:
    case Aggregate::kIpmt:
    case Aggregate::kPpmt:
    case Aggregate::kMod:
    case Aggregate::kText:
    case Aggregate::kAbs:
    case Aggregate::kSign:
    case Aggregate::kRoundUp:
    case Aggregate::kRoundDown:
    case Aggregate::kInt:
    case Aggregate::kTrunc:
    case Aggregate::kRound:
    case Aggregate::kQuartileInc:
    case Aggregate::kQuartileExc:
    case Aggregate::kPercentileInc:
    case Aggregate::kPercentileExc:
    case Aggregate::kLarge:
    case Aggregate::kSmall:
    case Aggregate::kIfNa:
    case Aggregate::kIfError:
    case Aggregate::kArithmetic:
    case Aggregate::kUnevaluated: return expression;
    case Aggregate::kProduct: function = "PRODUCT"; break;
    case Aggregate::kSum: function = "SUM"; break;
    case Aggregate::kStdevS: function = "STDEV.S"; break;
    case Aggregate::kStdevP: function = "STDEV.P"; break;
    case Aggregate::kVarS: function = "VAR.S"; break;
    case Aggregate::kVarP: function = "VAR.P"; break;
    case Aggregate::kMedian: function = "MEDIAN"; break;
    case Aggregate::kAverage: function = "AVERAGE"; break;
    case Aggregate::kMin: function = "MIN"; break;
    case Aggregate::kMax: function = "MAX"; break;
    case Aggregate::kCountA: function = "COUNTA"; break;
    case Aggregate::kCount: function = "COUNT"; break;
  }
  return function + "(" + range.first.Name() + ":" + range.last.Name() + ")";
}

bool OfficeDocument::HasQuotePrefix(const Block& cell) const {
  return !cell.runs.empty() && cell.runs.front().quote_prefix.value_or(cell_styles[cell.cell_style].quote_prefix);
}

std::u16string OfficeDocument::CellEntryText(const Block& cell) const {
  auto text = cell.Text();
  if (HasQuotePrefix(cell)) text.insert(text.begin(), u'\'');
  return text;
}

std::u16string OfficeDocument::FormulaTooltip(const Block& cell) const {
  if (worksheet_styles[cell.section].protected_contents && cell_styles[cell.cell_style].hidden) return {};
  if (EnteredFormula(cell)) return cell.Text();
  if ((!cell.runs.empty() && cell.runs.front().input_type) || (cell.original_formula_value && !cell.HasStoredFormula())) return {};
  if (!cell.shared_formula_id || !cell.formula_text.empty()) return cell.formula_text;
  const auto& formulas = worksheet_styles[cell.section].shared_formulas;
  const auto found = formulas.find(*cell.shared_formula_id);
  const CellAddress address{cell.row, cell.column};
  if (found == formulas.end() || !found->second.range.Contains(address)) return {};
  const auto& formula = found->second;
  if (formula.master == address) return DisplayCellFormula(formula.expression);
  return base::UTF8ToUTF16(RewriteFormula(formula.expression, formula.master, address, FormulaUse::kDisplay));
}

bool OfficeDocument::CurrentFormulaCache(const Block& cell) const {
  if (!cell.HasStoredFormula() || !cell.formula_cache) return false;
  if (opened_formula_results_.contains(cell.source_index)) return false;
  if (manual_calculation) return true;
  if (cell.calculate_always) return false;
  if (cell.sheet_formula) return cell.sheet_formula->revision == CellValueRevision();
  return !WorkbookRequestsCalculation() && !worksheet_styles[cell.section].recalc_on_load &&
      (CellValueRevision() == 0 || !FormulaNeedsCalculation(cell));
}

namespace {
std::optional<CellRange> FunctionRange(std::string_view arg, unsigned char* axes = nullptr) {
  auto colon = arg.find(':');
  auto first = FormulaReference::Parse(base::TrimWhitespaceASCII(arg.substr(0, colon), base::TRIM_ALL));
  auto last = colon == arg.npos ? first : FormulaReference::Parse(base::TrimWhitespaceASCII(arg.substr(colon + 1), base::TRIM_ALL));
  if (!first || !last || first->kind != last->kind || (colon == arg.npos && first->kind != RefKind::kCell))
    return {};
  CellRange range{{std::min(first->cell.row, last->cell.row), std::min(first->cell.column, last->cell.column)},
                  {std::max(first->cell.row, last->cell.row), std::max(first->cell.column, last->cell.column)}};
  if (axes) {
    using Ref = SheetCommand::RangeArgument;
    const bool rows = first->kind != RefKind::kColumn, columns = first->kind != RefKind::kRow;
    const bool reverse_rows = first->cell.row > last->cell.row;
    const bool reverse_cols = first->cell.column > last->cell.column;
    *axes = (rows && !(reverse_rows ? last : first)->fixed_row ? Ref::kFirstRow : 0) |
            (rows && !(reverse_rows ? first : last)->fixed_row ? Ref::kLastRow : 0) |
            (columns && !(reverse_cols ? last : first)->fixed_column ? Ref::kFirstColumn : 0) |
            (columns && !(reverse_cols ? first : last)->fixed_column ? Ref::kLastColumn : 0);
  }
  if (first->kind == RefKind::kRow) range.last.column = 16383;
  if (first->kind == RefKind::kColumn) range.last.row = 1048576;
  return range.IsValid() ? std::optional(range) : std::nullopt;
}

struct SheetSpan {
  std::u16string first, last;
  CellRange cells;
  unsigned char axes = 0;
};

std::optional<SheetSpan> ParseSheetSpan(std::string_view text, bool copy_references) {
  const auto bang = text.rfind('!');
  if (bang == text.npos || text.find(':') >= bang) return {};
  auto qualifier = text.substr(0, bang);
  if (qualifier.starts_with('\'') && qualifier.ends_with('\'') && !qualifier.contains("':'")) {
    qualifier.remove_prefix(1);
    qualifier.remove_suffix(1);
  }
  auto sheet_name = [](std::string_view value) {
    if (value.size() >= 2 && value.front() == '\'' && value.back() == '\'') value = value.substr(1, value.size() - 2);
    std::string name(value);
    base::ReplaceSubstringsAfterOffset(&name, 0, "''", "'");
    return base::i18n::FoldCase(base::UTF8ToUTF16(name));
  };
  unsigned char axes = 0;
  auto range = FunctionRange(text.substr(bang + 1), copy_references ? &axes : nullptr);
  const auto colon = qualifier.find(':');
  if (!range || colon == qualifier.npos || !colon || colon + 1 >= qualifier.size()) return {};
  return SheetSpan{sheet_name(qualifier.substr(0, colon)), sheet_name(qualifier.substr(colon + 1)), *range, axes};
}

// Expand a 3-D aggregate into the same per-sheet ranges the evaluator and
// dependency index already consume. Workbook order includes hidden sheets.
bool AppendSheetSpan(SheetCommand& call, std::string_view text, const OfficeDocument& doc, bool copy_references) {
  const auto op = call.operation;
  if (op != Aggregate::kProduct && op != Aggregate::kSum && op != Aggregate::kAverage && op != Aggregate::kCount &&
      op != Aggregate::kCountA && op != Aggregate::kMin && op != Aggregate::kMax &&
      op != Aggregate::kStdevS && op != Aggregate::kStdevP && op != Aggregate::kVarS && op != Aggregate::kVarP) return false;
  auto span = ParseSheetSpan(text, copy_references);
  if (!span) return false;
  const auto first = doc.sheet_by_name.find(span->first), last = doc.sheet_by_name.find(span->last);
  if (first == doc.sheet_by_name.end() || last == doc.sheet_by_name.end()) return false;
  const auto [lo, hi] = std::minmax(first->second, last->second);
  if (hi - lo + 1 > kMaxDocumentBlocks - call.arguments.size()) return false;
  std::vector<size_t> members;
  for (const auto& entry : doc.sheet_by_name)
    if (entry.second >= lo && entry.second <= hi) members.push_back(entry.second);
  std::ranges::sort(members);
  for (size_t section : members)
    call.arguments.emplace_back(SheetCommand::RangeArgument{section, span->cells, 0, false, false, span->axes});
  return true;
}

std::optional<CellRange> IndirectR1C1(std::string_view text, CellAddress origin) {
  auto component = [&](char marker, int current, int limit) -> std::optional<int> {
    if (text.empty() || base::ToUpperASCII(text.front()) != marker) return {};
    text.remove_prefix(1);
    int64_t value = current;
    if (text.starts_with('[')) {
      size_t close = text.find(']');
      int delta;
      if (close == text.npos || !base::StringToInt(text.substr(1, close - 1), &delta) || current < 1) return {};
      value += delta;
      text.remove_prefix(close + 1);
    } else if (!text.empty() && base::IsAsciiDigit(text.front())) {
      size_t end = text.find_first_not_of("0123456789");
      if (!base::StringToInt64(text.substr(0, end), &value)) return {};
      text.remove_prefix(end == text.npos ? text.size() : end);
    }
    if (value < 1 || value > limit) return {};
    return static_cast<int>(value);
  };
  const char axis = text.empty() ? 0 : base::ToUpperASCII(text.front());
  if (axis == 'C' || (axis == 'R' && text.find_first_of("Cc") == text.npos)) {
    const bool row = axis == 'R';
    auto index = [&] { return component(axis, row ? origin.row : origin.column + 1, row ? 1048576 : 16384); };
    auto first = index();
    if (!first) return {};
    auto last = first;
    if (text.starts_with(':')) {
      text.remove_prefix(1);
      last = index();
    }
    if (!last || !text.empty()) return {};
    auto [low, high] = std::minmax(*first, *last);
    return row ? CellRange{{low, 0}, {high, 16383}} : CellRange{{1, low - 1}, {1048576, high - 1}};
  }
  auto cell = [&]() -> std::optional<CellAddress> {
    auto row = component('R', origin.row, 1048576);
    auto col = component('C', origin.column + 1, 16384);
    if (!row || !col) return {};
    return CellAddress{*row, *col - 1};
  };
  auto first = cell();
  if (!first) return {};
  auto last = first;
  if (text.starts_with(':')) {
    text.remove_prefix(1);
    last = cell();
  }
  if (!last || !text.empty()) return {};
  return CellRange{{std::min(first->row, last->row), std::min(first->column, last->column)},
                   {std::max(first->row, last->row), std::max(first->column, last->column)}};
}

bool IsRounding(Aggregate operation) {
  return operation == Aggregate::kRound || operation == Aggregate::kRoundUp ||
         operation == Aggregate::kRoundDown || operation == Aggregate::kTrunc || operation == Aggregate::kInt;
}

int VarianceFunction(Aggregate op) {
  switch (op) {
    case Aggregate::kStdevS: return 7;
    case Aggregate::kStdevP: return 8;
    case Aggregate::kVarS: return 10;
    case Aggregate::kVarP: return 11;
    default: return 0;
  }
}

std::optional<Aggregate> FunctionName(std::string_view name) {
  for (auto [text, op] : {std::pair{"SUM", Aggregate::kSum}, {"SUMPRODUCT", Aggregate::kSumProduct}, {"MMULT", Aggregate::kMmult}, {"AVERAGE", Aggregate::kAverage}, {"MEDIAN", Aggregate::kMedian},
                          {"LOOKUP", Aggregate::kLookup}, {"PRODUCT", Aggregate::kProduct}, {"FREQUENCY", Aggregate::kFrequency}, {"ISFORMULA", Aggregate::kIsFormula}, {"_xlfn.ISFORMULA", Aggregate::kIsFormula},
                          {"RANK", Aggregate::kRankEq}, {"RANK.EQ", Aggregate::kRankEq}, {"_xlfn.RANK.EQ", Aggregate::kRankEq},
                          {"RANK.AVG", Aggregate::kRankAvg}, {"_xlfn.RANK.AVG", Aggregate::kRankAvg},
                          {"PERCENTRANK.INC", Aggregate::kPercentRankInc}, {"_xlfn.PERCENTRANK.INC", Aggregate::kPercentRankInc},
                          {"PERCENTRANK.EXC", Aggregate::kPercentRankExc}, {"_xlfn.PERCENTRANK.EXC", Aggregate::kPercentRankExc},
                          {"QUARTILE.INC", Aggregate::kQuartileInc}, {"_xlfn.QUARTILE.INC", Aggregate::kQuartileInc},
                          {"QUARTILE.EXC", Aggregate::kQuartileExc}, {"_xlfn.QUARTILE.EXC", Aggregate::kQuartileExc},
                          {"PERCENTILE.INC", Aggregate::kPercentileInc}, {"_xlfn.PERCENTILE.INC", Aggregate::kPercentileInc},
                          {"PERCENTILE.EXC", Aggregate::kPercentileExc}, {"_xlfn.PERCENTILE.EXC", Aggregate::kPercentileExc},
                          {"LARGE", Aggregate::kLarge}, {"SMALL", Aggregate::kSmall},
                          {"STDEV", Aggregate::kStdevS}, {"STDEVP", Aggregate::kStdevP},
                          {"VAR", Aggregate::kVarS}, {"VARP", Aggregate::kVarP},
                          {"STDEV.S", Aggregate::kStdevS}, {"_xlfn.STDEV.S", Aggregate::kStdevS},
                          {"STDEV.P", Aggregate::kStdevP}, {"_xlfn.STDEV.P", Aggregate::kStdevP},
                          {"VAR.S", Aggregate::kVarS}, {"_xlfn.VAR.S", Aggregate::kVarS},
                          {"VAR.P", Aggregate::kVarP}, {"_xlfn.VAR.P", Aggregate::kVarP},
                          {"COUNTA", Aggregate::kCountA}, {"COUNT", Aggregate::kCount}, {"MIN", Aggregate::kMin}, {"MAX", Aggregate::kMax},
                          {"TOROW", Aggregate::kToRow}, {"_xlfn.TOROW", Aggregate::kToRow},
                          {"EXPAND", Aggregate::kExpand}, {"_xlfn.EXPAND", Aggregate::kExpand},
                          {"RATE", Aggregate::kRate}, {"NPER", Aggregate::kNper}, {"WRAPROWS", Aggregate::kWrapRows}, {"_xlfn.WRAPROWS", Aggregate::kWrapRows},
                          {"WRAPCOLS", Aggregate::kWrapCols}, {"_xlfn.WRAPCOLS", Aggregate::kWrapCols},
                          {"TEXTBEFORE", Aggregate::kTextBefore}, {"_xlfn.TEXTBEFORE", Aggregate::kTextBefore},
                          {"TEXTAFTER", Aggregate::kTextAfter}, {"_xlfn.TEXTAFTER", Aggregate::kTextAfter},
                          {"TOCOL", Aggregate::kToCol}, {"_xlfn.TOCOL", Aggregate::kToCol},
                          {"CHOOSEROWS", Aggregate::kChooseRows}, {"_xlfn.CHOOSEROWS", Aggregate::kChooseRows},
                          {"CHOOSECOLS", Aggregate::kChooseCols}, {"_xlfn.CHOOSECOLS", Aggregate::kChooseCols}, {"TRANSPOSE", Aggregate::kTranspose}, {"GETPIVOTDATA", Aggregate::kGetPivotData}, {"INDEX", Aggregate::kIndex}, {"MATCH", Aggregate::kMatch}, {"XMATCH", Aggregate::kXMatch}, {"_xlfn.XMATCH", Aggregate::kXMatch}, {"FILTER", Aggregate::kFilter}, {"SORT", Aggregate::kSort}, {"TAKE", Aggregate::kTake}, {"_xlfn.TAKE", Aggregate::kTake}, {"DROP", Aggregate::kDrop}, {"_xlfn.DROP", Aggregate::kDrop}, {"HSTACK", Aggregate::kHStack}, {"_xlfn.HSTACK", Aggregate::kHStack}, {"VSTACK", Aggregate::kVStack}, {"_xlfn.VSTACK", Aggregate::kVStack}, {"SEQUENCE", Aggregate::kSequence}, {"_xlfn.SEQUENCE", Aggregate::kSequence}, {"SORTBY", Aggregate::kSortBy}, {"_xlfn.SORTBY", Aggregate::kSortBy}, {"_xlfn._xlws.SORT", Aggregate::kSort}, {"UNIQUE", Aggregate::kUnique}, {"_xlfn.UNIQUE", Aggregate::kUnique},
                          {"_xlfn._xlws.FILTER", Aggregate::kFilter}, {"HLOOKUP", Aggregate::kHLookup}, {"VLOOKUP", Aggregate::kVLookup}, {"XLOOKUP", Aggregate::kXLookup}, {"_xlfn.XLOOKUP", Aggregate::kXLookup}, {"ROWS", Aggregate::kRows}, {"COLUMNS", Aggregate::kColumns}, {"ROW", Aggregate::kRow}, {"COLUMN", Aggregate::kColumn}, {"INDIRECT", Aggregate::kIndirect}, {"OFFSET", Aggregate::kOffset},
                          {"WORKDAY", Aggregate::kWorkday}, {"NETWORKDAYS", Aggregate::kNetworkdays}, {"WORKDAY.INTL", Aggregate::kWorkdayIntl}, {"NETWORKDAYS.INTL", Aggregate::kNetworkdaysIntl}, {"_xlfn.WORKDAY.INTL", Aggregate::kWorkdayIntl}, {"_xlfn.NETWORKDAYS.INTL", Aggregate::kNetworkdaysIntl}, {"TODAY", Aggregate::kToday}, {"NOW", Aggregate::kNow}, {"DATE", Aggregate::kDate},
                          {"TIME", Aggregate::kTime}, {"HOUR", Aggregate::kHour}, {"MINUTE", Aggregate::kMinute}, {"SECOND", Aggregate::kSecond}, {"EDATE", Aggregate::kEDate}, {"EOMONTH", Aggregate::kEoMonth}, {"SHEET", Aggregate::kSheet}, {"_xlfn.SHEET", Aggregate::kSheet}, {"SHEETS", Aggregate::kSheets}, {"_xlfn.SHEETS", Aggregate::kSheets},
                          {"CORREL", Aggregate::kCorrel}, {"DATEDIF", Aggregate::kDateDif}, {"DAYS", Aggregate::kDays}, {"_xlfn.DAYS", Aggregate::kDays}, {"FLOOR.MATH", Aggregate::kFloorMath}, {"_xlfn.FLOOR.MATH", Aggregate::kFloorMath}, {"MROUND", Aggregate::kMRound}, {"POWER", Aggregate::kPower}, {"SQRT", Aggregate::kSqrt}, {"CEILING.MATH", Aggregate::kCeilingMath}, {"_xlfn.CEILING.MATH", Aggregate::kCeilingMath}, {"DAYS360", Aggregate::kDays360}, {"YEARFRAC", Aggregate::kYearFrac}, {"WEEKDAY", Aggregate::kWeekday}, {"WEEKNUM", Aggregate::kWeekNum}, {"ISOWEEKNUM", Aggregate::kIsoWeekNum}, {"_xlfn.ISOWEEKNUM", Aggregate::kIsoWeekNum}, {"SUBSTITUTE", Aggregate::kSubstitute}, {"DAY", Aggregate::kDay}, {"MONTH", Aggregate::kMonth}, {"YEAR", Aggregate::kYear},
                          {"TEXTSPLIT", Aggregate::kTextSplit}, {"_xlfn.TEXTSPLIT", Aggregate::kTextSplit},
                          {"CONCAT", Aggregate::kConcat}, {"_xlfn.CONCAT", Aggregate::kConcat}, {"TEXTJOIN", Aggregate::kTextJoin}, {"_xlfn.TEXTJOIN", Aggregate::kTextJoin},
                          {"SCAN", Aggregate::kScan}, {"_xlfn.SCAN", Aggregate::kScan}, {"REDUCE", Aggregate::kReduce}, {"_xlfn.REDUCE", Aggregate::kReduce},
                          {"MIRR", Aggregate::kMirr}, {"MAP", Aggregate::kMap}, {"_xlfn.MAP", Aggregate::kMap}, {"BYCOL", Aggregate::kByCol}, {"_xlfn.BYCOL", Aggregate::kByCol}, {"IRR", Aggregate::kIrr}, {"NPV", Aggregate::kNpv}, {"XIRR", Aggregate::kXirr}, {"XNPV", Aggregate::kXnpv}, {"BYROW", Aggregate::kByRow}, {"_xlfn.BYROW", Aggregate::kByRow},
                          {"LET", Aggregate::kLet}, {"_xlfn.LET", Aggregate::kLet},
                          {"AGGREGATE", Aggregate::kAggregate}, {"_xlfn.AGGREGATE", Aggregate::kAggregate},
                          {"TEXT", Aggregate::kText}, {"LEFT", Aggregate::kLeft}, {"RIGHT", Aggregate::kRight}, {"MID", Aggregate::kMid}, {"REPLACE", Aggregate::kReplace}, {"_xlfn.SINGLE", Aggregate::kSingle}, {"REGEXREPLACE", Aggregate::kRegexReplace}, {"_xlfn.REGEXREPLACE", Aggregate::kRegexReplace}, {"REGEXEXTRACT", Aggregate::kRegexExtract}, {"_xlfn.REGEXEXTRACT", Aggregate::kRegexExtract}, {"REGEXTEST", Aggregate::kRegexTest}, {"_xlfn.REGEXTEST", Aggregate::kRegexTest}, {"FIND", Aggregate::kFind}, {"SEARCH", Aggregate::kSearch}, {"HYPERLINK", Aggregate::kHyperlink}, {"LEN", Aggregate::kLen}, {"TRIM", Aggregate::kTrim}, {"MOD", Aggregate::kMod}, {"PV", Aggregate::kPv}, {"FV", Aggregate::kFv}, {"RAND", Aggregate::kRand}, {"RANDBETWEEN", Aggregate::kRandBetween}, {"PMT", Aggregate::kPmt}, {"IPMT", Aggregate::kIpmt}, {"PPMT", Aggregate::kPpmt}, {"ABS", Aggregate::kAbs}, {"SIGN", Aggregate::kSign}, {"ROUND", Aggregate::kRound}, {"ROUNDUP", Aggregate::kRoundUp}, {"ROUNDDOWN", Aggregate::kRoundDown}, {"INT", Aggregate::kInt}, {"TRUNC", Aggregate::kTrunc}, {"COUNTBLANK", Aggregate::kCountBlank}, {"AVERAGEIFS", Aggregate::kAverageIfs},
                          {"AVERAGEIF", Aggregate::kAverageIf}, {"COUNTIF", Aggregate::kCountIf}, {"SUMIF", Aggregate::kSumIf},
                          {"MAXIFS", Aggregate::kMaxIfs}, {"_xlfn.MAXIFS", Aggregate::kMaxIfs}, {"MINIFS", Aggregate::kMinIfs}, {"_xlfn.MINIFS", Aggregate::kMinIfs},
                          {"NUMBERVALUE", Aggregate::kNumberValue}, {"_xlfn.NUMBERVALUE", Aggregate::kNumberValue},
                          {"DGET", Aggregate::kDatabaseGet}, {"DATEVALUE", Aggregate::kDateValue}, {"TIMEVALUE", Aggregate::kTimeValue},
                          {"LOWER", Aggregate::kLower}, {"UPPER", Aggregate::kUpper},
                          {"RANDARRAY", Aggregate::kRandArray}, {"_xlfn.RANDARRAY", Aggregate::kRandArray},
                          {"VALUE", Aggregate::kTextValue}, {"EXACT", Aggregate::kExact}, {"DSUM", Aggregate::kDatabaseSum}, {"DAVERAGE", Aggregate::kDatabaseAverage}, {"DCOUNTA", Aggregate::kDatabaseCountA}, {"DCOUNT", Aggregate::kDatabaseCount}, {"SUBTOTAL", Aggregate::kSubtotal}, {"COUNTIFS", Aggregate::kCountIfs}, {"SUMIFS", Aggregate::kSumIfs},
                          {"IFNA", Aggregate::kIfNa}, {"_xlfn.IFNA", Aggregate::kIfNa},
                          {"PHONETIC", Aggregate::kPhonetic}, {"FORMULATEXT", Aggregate::kFormulaText}, {"_xlfn.FORMULATEXT", Aggregate::kFormulaText},
                          {"ISBLANK", Aggregate::kIsBlank}, {"ISEVEN", Aggregate::kIsEven}, {"ISODD", Aggregate::kIsOdd}, {"ISNUMBER", Aggregate::kIsNumber}, {"ISREF", Aggregate::kIsRef}, {"ISLOGICAL", Aggregate::kIsLogical}, {"ISNONTEXT", Aggregate::kIsNonText}, {"ISTEXT", Aggregate::kIsText},
                          {"ERROR.TYPE", Aggregate::kErrorType}, {"ISERR", Aggregate::kIsErr}, {"ISERROR", Aggregate::kIsError}, {"ISNA", Aggregate::kIsNa}, {"AND", Aggregate::kAnd}, {"OR", Aggregate::kOr}, {"NOT", Aggregate::kNot},
                          {"CHOOSE", Aggregate::kChoose}, {"IFS", Aggregate::kIfs}, {"_xlfn.IFS", Aggregate::kIfs}, {"SWITCH", Aggregate::kSwitch}, {"_xlfn.SWITCH", Aggregate::kSwitch}, {"IF", Aggregate::kIf}, {"IFERROR", Aggregate::kIfError}})
    if (base::EqualsCaseInsensitiveASCII(name, text)) return op;
  return {};
}

// Skip a complete structured-reference token, including escaped brackets in headers.
size_t TableTokenLength(std::string_view input) {
  int depth = 0;
  for (size_t i = 0; i < input.size(); ++i) {
    if (input[i] == '\'' && i + 1 < input.size()) ++i;
    else if (input[i] == '[') ++depth;
    else if (input[i] == ']' && --depth == 0) return i + 1;
  }
  return 0;
}

std::optional<SheetCommand::Argument> TableReference(const OfficeDocument& doc, size_t sheet,
    CellAddress origin, std::string_view name, std::string_view spec, CellRange* reusable = nullptr) {
  const SheetTable* table = nullptr;
  if (name.empty()) {
    for (const auto& entry : doc.sheet_tables)
      if (entry.second.sheet == sheet && entry.second.range.Contains(origin)) { table = &entry.second; break; }
  } else {
    auto found = doc.sheet_tables.find(base::i18n::FoldCase(base::UTF8ToUTF16(name)));
    if (found != doc.sheet_tables.end()) table = &found->second;
  }
  if (!table) return {};
  enum Part { kHeaders = 1, kData = 2, kTotals = 4, kAll = 7, kRow = 8 };
  int parts = 0;
  if (!spec.empty()) {
    spec.remove_prefix(1);
    spec.remove_suffix(1);
  }
  if (spec.starts_with('@')) { parts = kRow; spec.remove_prefix(1); }
  CellRange range = table->range;
  bool has_column = false;
  bool column_end = false;
  auto item = [&](std::string_view label) {
    if (label.starts_with('#')) {
      if (column_end) return false;
      if (base::EqualsCaseInsensitiveASCII(label, "#Data")) parts |= kData;
      else if (base::EqualsCaseInsensitiveASCII(label, "#This Row")) parts |= kRow;
      else if (base::EqualsCaseInsensitiveASCII(label, "#Totals")) parts |= kTotals;
      else if (base::EqualsCaseInsensitiveASCII(label, "#Headers")) parts |= kHeaders;
      else if (base::EqualsCaseInsensitiveASCII(label, "#All")) parts |= kAll;
      else return false;
    } else {
      if (has_column != column_end) return false;
      std::string column;
      for (size_t i = 0; i < label.size(); ++i) {
        if (label[i] == '\'' && i + 1 < label.size()) ++i;
        column += label[i];
      }
      auto it = table->columns.find(base::i18n::FoldCase(base::UTF8ToUTF16(column)));
      if (it == table->columns.end()) return false;
      if (!has_column) range.first.column = it->second;
      range.last.column = it->second;
      if (range.first.column > range.last.column) std::swap(range.first.column, range.last.column);
      has_column = true;
    }
    return true;
  };
  if (spec.starts_with('[')) {
    while (!spec.empty()) {
      if (!spec.starts_with('[')) return {};
      size_t n = TableTokenLength(spec);
      if (n < 2 || !item(spec.substr(1, n - 2))) return {};
      spec = base::TrimWhitespaceASCII(spec.substr(n), base::TRIM_LEADING);
      if (spec.empty()) break;
      if (column_end || (spec.front() != ',' && spec.front() != ':')) return {};
      column_end = spec.front() == ':';
      if (column_end && !has_column) return {};
      spec = base::TrimWhitespaceASCII(spec.substr(1), base::TRIM_LEADING);
      if (spec.empty()) return {};
    }
  } else if (!spec.empty() && !item(spec)) return {};
  const bool implicit_column = !parts && has_column && range.first.column == range.last.column &&
      table->sheet == sheet && table->range.Contains(origin);
  if (reusable) {
    // Inside a table both its identity and implicit intersection are stable
    // over the data body. A named #This Row only depends on the row interval.
    if (name.empty() || (!parts && has_column && table->sheet == sheet)) {
      if (!table->range.Contains(origin)) reusable->last.row = 0;
      reusable->first.column = std::max(reusable->first.column, table->range.first.column);
      reusable->last.column = std::min(reusable->last.column, table->range.last.column);
      reusable->first.row = std::max(reusable->first.row, table->range.first.row + table->headers);
      reusable->last.row = std::min(reusable->last.row, table->range.last.row - table->totals);
    }
    if (parts == kRow) {
      reusable->first.row = std::max(reusable->first.row, range.first.row + table->headers);
      reusable->last.row = std::min(reusable->last.row, range.last.row - table->totals);
    }
  }
  if (!parts) parts = kData;
  if (parts == kRow) {
    if (origin.row < range.first.row + table->headers || origin.row > range.last.row - table->totals)
      return SheetCommand::ErrorLiteral{"#VALUE!"};
    range.first.row = range.last.row = origin.row;
  } else if (parts == kHeaders || parts == kTotals) {
    if (parts == kTotals ? !table->totals : !table->headers) return SheetCommand::ErrorLiteral{"#REF!"};
    if (parts == kTotals) range.first.row = range.last.row;
    else range.last.row = range.first.row;
  } else {
    if ((parts & kRow) || !(parts & kData)) return {};
    if (!(parts & kHeaders)) range.first.row += table->headers;
    if (!(parts & kTotals)) range.last.row -= table->totals;
  }
  if (!range.IsValid()) return {};
  return SheetCommand::RangeArgument{table->sheet, range, implicit_column && range.first.row <= origin.row &&
      origin.row <= range.last.row ? origin.row : 0, false, parts == kRow};
}

bool IntersectsAtOrigin(Aggregate op) {
  return IsElementwiseMath(op) || IsTypePredicate(op) || op == Aggregate::kSingle || op == Aggregate::kChoose || op == Aggregate::kIndirect || op == Aggregate::kOffset ||
         op == Aggregate::kRange || op == Aggregate::kIndex || op == Aggregate::kLarge || op == Aggregate::kSmall || op == Aggregate::kPercentileInc || op == Aggregate::kPercentileExc ||
         op == Aggregate::kRankEq || op == Aggregate::kRankAvg || op == Aggregate::kQuartileInc || op == Aggregate::kQuartileExc || op == Aggregate::kPercentRankInc || op == Aggregate::kPercentRankExc;
}

SheetCommand::Subexpression MakeFormulaNode(SheetCommand node) {
  node.needs_reference_origin = IntersectsAtOrigin(node.operation) || (node.operation == Aggregate::kColumn && node.arguments.empty()) || !node.current_row_arguments.empty() ||
      std::ranges::any_of(node.arguments, [&](const auto& arg) {
        if (const auto* range = std::get_if<SheetCommand::RangeArgument>(&arg))
          return range->current_table_row || range->relative_axes || (node.operation == Aggregate::kArithmetic &&
              (range->spill_anchor || range->cells.first != range->cells.last));
        const auto* child = std::get_if<SheetCommand::Subexpression>(&arg);
        return child && (*child)->needs_reference_origin;
      });
  return std::make_shared<SheetCommand>(std::move(node));
}

bool IsComputedRange(const SheetCommand::Argument& argument) {
  const auto* expression = std::get_if<SheetCommand::Subexpression>(&argument);
  return expression && (*expression)->operation == Aggregate::kRange;
}

bool IsRangeChoice(const SheetCommand::Argument& argument) {
  const auto* expression = std::get_if<SheetCommand::Subexpression>(&argument);
  return expression && (*expression)->operation == Aggregate::kChoose;
}

bool RequiresReference(Aggregate function, size_t index) {
  switch (function) {
    case Aggregate::kDatabaseGet:
    case Aggregate::kDatabaseCountA:
    case Aggregate::kDatabaseAverage:
    case Aggregate::kDatabaseCount:
    case Aggregate::kDatabaseSum: return index != 1;
    case Aggregate::kCountBlank: return true;
    case Aggregate::kSubtotal: return index > 0;
    case Aggregate::kCountIf: return index == 0;
    case Aggregate::kAverageIf:
    case Aggregate::kSumIf: return index == 0 || index == 2;
    case Aggregate::kCountIfs: return index % 2 == 0;
    case Aggregate::kSumIfs:
    case Aggregate::kMaxIfs:
    case Aggregate::kMinIfs:
    case Aggregate::kAverageIfs: return !index || index % 2 == 1;
    default: return false;
  }
}

bool ExtendCriteriaRange(SheetCommand::RangeArgument& sum, const SheetCommand::RangeArgument& criteria) {
  sum.cells.last = {sum.cells.first.row + criteria.cells.Height() - 1,
                    sum.cells.first.column + criteria.cells.Width() - 1};
  return sum.cells.IsValid();
}

using LetBindings = std::map<std::u16string, SheetCommand::Argument>;
std::u16string LetIdentifier(std::string_view name) {
  if (base::StartsWith(name, "_xlpm.", base::CompareCase::INSENSITIVE_ASCII)) name.remove_prefix(6);
  return base::i18n::FoldCase(base::UTF8ToUTF16(name));
}

struct NamedFormulaExpansion {
  const LetBindings* locals = nullptr;
  size_t next_slot = 0;
  std::set<const std::string*> active;
  size_t remaining = 65536;
};

SheetCommand::Argument FormulaLiteral(const FormulaResult& entry) {
  if (auto* n = std::get_if<double>(&entry.value)) return *n;
  if (auto* b = std::get_if<bool>(&entry.value)) return *b;
  if (auto* text = std::get_if<std::u16string>(&entry.value)) return base::UTF16ToUTF8(*text);
  return SheetCommand::ErrorLiteral{std::get<std::string>(entry.value)};
}

SheetCommand::ArrayArgument ReadArrayConstant(std::string_view input) {
  if (input.size() < 3 || input.front() != '{' || input.back() != '}') return {};
  input = input.substr(1, input.size() - 2);
  auto array = std::make_shared<SheetCommand::ArrayConstant>();
  int columns = 0;
  for (;;) {
    input = base::TrimWhitespaceASCII(input, base::TRIM_LEADING);
    if (input.starts_with('"')) {
      std::string value;
      input.remove_prefix(1);
      for (;;) {
        auto quote = input.find('"');
        if (quote == input.npos) return {};
        value.append(input.substr(0, quote));
        input.remove_prefix(quote + 1);
        if (!input.starts_with('"')) break;
        value += '"';
        input.remove_prefix(1);
      }
      array->cells.push_back({base::UTF8ToUTF16(value)});
      input = base::TrimWhitespaceASCII(input, base::TRIM_LEADING);
    } else {
      auto token = input.substr(0, input.find_first_of(",;"));
      input.remove_prefix(token.size());
      token = base::TrimWhitespaceASCII(token, base::TRIM_ALL);
      if (auto number = ParseSheetNumber(token)) array->cells.push_back({*number});
      else if (base::EqualsCaseInsensitiveASCII(token, "TRUE")) array->cells.push_back({true});
      else if (base::EqualsCaseInsensitiveASCII(token, "FALSE")) array->cells.push_back({false});
      else {
        auto error = base::ToUpperASCII(token);
        static constexpr std::string_view errors[] = {"#DIV/0!", "#N/A", "#VALUE!", "#REF!", "#NUM!", "#NAME?", "#NULL!", "#CALC!", "#SPILL!", "#GETTING_DATA"};
        if (!std::ranges::contains(errors, error)) return {};
        array->cells.push_back({std::move(error)});
      }
    }
    ++columns;
    if (input.empty() || input.front() == ';') {
      if (array->columns && array->columns != columns) return {};
      array->columns = columns;
      columns = 0;
      if (input.empty()) return array;
    } else if (input.front() != ',') return {};
    input.remove_prefix(1);
  }
}

std::optional<SheetCommand> ParseExpression(std::string_view expression, const OfficeDocument& doc,
                                           size_t sheet, bool comparisons, int nesting, CellAddress origin = {0, 0},
                                           bool range_argument = false, bool array_expression = false, CellRange* reusable = nullptr,
                                           bool copy_references = false, NamedFormulaExpansion* names = nullptr) {
  if (nesting > 64) return {};
  using Op = SheetCommand::Operator;
  struct Token { std::string_view text; int precedence; Op op; };
  static constexpr Token operators[] = {
      {"<>", 1, Op::kNotEqual}, {"<=", 1, Op::kLessEqual}, {">=", 1, Op::kGreaterEqual},
      {"=", 1, Op::kEqual}, {"<", 1, Op::kLess}, {">", 1, Op::kGreater},
      {"&", 2, Op::kConcat}, {"+", 3, Op::kAdd}, {"-", 3, Op::kSubtract},
      {"*", 4, Op::kMultiply}, {"/", 4, Op::kDivide}, {"^", 5, Op::kPower}};
  if (expression.empty() || expression.size() > 32768) return {};
  std::optional<NamedFormulaExpansion> root_names;
  if (!names) names = &root_names.emplace();
  SheetCommand command{Aggregate::kArithmetic, {}, {}, std::string(expression)};
  command.reference_origin = origin;
  auto input = expression;
  auto spaces = [&] { input = base::TrimWhitespaceASCII(input, base::TRIM_LEADING); };
  auto name_char = [](char c) {
    return base::IsAsciiAlpha(c) || base::IsAsciiDigit(c) || c == '$' || c == '_' || c == '.' || c == '\\' ||
           static_cast<unsigned char>(c) >= 128;
  };
  auto operand = [&](int depth) -> bool {
    if (input.starts_with('@')) {
      input.remove_prefix(1);
      const size_t length = IntersectionOperandLength(input);
      if (!length) return false;
      auto argument = ParseExpression(input.substr(0, length), doc, sheet, true, depth + 1, origin,
                                      true, true, reusable, copy_references, names);
      if (!argument) return false;
      SheetCommand single{Aggregate::kSingle, {}, {}, {}};
      single.reference_origin = origin;
      single.arguments.emplace_back(MakeFormulaNode(std::move(*argument)));
      command.arguments.emplace_back(MakeFormulaNode(std::move(single)));
      input.remove_prefix(length);
      return true;
    }
    if (array_expression && input.starts_with('{')) {
      bool quoted = false;
      for (size_t i = 1; i < input.size(); ++i) {
        if (input[i] == '"') quoted = !quoted;
        if (quoted || input[i] != '}') continue;
        auto literal = ReadArrayConstant(input.substr(0, i + 1));
        if (!literal) return false;
        if (literal->cells.size() == 1) command.arguments.push_back(FormulaLiteral(literal->cells.front()));
        else command.arguments.emplace_back(std::move(literal));
        input.remove_prefix(i + 1);
        return true;
      }
      return false;
    }
    if (input.starts_with('#')) {
      for (std::string_view code : {"#DIV/0!", "#N/A", "#VALUE!", "#REF!", "#NUM!", "#NAME?", "#NULL!", "#CALC!", "#SPILL!", "#GETTING_DATA"}) {
        if (base::StartsWith(input, code, base::CompareCase::INSENSITIVE_ASCII)) {
          command.arguments.emplace_back(SheetCommand::ErrorLiteral{std::string(code)});
          input.remove_prefix(code.size());
          return true;
        }
      }
      return false;
    }
    if (input.starts_with('"')) {
      std::string literal;
      for (size_t i = 1; i < input.size(); ++i) {
        if (input[i] == '"') {
          if (i + 1 == input.size() || input[i + 1] != '"') {
            command.arguments.emplace_back(std::move(literal));
            input.remove_prefix(i + 1);
            return true;
          }
          ++i;
        }
        literal += input[i];
      }
      return false;
    }
    size_t end = 0, source = sheet;
    bool qualified = false;
    std::string name;
    if (input.starts_with('\'')) {
      ++end;
      while (end < input.size()) {
        char c = input[end++];
        if (c == '\'') {
          if (end == input.size() || input[end] != '\'') break;
          ++end;
        }
        name += c;
      }
      if (end == input.size() || input[end] != '!') return false;
    } else {
      // Unquoted external sheet qualifiers begin with a numeric book index.
      if (input.starts_with('[')) {
        const size_t close = input.find(']');
        size_t book;
        if (close != input.npos && base::StringToSizeT(input.substr(1, close - 1), &book)) {
          size_t bang = close + 1;
          while (bang < input.size() && name_char(input[bang])) ++bang;
          if (bang < input.size() && input[bang] == '!') end = close + 1;
        }
      }
      while (end < input.size() && name_char(input[end])) ++end;
    }
    auto suffix = base::TrimWhitespaceASCII(input.substr(end), base::TRIM_LEADING);
    if (input.substr(end).starts_with('[')) {
      size_t length = TableTokenLength(input.substr(end));
      if (!length) return false;
      auto ref = TableReference(doc, sheet, origin, input.substr(0, end), input.substr(end, length), reusable);
      if (!ref) return false;
      command.arguments.push_back(std::move(*ref));
      input.remove_prefix(end + length);
      return true;
    }
    if (suffix.starts_with('(')) {
      if (base::EqualsCaseInsensitiveASCII(input.substr(0, end), "NA")) {
        auto rest = base::TrimWhitespaceASCII(suffix.substr(1), base::TRIM_LEADING);
        if (!rest.starts_with(')')) return false;
        command.arguments.emplace_back(SheetCommand::ErrorLiteral{"#N/A"});
        input = rest.substr(1);
        return true;
      }
      auto function = FunctionName(input.substr(0, end));
      const bool fold = function == Aggregate::kScan || function == Aggregate::kReduce;
      const bool mapping = fold || function == Aggregate::kMap || function == Aggregate::kByRow || function == Aggregate::kByCol;
      if (!function || mapping) {
        auto token = input.substr(0, end);
        auto signature = suffix;
        std::vector<std::string_view> parameters, arguments;
        auto invalid = [&] {
          command.arguments.emplace_back(SheetCommand::ErrorLiteral{"#VALUE!"});
          return true;
        };
        if (mapping) {
          if (!FormulaArguments(suffix, arguments)) return false;
          input = suffix;
          if (fold && arguments.size() == 2) arguments.insert(arguments.begin(), std::string_view());
          if (arguments.size() < 2 || (fold ? arguments.size() != 3 : function != Aggregate::kMap && arguments.size() != 2))
            return invalid();
          if (fold && arguments[1].empty()) return invalid();
          const auto lambda = arguments.back();
          arguments.pop_back();
          const auto open = lambda.find('(');
          token = base::TrimWhitespaceASCII(lambda.substr(0, open), base::TRIM_ALL);
          if (open != lambda.npos && !IsLambda(token)) return invalid();
          signature = open == lambda.npos ? std::string_view{} : lambda.substr(open);
        }
        const bool immediate = IsLambda(token);
        const std::string* definition = nullptr;
        std::string shifted;
        if (!immediate) {
          doc.DefinedRange(sheet, token, nullptr, &definition);
          if (!definition || definition->size() > names->remaining) return mapping ? invalid() : false;
          auto body = base::TrimWhitespaceASCII(std::string_view(*definition), base::TRIM_ALL);
          if (body.starts_with('=')) body.remove_prefix(1);
          const auto open = body.find('(');
          if (open == body.npos || !IsLambda(base::TrimWhitespaceASCII(body.substr(0, open), base::TRIM_ALL)))
            return mapping ? invalid() : false;
          names->remaining -= definition->size();
          bool relative = false;
          shifted = RewriteFormula(body.substr(open), {1, 0}, origin.row ? origin : CellAddress{1, 0},
                                   FormulaUse::kDefinedName, &relative);
          if (relative && reusable) *reusable = {origin, origin};
          signature = shifted;
        }
        if (!FormulaArguments(signature, parameters) || parameters.empty()) return false;
        const auto body = parameters.back();
        parameters.pop_back();
        if (immediate && !mapping) suffix = base::TrimWhitespaceASCII(signature, base::TRIM_LEADING);
        else if (!base::TrimWhitespaceASCII(signature, base::TRIM_ALL).empty()) return false;
        if (!mapping && immediate && !suffix.starts_with('(')) {
          command.arguments.emplace_back(SheetCommand::ErrorLiteral{"#CALC!"});
          input = suffix;
          return true;
        }
        if (!mapping && !FormulaArguments(suffix, arguments)) return false;
        input = suffix;
        if (parameters.size() != arguments.size() || arguments.size() > 253) return invalid();
        LetBindings bindings;
        if (immediate && names->locals) bindings = *names->locals;
        std::set<std::u16string> declared;
        SheetCommand call{function.value_or(Aggregate::kLet), {}, {}, {}};
        call.omitted_accumulator = fold && arguments.front().empty();
        for (size_t i = 0; i < parameters.size(); ++i) {
          auto parameter = parameters[i];
          if (base::StartsWith(parameter, "_xlpm.", base::CompareCase::INSENSITIVE_ASCII)) parameter.remove_prefix(6);
          auto key = LetIdentifier(parameter);
          if (parameter.empty() || parameter.size() > 255 || base::IsAsciiDigit(parameter.front()) ||
              parameter.find_first_of(".$") != parameter.npos || !std::ranges::all_of(parameter, name_char) ||
              CellBoundReference::Parse(parameter) || IndirectR1C1(parameter, {1, 0}) || key == u"r" || key == u"c" ||
              !declared.insert(key).second) return invalid();
          // Parse arguments in caller scope before exposing any parameters.
          auto arg = ParseExpression(arguments[i].empty() ? "0" : arguments[i], doc, sheet, true, depth + 1, origin,
                                     true, true, reusable, copy_references, names);
          if (!arg) return false;
          double slot = names->next_slot++;
          call.arguments.emplace_back(slot);
          if (!mapping && arg->arguments.size() == 1 && std::holds_alternative<SheetCommand::RangeArgument>(arg->arguments.front()))
            bindings.insert_or_assign(key, arg->arguments.front());
          else {
            SheetCommand variable{Aggregate::kLetVariable, {}, {}, {}};
            variable.arguments.emplace_back(slot);
            variable.variable_may_spill = fold ? (i == 0 && function == Aggregate::kReduce && arg->MaySpill()) :
                mapping ? function != Aggregate::kMap : arg->MaySpill();
            bindings.insert_or_assign(key, MakeFormulaNode(std::move(variable)));
          }
          call.arguments.emplace_back(MakeFormulaNode(std::move(*arg)));
        }
        if (definition && !names->active.insert(definition).second) return false;
        base::AutoReset<const LetBindings*> scope(&names->locals, &bindings);
        auto value = ParseExpression(body, doc, sheet, true, depth + 1, origin, range_argument, mapping || array_expression,
                                     reusable, copy_references, names);
        if (definition) names->active.erase(definition);
        if (!value) return false;
        call.arguments.emplace_back(MakeFormulaNode(std::move(*value)));
        command.arguments.emplace_back(MakeFormulaNode(std::move(call)));
        return true;
      }
      SheetCommand call{*function, {}, {}, {}};
      const bool sheet_info = *function == Aggregate::kSheet || *function == Aggregate::kSheets;
      const bool axis_function = *function == Aggregate::kRow || *function == Aggregate::kColumn;
      if (IntersectsAtOrigin(*function) || axis_function) call.reference_origin = origin;
      suffix.remove_prefix(1);
      suffix = base::TrimWhitespaceASCII(suffix, base::TRIM_LEADING);
      if (*function == Aggregate::kToday || *function == Aggregate::kNow || *function == Aggregate::kRand || ((axis_function || sheet_info || *function == Aggregate::kRandArray) && suffix.starts_with(')'))) {
        if (!suffix.starts_with(')')) return false;
        if (*function == Aggregate::kRow) {
          if (origin.row < 1) return false;
          command.current_row_arguments.push_back(command.arguments.size());
          command.arguments.emplace_back(double(origin.row));
        } else command.arguments.emplace_back(MakeFormulaNode(std::move(call)));
        input = suffix.substr(1);
        return true;
      }
      size_t start = 0;
      char quote = 0;
      int level = 0;
      bool in_array = false;
      LetBindings bindings;
      std::optional<base::AutoReset<const LetBindings*>> lexical_scope;
      if (*function == Aggregate::kLet) {
        if (names->locals) bindings = *names->locals;
        lexical_scope.emplace(&names->locals, &bindings);
      }
      std::u16string binding_name;
      size_t argument_count = 0;
      std::optional<SheetCommand::ErrorLiteral> reference_error;
      for (size_t i = 0; i < suffix.size(); ++i) {
        char c = suffix[i];
        if (quote) {
          if (c == quote && (i + 1 == suffix.size() || suffix[i + 1] != quote)) quote = 0;
          else if (c == quote) ++i;
          continue;
        }
        if (c == '"' || c == '\'') { quote = c; continue; }
        if (c == '[') {
          size_t length = TableTokenLength(suffix.substr(i));
          if (!length) return false;
          i += length - 1;
          continue;
        }
        if (c == '{') { if (in_array) return false; in_array = true; continue; }
        if (c == '}') { if (!in_array) return false; in_array = false; continue; }
        if (in_array) continue;
        if (c == '(') { ++level; continue; }
        if (c == ')' && level) { --level; continue; }
        if (level || (c != ')' && c != ',')) continue;
        auto part = base::TrimWhitespaceASCII(suffix.substr(start, i - start), base::TRIM_ALL);
        if (++argument_count > 255 || call.arguments.size() >= kMaxDocumentBlocks) return false;
        if (*function == Aggregate::kLet) {
          if (part.empty() || argument_count > 253) return false;
          if (c == ')' || argument_count % 2 == 0) {
            if (c == ')' && (argument_count < 3 || argument_count % 2 == 0)) return false;
            auto value = ParseExpression(part, doc, sheet, true, depth + 1, origin, true, true, reusable, copy_references, names);
            if (!value) return false;
            if (c != ')') {
              const double slot = std::get<double>(call.arguments.back());
              SheetCommand ref{Aggregate::kLetVariable, {}, {}, {}};
              ref.arguments.emplace_back(slot);
              ref.variable_may_spill = value->MaySpill();
              if (value->arguments.size() == 1 && std::holds_alternative<SheetCommand::RangeArgument>(value->arguments.front()))
                bindings.insert_or_assign(binding_name, value->arguments.front());
              else bindings.insert_or_assign(binding_name, MakeFormulaNode(std::move(ref)));
            }
            call.arguments.emplace_back(MakeFormulaNode(std::move(*value)));
            if (c == ')') {
              command.arguments.emplace_back(MakeFormulaNode(std::move(call)));
              input = suffix.substr(i + 1);
              return true;
            }
          } else {
            if (base::StartsWith(part, "_xlpm.", base::CompareCase::INSENSITIVE_ASCII)) part.remove_prefix(6);
            if (part.empty() || part.size() > 255 || base::IsAsciiDigit(part.front()) || part.front() == '.' ||
                part.contains('$') || !std::ranges::all_of(part, name_char) || CellBoundReference::Parse(part) ||
                IndirectR1C1(part, {1, 0}) ||
                base::EqualsCaseInsensitiveASCII(part, "r") || base::EqualsCaseInsensitiveASCII(part, "c")) return false;
            binding_name = LetIdentifier(part);
            call.arguments.emplace_back(double(names->next_slot++));
          }
          start = i + 1;
          continue;
        }
        if (sheet_info) {
          if (c != ')' || part.empty()) return false;
          // A 3-D reference spans tabs in workbook order, including chart and hidden sheets.
          auto span_text = part;
          if (std::ranges::all_of(part, name_char) &&
              (!names->locals || !names->locals->contains(LetIdentifier(part)))) {
            const std::string* definition = nullptr;
            doc.DefinedRange(sheet, part, nullptr, &definition);
            if (definition) {
              span_text = base::TrimWhitespaceASCII(std::string_view(*definition), base::TRIM_ALL);
              if (span_text.starts_with('=')) span_text.remove_prefix(1);
            }
          }
          if (auto span = ParseSheetSpan(span_text, false)) {
            auto first = doc.workbook_tab_numbers.find(span->first), last = doc.workbook_tab_numbers.find(span->last);
            if (first == doc.workbook_tab_numbers.end() || last == doc.workbook_tab_numbers.end())
              command.arguments.emplace_back(SheetCommand::ErrorLiteral{"#REF!"});
            else {
              auto [lo, hi] = std::minmax(first->second, last->second);
              command.arguments.emplace_back(double(*function == Aggregate::kSheets ? hi - lo + 1 : lo));
            }
          } else {
            auto arg = ParseExpression(part, doc, sheet, true, depth + 1, origin, true, true, reusable, copy_references, names);
            const auto bang = part.rfind('!');
            if (!arg && bang != part.npos && (part.substr(bang + 1).starts_with("#REF") ||
                                                FunctionRange(part.substr(bang + 1)))) {
              command.arguments.emplace_back(SheetCommand::ErrorLiteral{"#REF!"});
              input = suffix.substr(i + 1);
              return true;
            }
            if (!arg) return false;
            if (arg->arguments.size() == 1 && std::holds_alternative<SheetCommand::RangeArgument>(arg->arguments.front()))
              call.arguments.push_back(std::move(arg->arguments.front()));
            else call.arguments.emplace_back(MakeFormulaNode(std::move(*arg)));
            command.arguments.emplace_back(MakeFormulaNode(std::move(call)));
          }
          input = suffix.substr(i + 1);
          return true;
        }
        const bool extract = *function == Aggregate::kRegexExtract;
        const bool single = *function == Aggregate::kSingle;
        const bool regex_replace = *function == Aggregate::kRegexReplace;
        const bool find_text = regex_replace || extract || *function == Aggregate::kFind || *function == Aggregate::kSearch || *function == Aggregate::kRegexTest;
        const bool edge = *function == Aggregate::kLeft || *function == Aggregate::kRight;
        const bool hyperlink = *function == Aggregate::kHyperlink;
        const bool week_num = *function == Aggregate::kWeekNum;
        const bool substitute = *function == Aggregate::kSubstitute;
        const bool optional_second = week_num || *function == Aggregate::kWeekday || edge || hyperlink;
        const size_t text_arity = optional_second || *function == Aggregate::kText ? 2 :
                                  *function == Aggregate::kMid ? 3 :
                                  substitute || *function == Aggregate::kReplace ? 4 : 0;
        const bool international = *function == Aggregate::kWorkdayIntl || *function == Aggregate::kNetworkdaysIntl;
        const bool pivot = *function == Aggregate::kGetPivotData;
        if (pivot && (argument_count > 254 || (c == ')' && (argument_count < 2 || argument_count % 2)))) return false;
        const bool calendar = international || *function == Aggregate::kWorkday || *function == Aggregate::kNetworkdays;
        if (calendar && (argument_count > (international ? 4u : 3u) || (c == ')' && argument_count < 2))) return false;
        const bool datedif = *function == Aggregate::kDateDif;
        if (datedif && (argument_count > 3 || (c == ')' && argument_count != 3))) return false;
        const bool days = *function == Aggregate::kDays;
        const bool round_to_multiple = *function == Aggregate::kCeilingMath || *function == Aggregate::kFloorMath;
        const bool parity = *function == Aggregate::kIsEven || *function == Aggregate::kIsOdd;
        if (*function == Aggregate::kPower || *function == Aggregate::kSqrt || *function == Aggregate::kMRound || parity) {
          const size_t arity = parity || *function == Aggregate::kSqrt ? 1 : 2;
          if (part.empty() || argument_count > arity || (c == ')' && argument_count != arity)) return false;
        }
        if (days && (argument_count > 2 || (c == ')' && argument_count != 2))) return false;
        if (round_to_multiple && (argument_count > 3 || (call.arguments.empty() && part.empty()))) return false;
        const bool day_count = *function == Aggregate::kDays360 || *function == Aggregate::kYearFrac;
        if (day_count && (argument_count > 3 || (c == ')' && argument_count < 2))) return false;
        const bool shift_month = *function == Aggregate::kEDate || *function == Aggregate::kEoMonth;
        const bool multi_choice = *function == Aggregate::kChoose || *function == Aggregate::kIfs || *function == Aggregate::kSwitch;
        const bool holiday_input = calendar && call.arguments.size() == (international ? 3u : 2u);
        const bool rounding = IsRounding(*function);
        if (rounding) {
          const bool unary_allowed = *function == Aggregate::kTrunc || *function == Aggregate::kInt;
          if (argument_count > (*function == Aggregate::kInt ? 1u : 2u) ||
              (argument_count == 1 && c == ')' && (!unary_allowed || part.empty()))) return false;
        }
        const bool balance = *function == Aggregate::kPv || *function == Aggregate::kFv;
        const bool random_integer = *function == Aggregate::kRandBetween;
        if (random_integer && (part.empty() || argument_count > 2 || (c == ')' && argument_count != 2))) return false;
        const bool inverse = *function == Aggregate::kRate || *function == Aggregate::kNper;
        const bool payment = inverse || balance || *function == Aggregate::kPmt || *function == Aggregate::kIpmt || *function == Aggregate::kPpmt;
        const size_t required = inverse || balance || *function == Aggregate::kPmt ? 3 : 4;
        if (payment && (argument_count > required + (*function == Aggregate::kRate ? 3 : 2) || (c == ')' && argument_count < required))) return false;
        const bool conditional = multi_choice || shift_month || *function == Aggregate::kMod || rounding || *function == Aggregate::kIf || *function == Aggregate::kIfError || *function == Aggregate::kIfNa;
        const bool vector_lookup = *function == Aggregate::kLookup;
        if (vector_lookup && (part.empty() || argument_count > 3 || (c == ')' && argument_count < 2))) return false;
        const bool xlookup = *function == Aggregate::kXLookup;
        if (xlookup && call.arguments.size() >= 6) return false;
        const bool xmatch = *function == Aggregate::kXMatch;
        const bool position_lookup = xmatch || *function == Aggregate::kMatch;
        const bool offset = *function == Aggregate::kOffset;
        const bool omitted_extent = offset && call.arguments.size() >= 3 && part.empty();
        const bool sort = *function == Aggregate::kSort;
        const bool sort_by = *function == Aggregate::kSortBy;
        const bool mirr = *function == Aggregate::kMirr;
        if (mirr && (part.empty() || argument_count > 3 || (c == ')' && argument_count != 3))) return false;
        const bool npv = *function == Aggregate::kNpv, irr = *function == Aggregate::kIrr;
        if ((npv || irr) && (part.empty() || argument_count > (npv ? 255u : 2u) ||
            (npv && c == ')' && argument_count < 2))) return false;
        const bool xnpv = *function == Aggregate::kXnpv;
        const bool xirr = *function == Aggregate::kXirr;
        if (xnpv && (part.empty() || argument_count > 3 || (c == ')' && argument_count != 3))) return false;
        if (xirr && (part.empty() || argument_count > 3 || (c == ')' && argument_count < 2))) return false;
        const bool ranked = *function == Aggregate::kLarge || *function == Aggregate::kSmall ||
                            *function == Aggregate::kPercentileInc || *function == Aggregate::kPercentileExc ||
                            *function == Aggregate::kQuartileInc || *function == Aggregate::kQuartileExc;
        const bool percent_rank = *function == Aggregate::kPercentRankInc || *function == Aggregate::kPercentRankExc;
        const bool rank = *function == Aggregate::kRankEq || *function == Aggregate::kRankAvg;
        if (rank && argument_count == 3 && part.empty()) part = "0";
        if ((rank || percent_rank) && (part.empty() || argument_count > 3 || (c == ')' && argument_count < 2))) return false;
        const bool matrix = *function == Aggregate::kCorrel || *function == Aggregate::kMmult || *function == Aggregate::kFrequency;
        if ((matrix || ranked) && (part.empty() || (c == ')' ? argument_count != 2 : argument_count != 1))) return false;
        const bool dimensions = *function == Aggregate::kTranspose || *function == Aggregate::kRows || *function == Aggregate::kColumns;
        if ((*function == Aggregate::kIsFormula || *function == Aggregate::kFormulaText || *function == Aggregate::kPhonetic) && (c != ')' || part.empty())) return false;
        if (dimensions && (c != ')' || part.empty())) return false;
        const bool slice = *function == Aggregate::kTake || *function == Aggregate::kDrop;
        if (slice && (argument_count > 3 || (c == ')' && argument_count < 2))) return false;
        const bool choose_axes = *function == Aggregate::kChooseRows || *function == Aggregate::kChooseCols;
        if (choose_axes && (part.empty() || argument_count > 255 || (c == ')' && argument_count < 2))) return false;
        const bool flatten = *function == Aggregate::kToRow || *function == Aggregate::kToCol;
        const bool expand = *function == Aggregate::kExpand;
        if (expand && ((argument_count == 1 && part.empty()) || argument_count > 4 || (c == ')' && argument_count < 2))) return false;
        const bool wrap = *function == Aggregate::kWrapRows || *function == Aggregate::kWrapCols;
        const bool text_part = *function == Aggregate::kTextBefore || *function == Aggregate::kTextAfter;
        if ((wrap || text_part) && (argument_count > (wrap ? 3u : 6u) ||
            (c == ')' && argument_count < 2) || (argument_count <= 2 && part.empty()))) return false;
        if (flatten && (argument_count > 3 || (call.arguments.empty() && part.empty()))) return false;
        const bool stack = ((flatten || wrap || expand) && call.arguments.empty()) || choose_axes || *function == Aggregate::kHStack || *function == Aggregate::kVStack;
        const bool split = *function == Aggregate::kTextSplit;
        if (split && (argument_count > 6 || (c == ')' && argument_count < 2))) return false;
        const bool random_array = *function == Aggregate::kRandArray;
        if (random_array && argument_count > 5) return false;
        const bool sequence = *function == Aggregate::kSequence;
        if (sequence && (argument_count > 4 || (argument_count == 1 && c == ')' && part.empty()))) return false;
        const bool sort_order = sort_by && !call.arguments.empty() && call.arguments.size() % 2 == 0;
        const bool array_function = sort || *function == Aggregate::kUnique;
        if (array_function && call.arguments.size() >= (sort ? 4u : 3u)) return false;
        const bool scalar_text = IsTextConversion(*function) || *function == Aggregate::kTextValue || *function == Aggregate::kExact;
        if (scalar_text && c == ')' && argument_count != (*function == Aggregate::kExact ? 2u : 1u)) return false;
        const bool number_value = *function == Aggregate::kNumberValue;
        const bool database = *function == Aggregate::kDatabaseGet || *function == Aggregate::kDatabaseSum ||
            *function == Aggregate::kDatabaseCount || *function == Aggregate::kDatabaseCountA || *function == Aggregate::kDatabaseAverage;
        if ((database || number_value) && argument_count > 3) return false;
        if (database && c == ')' && argument_count != 3) return false;
        const bool omitted_db_field = (*function == Aggregate::kDatabaseCount || *function == Aggregate::kDatabaseCountA) && argument_count == 2 && part.empty();
        const bool optional_lookup_arg = (round_to_multiple && argument_count > 1) || omitted_db_field || (number_value && argument_count > 1) || (expand && argument_count > 1) || ((text_part || wrap) && argument_count > 2) || (flatten && argument_count > 1) || (split && argument_count > 1) || (slice && argument_count > 1) || (regex_replace && argument_count >= 4) || (extract && argument_count >= 3) || random_array || sequence || sort_order || (array_function && !call.arguments.empty()) || (xlookup && (call.arguments.empty() || call.arguments.size() >= 3)) ||
                                         (xmatch && call.arguments.size() >= 2);
        if (xlookup && call.arguments.empty()) call.omitted_lookup_value = part.empty();
        if (part.empty() && xlookup && call.arguments.size() == 3) call.omitted_lookup_fallback = true;
        if (part.empty() && !(*function == Aggregate::kAggregate && argument_count == 2) && !omitted_extent && !optional_lookup_arg && !calendar && !conditional && !payment && *function != Aggregate::kDate && *function != Aggregate::kTime && !(edge && call.arguments.size() == 1) &&
            !(*function == Aggregate::kIndex && (call.arguments.size() == 1 || call.arguments.size() == 2) && c == ',')) return false;
        auto ref = part;
        size_t source_sheet = sheet;
        if (auto bang = ref.rfind('!'); bang != ref.npos) {
          auto sheet_name = std::string(ref.substr(0, bang));
          if (sheet_name.size() > 1 && sheet_name.front() == '\'' && sheet_name.back() == '\'') {
            sheet_name = sheet_name.substr(1, sheet_name.size() - 2);
            base::ReplaceSubstringsAfterOffset(&sheet_name, 0, "''", "'");
          }
          const auto& sheets = sheet_name.starts_with('[') ? doc.external_sheet_names : doc.sheet_by_name;
          auto found = sheets.find(base::i18n::FoldCase(base::UTF8ToUTF16(sheet_name)));
          if (found != sheets.end()) { source_sheet = found->second; ref.remove_prefix(bang + 1); }
        }
        const bool criteria = *function == Aggregate::kCountIf || *function == Aggregate::kSumIf || *function == Aggregate::kAverageIf;
        if (criteria && call.arguments.size() >= (*function == Aggregate::kCountIf ? 2u : 3u)) return false;
        const bool multiple = *function == Aggregate::kMaxIfs || *function == Aggregate::kMinIfs || *function == Aggregate::kAverageIfs || *function == Aggregate::kSumIfs || *function == Aggregate::kCountIfs;
        const size_t first_pair = multiple && *function != Aggregate::kCountIfs ? 1 : 0;
        const size_t index = call.arguments.size();
        const bool criterion = multiple ? index > first_pair && (index - first_pair) % 2 : criteria && index == 1;
        const bool lookup = *function == Aggregate::kVLookup || *function == Aggregate::kHLookup;
        const bool indirect = *function == Aggregate::kIndirect;
        if (offset && (index >= 5 || (c == ')' && index < 2))) return false;
        if ((lookup && index >= 4) || (indirect && index >= 2)) return false;
        const bool subtotal = *function == Aggregate::kSubtotal;
        const bool aggregate = *function == Aggregate::kAggregate;
        const bool join = *function == Aggregate::kTextJoin;
        const bool concat = *function == Aggregate::kConcat;
        if (concat && argument_count > 253) return false;
        if ((join && argument_count > 254) || ((aggregate || join) && c == ')' && argument_count < 3)) return false;
        const bool summary_range = (subtotal && index) || (aggregate && index >= 2);
        const bool signed_number = *function == Aggregate::kAbs || *function == Aggregate::kSign;
        if (signed_number && part.empty()) return false;
        const bool clock_component = *function == Aggregate::kHour || *function == Aggregate::kMinute || *function == Aggregate::kSecond;
        const bool unary = signed_number || single || clock_component || *function == Aggregate::kIsoWeekNum || *function == Aggregate::kDay || *function == Aggregate::kMonth || *function == Aggregate::kYear || *function == Aggregate::kNot || *function == Aggregate::kLen || *function == Aggregate::kTrim || IsTypePredicate(*function);
        const bool date = *function == Aggregate::kDate || *function == Aggregate::kTime;
        if (date && (index > 2 || (c == ')' && index != 2))) return false;
        if (unary && c != ')') return false;
        const bool indexed = *function == Aggregate::kIndex || position_lookup || *function == Aggregate::kFilter;
        if (indexed && (index > ((xmatch || *function == Aggregate::kIndex) ? 3u : 2u) || (c == ')' && index < 1))) return false;
        const bool scalar_index = datedif || days || day_count || random_integer || payment || split || (slice && index) || random_array || sequence || sort_order || (array_function && index > 0) || (*function == Aggregate::kIndex && index > 0) ||
            (position_lookup && index != 1) || (*function == Aggregate::kFilter && index == 2);
        if (multi_choice && index >= (*function == Aggregate::kIfs ? 254u : 255u)) return false;
        if (conditional && !multi_choice && index >= (*function == Aggregate::kIf ? 3u : 2u)) return false;
        unsigned char axes = 0;
        std::string_view areas;
        if ((*function == Aggregate::kIndex || *function == Aggregate::kPhonetic) && !index && part.starts_with('(') && part.ends_with(')'))
          areas = part.substr(1, part.size() - 2);
        size_t area_length = IntersectionOperandLength(areas, true);
        if (area_length && area_length < areas.size() && areas[area_length] == ',') {
          // A reference union owns its component ranges. Keep them as formula
          // arguments so copying and dependency traversal see each reference.
          SheetCommand list{Aggregate::kIndexAreas, {}, {}, {}};
          for (;;) {
            if (!area_length || list.arguments.size() >= 255) return false;
            auto member = ParseExpression(base::TrimWhitespaceASCII(areas.substr(0, area_length), base::TRIM_ALL),
                doc, sheet, true, depth + 1, origin, true, true, reusable, copy_references, names);
            if (!member || member->arguments.size() != 1) return false;
            if (!std::holds_alternative<SheetCommand::RangeArgument>(member->arguments.front())) return false;
            list.arguments.push_back(std::move(member->arguments.front()));
            if (area_length == areas.size()) {
              call.arguments.emplace_back(MakeFormulaNode(std::move(list)));
              break;
            }
            if (areas[area_length] != ',') return false;
            areas.remove_prefix(area_length + 1);
            area_length = IntersectionOperandLength(areas, true);
          }
        } else if (round_to_multiple && part.empty()) {
          call.arguments.emplace_back(double(index == 1));
        } else if (omitted_db_field || ((number_value || split || slice || flatten || wrap || expand || text_part) && index && part.empty())) {
          call.arguments.emplace_back(std::string());
        } else if ((vector_lookup && !index) || scalar_text || number_value || (database && index == 1) || (mirr && index) || (xirr && index == 2) || (irr && index == 1) || ((xnpv || npv) && !index) || text_part || ((flatten || wrap || expand) && index)) {
          auto option = ParseExpression(part, doc, sheet, true, depth + 1, origin, true, true, reusable, copy_references, names);
          if (!option) return false;
          call.arguments.emplace_back(MakeFormulaNode(std::move(*option)));
        } else if ((IsElementwiseMath(*function) || vector_lookup || IsTypePredicate(*function) || *function == Aggregate::kProduct || *function == Aggregate::kMedian || ((ranked || percent_rank) && !index) || (rank && index == 1) || VarianceFunction(*function) || concat || stack || (split && (index == 1 || index == 2)) || dimensions || matrix || xirr || xnpv || mirr || irr || npv || (slice && !index) || (aggregate && index == 2)) && part.starts_with('{')) {
          auto literal = ReadArrayConstant(part);
          if (!literal) return false;
          call.arguments.emplace_back(std::move(literal));
        } else if (IsElementwiseMath(*function) || vector_lookup || IsTypePredicate(*function)) {
          auto arg = ParseExpression(part, doc, sheet, true, depth + 1, origin, true, true, reusable, copy_references, names);
          if (!arg) return false;
          if (arg->operation == Aggregate::kArithmetic && arg->arguments.size() == 1 &&
              std::holds_alternative<SheetCommand::RangeArgument>(arg->arguments.front())) {
            if (!arg->current_row_arguments.empty()) call.current_row_arguments.push_back(index);
            call.arguments.push_back(std::move(arg->arguments.front()));
          } else call.arguments.emplace_back(MakeFormulaNode(std::move(*arg)));
        } else if (rank || ranked || percent_rank || concat || stack || (split && (index == 1 || index == 2)) || dimensions || matrix || xirr || xnpv || mirr || irr || npv || (slice && !index) || (join && index != 1) || (aggregate && index >= 2)) {
          auto arg = ParseExpression(part, doc, sheet, true, depth + 1, origin, true, true, reusable, copy_references, names);
          if (!arg) return false;
          if (arg->arguments.size() == 1 && (std::holds_alternative<SheetCommand::RangeArgument>(arg->arguments.front()) ||
              IsComputedRange(arg->arguments.front()) || (aggregate && std::holds_alternative<SheetCommand::ErrorLiteral>(arg->arguments.front()))))
            call.arguments.push_back(std::move(arg->arguments.front()));
          else call.arguments.emplace_back(MakeFormulaNode(std::move(*arg)));
        } else if (omitted_extent) {
          call.arguments.emplace_back(std::string());
        } else if ((((*function == Aggregate::kFilter || *function == Aggregate::kIndex) && index == 0) || holiday_input || multi_choice || *function == Aggregate::kIf || *function == Aggregate::kIfError || *function == Aggregate::kIfNa || (lookup && index <= 1) ||
                    (xlookup && (index == 1 || index == 2)) || (position_lookup && index == 1) || (array_function && index == 0) || (sort_by && !sort_order)) && part.starts_with('{')) {
          auto array = ReadArrayConstant(part);
          if (!array) return false;
          call.arguments.emplace_back(std::move(array));
        } else if ((pivot && index != 1) || *function == Aggregate::kSumProduct || (offset && index) || date || scalar_index || (xlookup && (index == 0 || index >= 3)) || (lookup && index != 1) || indirect || text_arity || find_text || calendar || conditional || criterion || unary || (subtotal && !index) || (aggregate && index < 2) || join) {
          if (text_arity && index >= text_arity) return false;
          if (find_text && index >= (regex_replace ? 5u : extract ? 4u : 3u)) return false;
          std::optional<SheetCommand> arg;
          if ((holiday_input || (lookup && !index) || *function == Aggregate::kSumProduct) && ref.contains(':') &&
              (!part.contains('!') || ref.data() != part.data())) {
            if (auto cells = FunctionRange(ref, copy_references ? &axes : nullptr)) {
              arg.emplace(SheetCommand{Aggregate::kArithmetic, {}, {}, {}});
              arg->arguments.emplace_back(SheetCommand::RangeArgument{source_sheet, *cells, 0, false, false, axes});
            }
          }
          if (!arg) arg = ParseExpression(part.empty() ? (sequence || (random_array && (index < 2 || index == 3)) || (international && index == 2) || sort_order || (sort && index < 3) || (xlookup && index == 5) || (xmatch && index == 3) ? "1" : "0") : part, doc, sheet, true, depth + 1, origin, single || *function == Aggregate::kChoose, single || *function == Aggregate::kChoose || holiday_input || *function == Aggregate::kSumProduct, reusable, copy_references, names);
          if (!arg) return false;
          if (holiday_input && arg->arguments.size() == 1 &&
              std::holds_alternative<SheetCommand::RangeArgument>(arg->arguments.front()))
            call.arguments.push_back(std::move(arg->arguments.front()));
          else call.arguments.emplace_back(MakeFormulaNode(std::move(*arg)));
        } else if (auto range = FunctionRange(ref, copy_references ? &axes : nullptr))
          call.arguments.emplace_back(SheetCommand::RangeArgument{source_sheet, *range, 0, false, false, axes});
        else if (!AppendSheetSpan(call, part, doc, copy_references)) {
          auto arg = ParseExpression(part, doc, sheet, true, depth + 1, origin, true,
                                     (lookup && index == 1) || (array_function && !index) || (sort_by && !sort_order) || (*function == Aggregate::kFilter && index == 1), reusable, copy_references, names);
          if (!arg) return false;
          if (arg->arguments.size() == 1) {
            if (!arg->current_row_arguments.empty()) call.current_row_arguments.push_back(call.arguments.size());
            call.arguments.push_back(std::move(arg->arguments.front()));
          } else call.arguments.emplace_back(MakeFormulaNode(std::move(*arg)));
        }
        const bool requires_range = (database && index != 1) || summary_range || (multiple && !criterion) || (criteria && !criterion) ||
                                    *function == Aggregate::kCountBlank || (lookup && index == 1) ||
                                    (*function == Aggregate::kIndex && index == 0) || (position_lookup && index == 1) ||
                                    (*function == Aggregate::kFilter && index == 0) || (xlookup && (index == 1 || index == 2));
        const auto* error = std::get_if<SheetCommand::ErrorLiteral>(&call.arguments.back());
        if (requires_range && error && !reference_error) reference_error = *error;
        if (!error && RequiresReference(*function, index) &&
            !std::holds_alternative<SheetCommand::RangeArgument>(call.arguments.back()) &&
            !IsComputedRange(call.arguments.back()) && !IsRangeChoice(call.arguments.back())) return false;
        if (*function == Aggregate::kCountBlank && c != ')') return false;
        if (axis_function) {
          auto* ref_arg = std::get_if<SheetCommand::RangeArgument>(&call.arguments.back());
          if (c != ')') return false;
          if (ref_arg && !ref_arg->relative_axes && !ref_arg->spill_anchor &&
              (*function == Aggregate::kRow ? ref_arg->cells.Height() : ref_arg->cells.Width()) == 1) {
            if (*function == Aggregate::kRow && ref_arg->current_table_row) command.current_row_arguments.push_back(command.arguments.size());
            command.arguments.emplace_back(double(*function == Aggregate::kRow ? ref_arg->cells.first.row : ref_arg->cells.first.column + 1));
          } else command.arguments.emplace_back(MakeFormulaNode(std::move(call)));
          input = suffix.substr(i + 1);
          return true;
        }
        if (!error && lookup && index == 1 && !std::holds_alternative<SheetCommand::ArrayArgument>(call.arguments.back()) &&
            !std::holds_alternative<SheetCommand::RangeArgument>(call.arguments.back())) {
          auto* expression = std::get_if<SheetCommand::Subexpression>(&call.arguments.back());
          if (!expression || (!(*expression)->MaySpill() && !IsComputedRange(call.arguments.back()))) return false;
        }
        if (c == ')') {
          if ((xlookup || lookup) && call.arguments.size() < 3) return false;
          if (regex_replace && call.arguments.size() < 3) return false;
          if (text_arity && !optional_second && call.arguments.size() < (substitute ? 3u : text_arity)) return false;
          if (multiple && (index < first_pair + 1 || !criterion)) return false;
          if ((*function == Aggregate::kIfs && call.arguments.size() % 2) ||
              (*function == Aggregate::kSwitch && call.arguments.size() < 3)) return false;
          if ((find_text || (conditional && !rounding) || criteria || subtotal) && call.arguments.size() < 2) return false;
          if (reference_error) {
            command.arguments.emplace_back(std::move(*reference_error));
            input = suffix.substr(i + 1);
            return true;
          }
          if (criteria) {
            auto* criteria_range = std::get_if<SheetCommand::RangeArgument>(&call.arguments.front());
            if (!criteria_range && !IsComputedRange(call.arguments.front()) && !IsRangeChoice(call.arguments.front())) return false;
            if (call.arguments.size() == 3) {
              auto* sum = std::get_if<SheetCommand::RangeArgument>(&call.arguments.back());
              if (!sum && !IsComputedRange(call.arguments.back()) && !IsRangeChoice(call.arguments.back())) return false;
              if (criteria_range && sum) {
                if (reusable && (sum->current_table_row || criteria_range->current_table_row || sum->relative_axes || criteria_range->relative_axes)) reusable->last.row = 0;
                if (!ExtendCriteriaRange(*sum, *criteria_range)) return false;
              }
            }
          }
          input = suffix.substr(i + 1);
          command.arguments.emplace_back(MakeFormulaNode(std::move(call)));
          return true;
        }
        start = i + 1;
      }
      return false;
    }
    if (end < input.size() && input[end] == '!') {
      qualified = true;
      if (name.empty()) name = input.substr(0, end);
      const auto& sheets = name.starts_with('[') ? doc.external_sheet_names : doc.sheet_by_name;
      auto it = sheets.find(base::i18n::FoldCase(base::UTF8ToUTF16(name)));
      if (it == sheets.end()) return false;
      source = it->second;
      input.remove_prefix(end + 1);
      end = 0;
      while (end < input.size() && name_char(input[end])) ++end;
    } else if (end && (base::IsAsciiDigit(input.front()) || input.front() == '.') &&
               (input[end - 1] == 'E' || input[end - 1] == 'e') && end < input.size() &&
               (input[end] == '+' || input[end] == '-')) {
      ++end;
      while (end < input.size() && base::IsAsciiDigit(input[end])) ++end;
    }
    auto token = input.substr(0, end);
    if (array_expression && input.substr(end).starts_with(':')) {
      size_t next = end + 1;
      while (next < input.size() && name_char(input[next])) ++next;
      unsigned char axes = 0;
      auto area = FunctionRange(input.substr(0, next), copy_references ? &axes : nullptr);
      if (area && !input.substr(next).starts_with('!') && !input.substr(next).starts_with('#')) {
        command.arguments.emplace_back(SheetCommand::RangeArgument{source, *area, 0, false, false, axes});
        input.remove_prefix(next);
        return true;
      }
    }
    if (!qualified && names->locals) {
      auto found = names->locals->find(LetIdentifier(token));
      if (found != names->locals->end()) {
        command.arguments.push_back(found->second);
        input.remove_prefix(end);
        return true;
      }
    }
    OfficeDocument::NameStatus name_status;
    const std::string* definition = nullptr;
    if (auto ref = CellBoundReference::Parse(token)) {
      using Ref = SheetCommand::RangeArgument;
      auto axes = [&](const CellBoundReference& last) -> unsigned char {
        if (!copy_references) return 0;
        return (!ref->fixed_row ? Ref::kFirstRow : 0) | (!ref->fixed_column ? Ref::kFirstColumn : 0) |
               (!last.fixed_row ? Ref::kLastRow : 0) | (!last.fixed_column ? Ref::kLastColumn : 0);
      };
      if (input.substr(end).starts_with(':')) {
        size_t next = end + 1;
        while (next < input.size() && name_char(input[next])) ++next;
        auto last = CellBoundReference::Parse(input.substr(end + 1, next - end - 1));
        if (last && !input.substr(next).starts_with('!') && !input.substr(next).starts_with('#')) {
          if (!CellRange{ref->address, last->address}.IsValid()) return false;
          command.arguments.emplace_back(SheetCommand::RangeArgument{source, {ref->address, last->address}, 0, false, false, axes(*last)});
          input.remove_prefix(next);
          return true;
        }
      }
      bool spill = input.substr(end).starts_with('#');
      command.arguments.emplace_back(SheetCommand::RangeArgument{source, {ref->address, ref->address}, 0, spill, false, axes(*ref)});
      if (spill) ++end;
    } else if (auto range = doc.DefinedRange(source, token, &name_status, &definition)) {
      command.arguments.emplace_back(*range);
    } else if (definition) {
      if (definition->size() > names->remaining || !names->active.insert(definition).second) return false;
      names->remaining -= definition->size();
      auto body = base::TrimWhitespaceASCII(std::string_view(*definition), base::TRIM_ALL);
      if (body.starts_with('=')) body.remove_prefix(1);
      bool relative = false;
      auto bound = RewriteFormula(body, {1, 0}, origin.row ? origin : CellAddress{1, 0}, FormulaUse::kDefinedName, &relative);
      if (relative && reusable && reusable->Contains(origin)) *reusable = {origin, origin};
      base::AutoReset<const LetBindings*> global_scope(&names->locals, nullptr);
      auto value = ParseExpression(bound, doc, source, true, depth + 1, origin, range_argument, array_expression,
                                   reusable, copy_references, names);
      names->active.erase(definition);
      if (!value) return false;
      if (value->arguments.size() == 1 && value->current_row_arguments.empty())
        command.arguments.push_back(std::move(value->arguments.front()));
      else command.arguments.emplace_back(MakeFormulaNode(std::move(*value)));
    } else if (name_status == OfficeDocument::NameStatus::kBroken) {
      command.arguments.emplace_back(SheetCommand::ErrorLiteral{"#REF!"});
    } else if (auto n = ParseSheetNumber(token); !qualified && n) command.arguments.emplace_back(*n);
    else if (!qualified && comparisons && (base::EqualsCaseInsensitiveASCII(token, "true") || base::EqualsCaseInsensitiveASCII(token, "false")))
      command.arguments.emplace_back(base::EqualsCaseInsensitiveASCII(token, "true"));
    else if (auto table = !qualified && !token.empty() ? TableReference(doc, sheet, origin, token, {}) : std::nullopt)
      command.arguments.push_back(std::move(*table));
    else if (name_status == OfficeDocument::NameStatus::kMissing && !doc.external_book_scopes.contains(source) && !token.empty() && token.find('$') == token.npos &&
             (base::IsAsciiAlpha(token.front()) || token.front() == '_' || token.front() == '\\' ||
              static_cast<unsigned char>(token.front()) >= 128))
      command.arguments.emplace_back(SheetCommand::ErrorLiteral{"#NAME?"});
    else return false;
    input.remove_prefix(end);
    return true;
  };
  auto parse = [&](auto& self, int minimum, int depth) -> bool {
    if (depth > 128) return false;
    spaces();
    if (input.starts_with('(')) {
      input.remove_prefix(1);
      if (!self(self, 1, depth + 1) || !input.starts_with(')')) return false;
      input.remove_prefix(1);
    } else if (input.starts_with('-') || input.starts_with('+')) {
      bool negative = input.front() == '-';
      input.remove_prefix(1);
      if (!self(self, 7, depth + 1)) return false;
      if (negative) command.arguments.emplace_back(Op::kNegate);
    } else if (!operand(depth)) return false;
    for (;;) {
      spaces();
      if (minimum <= 8 && input.starts_with(':')) {
        if (command.arguments.empty()) return false;
        const size_t start = command.arguments.size() - 1;
        auto endpoint = [](const SheetCommand::Argument& arg) {
          return std::holds_alternative<SheetCommand::RangeArgument>(arg) ||
                 std::holds_alternative<SheetCommand::Subexpression>(arg) ||
                 std::holds_alternative<SheetCommand::ErrorLiteral>(arg);
        };
        if (!endpoint(command.arguments[start])) return false;
        input.remove_prefix(1);
        if (!self(self, 9, depth + 1) || command.arguments.size() != start + 2 ||
            !endpoint(command.arguments.back())) return false;
        SheetCommand range{Aggregate::kRange, {}, {}, {}};
        range.reference_origin = origin;
        range.arguments.push_back(std::move(command.arguments[start]));
        range.arguments.push_back(std::move(command.arguments.back()));
        command.arguments.resize(start);
        command.arguments.emplace_back(MakeFormulaNode(std::move(range)));
        continue;
      }
      if (minimum <= 6 && input.starts_with('%')) {
        input.remove_prefix(1);
        command.arguments.emplace_back(Op::kPercent);
        continue;
      }
      auto it = std::ranges::find_if(operators, [&](const Token& t) { return input.starts_with(t.text); });
      if (it == std::end(operators) || it->precedence < minimum || (!comparisons && it->precedence == 1)) return true;
      input.remove_prefix(it->text.size());
      if (!self(self, it->precedence + 1, depth + 1)) return false;
      command.arguments.emplace_back(it->op);
    }
  };
  if (!parse(parse, 1, nesting) || !input.empty()) return {};
  for (auto& arg : command.arguments) {
    auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg);
    if (!ref || !ref->implicit_row) continue;
    if (!array_expression && (!range_argument || command.arguments.size() != 1)) {
      ref->cells.first.row = ref->cells.last.row = ref->implicit_row;
      ref->current_table_row = true;
    }
    ref->implicit_row = 0;
  }
  return command;
}

SheetCommand BindFormula(const SheetCommand& syntax, CellAddress target, CellAddress origin, bool& valid) {
  auto result = syntax;
  if (IntersectsAtOrigin(result.operation) || result.operation == Aggregate::kArithmetic || result.operation == Aggregate::kColumn) result.reference_origin = target;
  for (size_t i : result.current_row_arguments) result.arguments[i] = double(target.row);
  for (auto& argument : result.arguments) {
    if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&argument)) {
      using Ref = SheetCommand::RangeArgument;
      if (ref->current_table_row) ref->cells.first.row = ref->cells.last.row = target.row;
      const int dr = target.row - origin.row, dc = target.column - origin.column;
      if (ref->relative_axes & Ref::kFirstRow) ref->cells.first.row += dr;
      if (ref->relative_axes & Ref::kFirstColumn) ref->cells.first.column += dc;
      if (ref->relative_axes & Ref::kLastRow) ref->cells.last.row += dr;
      if (ref->relative_axes & Ref::kLastColumn) ref->cells.last.column += dc;
      valid &= ref->cells.IsValid();
    }
    if (auto* nested = std::get_if<SheetCommand::Subexpression>(&argument); nested && (*nested)->needs_reference_origin)
      *nested = std::make_shared<SheetCommand>(BindFormula(**nested, target, origin, valid));
  }
  return result;
}

bool LookupExpression(std::u16string_view expression, bool allow_index = true) {
  expression = base::TrimWhitespace(expression, base::TRIM_ALL);
  if (expression.starts_with(u'=')) expression.remove_prefix(1);
  expression = base::TrimWhitespace(expression, base::TRIM_LEADING);
  return base::StartsWith(expression, u"BYCOL(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.BYCOL(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"MMULT(", base::CompareCase::INSENSITIVE_ASCII) ||
         (allow_index && (base::StartsWith(expression, u"INDIRECT(", base::CompareCase::INSENSITIVE_ASCII) ||
                          base::StartsWith(expression, u"INDEX(", base::CompareCase::INSENSITIVE_ASCII) ||
                          base::StartsWith(expression, u"OFFSET(", base::CompareCase::INSENSITIVE_ASCII))) ||
         base::StartsWith(expression, u"REGEXEXTRACT(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.REGEXEXTRACT(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"EXPAND(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.EXPAND(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"WRAPROWS(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.WRAPROWS(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"WRAPCOLS(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.WRAPCOLS(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"TOROW(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"TOCOL(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.TOROW(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.TOCOL(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"CHOOSECOLS(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.CHOOSECOLS(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"CHOOSEROWS(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.CHOOSEROWS(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"TAKE(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.TAKE(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"DROP(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.DROP(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"HSTACK(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.HSTACK(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"VSTACK(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.VSTACK(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"TEXTSPLIT(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.TEXTSPLIT(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"RANDARRAY(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.RANDARRAY(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"SEQUENCE(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.SEQUENCE(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"SORTBY(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.SORTBY(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"SORT(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn._xlws.SORT(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"UNIQUE(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.UNIQUE(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"FILTER(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn._xlws.FILTER(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"XLOOKUP(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.XLOOKUP(", base::CompareCase::INSENSITIVE_ASCII);
}

template<class... Functions>
bool ContainsFunction(const SheetCommand& command, Functions... functions) {
  if (((command.operation == functions) || ...)) return true;
  for (const auto& arg : command.arguments)
    if (auto* child = std::get_if<SheetCommand::Subexpression>(&arg); child && ContainsFunction(**child, functions...)) return true;
  return false;
}

// INDEX returns an address within its first argument. Candidate bounds also
// cover cells between disjoint endpoints, which are absent from the syntax.
std::optional<SheetCommand::RangeArgument> RangeEndpoint(const SheetCommand::Argument& arg) {
  const auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg);
  if (auto* node = std::get_if<SheetCommand::Subexpression>(&arg);
      node && (*node)->operation == Aggregate::kIndex && !(*node)->arguments.empty())
    ref = std::get_if<SheetCommand::RangeArgument>(&(*node)->arguments.front());
  if (!ref || ref->spill_anchor) return {};
  return *ref;
}

CellRange Enclose(CellRange a, CellRange b) {
  return {{std::min(a.first.row, b.first.row), std::min(a.first.column, b.first.column)},
          {std::max(a.last.row, b.last.row), std::max(a.last.column, b.last.column)}};
}

enum class ReferenceUse { kDependency, kIndex, kValue };

bool AnyReference(const SheetCommand& command, base::FunctionRef<bool(const SheetCommand::RangeArgument&)> matches,
                  ReferenceUse use = ReferenceUse::kDependency, bool address_only = false) {
  for (size_t i = 0; i < command.arguments.size(); ++i) {
    const auto& arg = command.arguments[i];
    // ROW uses the address returned by INDEX. The index arguments still read values.
    // Formula text depends on edits to the referenced cell, without reading its calculated value.
    const bool address = (use == ReferenceUse::kValue && (command.operation == Aggregate::kIsFormula || command.operation == Aggregate::kFormulaText)) ||
        command.operation == Aggregate::kIsRef || command.operation == Aggregate::kSheet || command.operation == Aggregate::kSheets ||
        (use == ReferenceUse::kIndex && command.operation == Aggregate::kRange) || command.operation == Aggregate::kRows || command.operation == Aggregate::kColumns || command.operation == Aggregate::kRow || command.operation == Aggregate::kColumn || (address_only &&
        ((command.operation == Aggregate::kIndex && i == 0) ||
         (command.operation == Aggregate::kArithmetic && command.arguments.size() == 1) || command.operation == Aggregate::kIndexAreas));
    if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg); ref && (!address || ref->spill_anchor) && matches(*ref)) return true;
    if (auto* nested = std::get_if<SheetCommand::Subexpression>(&arg); nested && AnyReference(**nested, matches, use, address)) return true;
  }
  return false;
}
}  // namespace

std::optional<SheetCommand::RangeArgument> OfficeDocument::TableRange(std::string_view expression) const {
  expression = base::TrimWhitespaceASCII(expression, base::TRIM_ALL);
  if (expression.starts_with('=')) expression.remove_prefix(1);
  auto bracket = expression.find('[');
  if (!bracket || bracket == expression.npos) return {};
  auto spec = expression.substr(bracket);
  if (TableTokenLength(spec) != spec.size()) return {};
  auto ref = TableReference(*this, SIZE_MAX, {0, 0}, expression.substr(0, bracket), spec);
  if (ref) {
    if (auto* range = std::get_if<SheetCommand::RangeArgument>(&*ref)) return *range;
  }
  return {};
}

std::optional<SheetCommand::RangeArgument> OfficeDocument::DefinedRange(size_t sheet, std::string_view name, NameStatus* status, const std::string** expression) const {
  if (expression) *expression = nullptr;
  if (status) *status = NameStatus::kMissing;
  if (defined_ranges.empty() || name.empty()) return {};
  auto folded = base::i18n::FoldCase(base::UTF8ToUTF16(name));
  auto found = defined_ranges.find({sheet, folded});
  if (found == defined_ranges.end()) {
    const auto book = external_book_scopes.find(sheet);
    found = defined_ranges.find({book == external_book_scopes.end() ? SIZE_MAX : book->second, folded});
  }
  if (found == defined_ranges.end()) return {};
  if (status) *status = !found->second && broken_range_names.contains(found->first) ? NameStatus::kBroken : NameStatus::kDefined;
  if (!found->second) {
    if (expression) {
      auto it = defined_expressions.find(found->first);
      if (it != defined_expressions.end()) *expression = &it->second;
    }
    return {};
  }
  auto range = *found->second;
  if (range.sheet == SIZE_MAX) range.sheet = sheet;
  return range;
}

bool IsSheetLambdaDefinition(std::string_view value) {
  value = base::TrimWhitespaceASCII(value, base::TRIM_ALL);
  if (value.starts_with('=')) value.remove_prefix(1);
  const auto open = value.find('(');
  return open != value.npos && IsLambda(base::TrimWhitespaceASCII(value.substr(0, open), base::TRIM_ALL));
}

std::optional<SheetCommand> ParseCellArithmetic(std::string_view expression, const OfficeDocument& doc,
                                                size_t sheet, bool comparisons, CellAddress origin) {
  return ParseExpression(expression, doc, sheet, comparisons, 0, origin);
}

std::optional<SheetCommand> OfficeDocument::ParseSheetFormula(std::u16string_view text, size_t sheet, CellAddress target) const {
  if (!text.starts_with(u'=')) return {};
  const auto key = std::pair(sheet, target);
  auto found = parsed_formulas_.Get(key);
  if (found != parsed_formulas_.end() && found->second.text == text) return found->second.command;
  const auto syntax_key = std::pair(sheet, std::u16string(text));
  auto syntax = formula_syntax_.Get(syntax_key);
  std::optional<SheetCommand> command;
  if (syntax != formula_syntax_.end() && syntax->second.origins.Contains(target)) {
    bool valid = true;
    command = BindFormula(syntax->second.command, target, target, valid);
    if (!valid) command.reset();
  } else {
    ++formula_parses;
    CellRange origins{{1, 0}, {1048576, 16383}};
    command = ParseExpression(base::UTF16ToUTF8(text.substr(1)), *this, sheet, true, 0, target, false, false, &origins);
    if (command && origins.Contains(target)) formula_syntax_.Put(syntax_key, FormulaSyntax{*command, origins});
  }
  if (command) {
    if (!iterative_calculation && AnyReference(*command, [&](const SheetCommand::RangeArgument& ref) {
          return ref.sheet == sheet && ref.cells.Contains(target);
        }, ReferenceUse::kValue)) {
      // Without iteration an authored circular formula has no computed result.
      command.reset();
    } else command->target = target;
  }
  parsed_formulas_.Put(key, ParsedCellFormula{std::u16string(text), command});
  return command;
}

std::optional<SheetCommand> OfficeDocument::EnteredFormula(const Block& cell) const {
  if (format != "xlsx" || !cell.editable || cell.runs.empty()) return {};
  const auto type = cell.runs.front().input_type;
  if (type && type != CellInputType::kFormula) return {};
  auto first = std::ranges::find_if(cell.runs, [](const Run& run) { return !run.text.empty(); });
  if (first == cell.runs.end() || first->text.front() != u'=' || cell.runs == cell.original) return {};
  const auto id = cell_styles[cell.cell_style].number_format;
  const auto fmt = number_formats.find(id);
  if (!type && !cell.original_formula_value && (id == 49 || (fmt != number_formats.end() && fmt->second == "@"))) return {};
  const auto text = cell.Text();
  if (text.size() <= 1 || text.size() > 8193 || std::ranges::any_of(text, [](char16_t ch) {
        return (ch < 32 && ch != u'\t' && ch != u'\r' && ch != u'\n') || ch == 0xfffe || ch == 0xffff;
      })) return {};
  const CellAddress target{cell.row, cell.column};
  if (auto parsed = ParseSheetFormula(text, cell.section, target)) return parsed;
  return SheetCommand{Aggregate::kUnevaluated, {}, target, base::UTF16ToUTF8(std::u16string_view(text).substr(1))};
}

std::optional<SheetCommand> OfficeDocument::CellCommand(const Block& cell) const {
  if (!cell.HasStoredFormula()) return EnteredFormula(cell);
  if (cell.sheet_formula) return cell.sheet_formula->command;
  return ParseSheetFormula(FormulaTooltip(cell), cell.section, {cell.row, cell.column});
}

const WorksheetStyles::Hyperlink* OfficeDocument::CellHyperlink(size_t sheet, CellAddress address) const {
  if (sheet >= worksheet_styles.size()) return nullptr;
  if (auto* stored = worksheet_styles[sheet].HyperlinkAt(address)) return stored;
  const auto index = CellPosition(sheet, address);
  if (index == blocks.size()) return nullptr;
  const auto& cell = blocks[index];
  if (cell.section != sheet || cell.row != address.row || cell.column != address.column || cell.runs.empty()) return nullptr;
  if (cell.sheet_value != SheetValue::kFormula && !cell.runs.front().text.starts_with(u'=')) return nullptr;
  const auto revision = std::pair(CellValueRevision(), calculation_generation_);
  if (link_revision_ != revision) {
    formula_links_.Clear();
    link_revision_ = revision;
  }
  const FormulaCell key{sheet, address};
  auto entry = formula_links_.Get(key);
  if (entry == formula_links_.end()) {
    std::optional<WorksheetStyles::Hyperlink> result;
    auto contains_link = [](auto text, auto needle) {
      return !std::ranges::search(text, needle, [](auto a, auto b) { return base::ToLowerASCII(a) == b; }).empty();
    };
    bool candidate = contains_link(std::u16string_view(cell.formula_text), std::u16string_view(u"hyperlink"));
    if (!candidate && cell.shared_formula_id) {
      const auto& shared = worksheet_styles[sheet].shared_formulas;
      auto it = shared.find(*cell.shared_formula_id);
      candidate = it != shared.end() && contains_link(std::string_view(it->second.expression), std::string_view("hyperlink"));
    }
    if (!candidate && cell.runs.front().text.starts_with(u'='))
      candidate = contains_link(cell.Text(), std::u16string_view(u"hyperlink"));
    if (candidate) {
      auto command = CellCommand(cell);
      if (command && ContainsFunction(*command, Aggregate::kHyperlink)) {
        FormulaResults results;
        size_t visits = 0;
        std::string target;
        auto display = EvaluateSheetFormula(sheet, *command, results, visits, false, nullptr, nullptr, nullptr, &target);
        if (display && display->Operand() && !target.empty()) {
          auto& dest = result.emplace();
          dest.range = {address, address};
          if (target.starts_with('#')) {
            if (!ooxml::ResolveCellLink(target, *this, sheet, dest)) result.reset();
          } else if ((dest.external = ooxml::ExternalOfficeLink(target)).empty()) result.reset();
        }
      }
    }
    entry = formula_links_.Put(key, std::move(result));
  }
  return entry->second ? &*entry->second : nullptr;
}

Calculation OfficeDocument::OriginalResult(const Block& cell) const {
  if (cell.sheet_formula) return cell.sheet_formula->cached_result;
  if (!cell.HasStoredFormula() || !cell.formula_cache) return {};
  if (cell.error_cache) return FormulaResult{base::UTF16ToUTF8(cell.CellValueText())};
  if (cell.string_cache) return FormulaResult{cell.CellValueText()};
  if (cell.IsBooleanValue()) {
    auto text = cell.CellValueText();
    return FormulaResult{text == u"1" || text == u"true"};
  }
  if (auto n = CellNumber(cell)) return FormulaResult{*n};
  return {};
}

const FormulaResult* OfficeDocument::HeldResult(const Block& cell, const SheetCommand& command) const {
  if (!held_calculations_.empty()) {
    auto it = held_calculations_.find({cell.source_index, command.Formula()});
    if (it != held_calculations_.end() && (manual_calculation || it->second.revision == CellValueRevision()))
      return &it->second.result;
  }
  if (cell.HasStoredFormula() && !cell.sheet_formula) {
    auto it = opened_formula_results_.find(cell.source_index);
    if (it != opened_formula_results_.end() && it->second &&
        (!CellValueRevision() || !FormulaNeedsCalculation(cell))) return &*it->second;
  }
  return nullptr;
}

std::u16string OfficeDocument::PivotTooltip(size_t sheet, CellAddress address) const {
  for (const auto& pivot : worksheet_styles[sheet].pivots) {
    if (!pivot.show_data_tips || !pivot.IsValuePosition(address)) continue;
    std::u16string text;
    int measure = 0;
    auto append = [&](const auto& axis, size_t index, std::string_view role) {
      if (index >= axis.lines.size()) return;
      const auto& line = axis.lines[index];
      if (line.measure >= 0) measure = line.measure;
      for (const auto& field : pivot.fields) {
        if (field.role != role) continue;
        auto item = line.members.find(field.index);
        if (item == line.members.end()) continue;
        auto label = pivot.member_captions.find({field.index, item->second});
        if (label != pivot.member_captions.end()) text += field.name + u": " + label->second + u"\n";
      }
    };
    append(pivot.row_axis, address.row - pivot.data_origin.row, "row");
    append(pivot.column_axis, address.column - pivot.data_origin.column, "column");
    for (const auto& field : pivot.fields)
      if (field.role == "value" && measure-- == 0) { text += field.name; break; }
    VisitSheetCells(sheet, {address, address}, [&](const Block& b) {
      auto value = CellDisplay(b);
      if (!value.empty()) text += u": " + value;
      return true;
    });
    return text;
  }
  return {};
}

FormulaResult DocumentEdits::LookupArray::SequenceValue(CellAddress origin, CellAddress cell) const {
  const int64_t index = int64_t(cell.row - origin.row) * columns + cell.column - origin.column;
  const double value = std::fma(double(index), sequence->step, sequence->start);
  return std::isfinite(value) ? FormulaResult{value} : FormulaResult{"#NUM!"};
}

Calculation OfficeDocument::CalculatedValue(const Block& cell) const {
  RefreshLookupArrays();
  const CellAddress address{cell.row, cell.column};
  for (auto it = sequence_ranges_.lower_bound({cell.section, {0, 0}});
       it != sequence_ranges_.end() && it->first.first == cell.section && it->first.second <= address; ++it) {
    if (it->second.Contains(address))
      return lookup_arrays_.at(it->first).SequenceValue(it->first.second, address);
  }
  auto spill = lookup_cells_.find({cell.section, {cell.row, cell.column}});
  if (spill != lookup_cells_.end()) return spill->second.value_or(FormulaResult{std::u16string()});
  if (opening_viewport) return {};  // Only saved formula results are meaningful in a partial sheet.
  if (held_calculations_.empty()) {
    if (CurrentFormulaCache(cell)) return {};
    if (cell.calculate_always && CellValueRevision() == 0 && cell.HasStoredFormula()) {
      auto it = opened_formula_results_.find(cell.source_index);
      if (it != opened_formula_results_.end()) return it->second;
    }
  }
  const auto revision = CellValueRevision();
  const auto key = std::pair(cell.section, CellAddress{cell.row, cell.column});
  if (displayed_revision_ == revision) {
    auto cached = displayed_results_.cells.find(key);
    if (cached != displayed_results_.cells.end() && cached->second) return cached->second;
  }
  auto command = CellCommand(cell);
  if (!command) return {};
  if (auto* value = HeldResult(cell, *command)) return *value;
  if (manual_calculation || CurrentFormulaCache(cell)) return {};
  auto result = EvaluateForDisplay(cell.section, *command);
  if (result) displayed_results_.cells.insert_or_assign(key, result);
  return result;
}

Calculation OfficeDocument::EvaluateForDisplay(size_t section, const SheetCommand& command) const {
  // Cells and conditional formatting read the same dependency values and
  // lookup indexes until an edit or an explicit recalculation starts a new cycle.
  const auto revision = CellValueRevision();
  if (displayed_revision_ != revision ||
      displayed_results_.cells.size() + displayed_results_.lookup_entries >= kMaxDocumentBlocks) {
    displayed_results_ = {};
    displayed_revision_ = revision;
  }
  size_t visits = 0;
  return EvaluateSheetFormula(section, command, displayed_results_, visits, false);
}

Calculation OfficeDocument::Evaluate(size_t section, const SheetCommand& command) const {
  FormulaResults results;
  size_t visits = 0;
  return EvaluateSheetFormula(section, command, results, visits, false);
}

std::optional<SheetCommand::RangeArgument> OfficeDocument::EvaluateReference(size_t sheet, const SheetCommand& command) const {
  FormulaResults results;
  size_t visits = 0;
  std::optional<SheetCommand::RangeArgument> reference;
  EvaluateSheetFormula(sheet, command, results, visits, false, nullptr, nullptr, &reference);
  return reference;
}

std::optional<double> OfficeDocument::Summarize(size_t section, const SheetCommand& command) const {
  auto value = Evaluate(section, command);
  return value ? value->Number() : std::nullopt;
}

void OfficeDocument::IndexFormulaDependencies(bool include_edits) {
  auto index = std::make_unique<DependencyIndex>();
  // The dependency pass already visits every formula. Reuse it to seed the
  // spill index so opening does not need a second pass over the entire sheet.
  std::set<FormulaCell> candidates;
  for (size_t sheet = 0; sheet < worksheet_styles.size(); ++sheet) {
    for (const auto& entry : worksheet_styles[sheet].data_tables) candidates.emplace(sheet, entry.first);
    for (const auto& entry : worksheet_styles[sheet].lookup_arrays) candidates.emplace(sheet, entry.first);
  }
  size_t edges = 0;
  for (const auto& cell : blocks) {
    if (!include_edits && !cell.HasStoredFormula()) continue;
    const auto command = CellCommand(cell);
    const FormulaCell target{cell.section, {cell.row, cell.column}};
    if (command && command->MaySpill() && (cell.sheet_formula ||
        (!cell.HasStoredFormula() && include_edits) || (cell.editable && LookupExpression(cell.formula_text, false))))
      candidates.insert(target);
    // Undo may restore the original precedents after a dependency rebuild.
    if (cell.original_formula_value && !cell.HasStoredFormula()) index->always.insert(target);
    if (!cell.HasStoredFormula() && !command) continue;
    const bool volatile_formula = command && ContainsFunction(*command, Aggregate::kToday, Aggregate::kNow, Aggregate::kRand, Aggregate::kRandBetween, Aggregate::kRandArray, Aggregate::kIndirect, Aggregate::kOffset);
    index->volatile_on_open |= volatile_formula;
    if (!command || !cell.formula_cache ||
        cell.calculate_always || volatile_formula) index->always.insert(target);
    if (!command) continue;
    auto add = [&](size_t sheet, const CellRange& range) {
      auto& users = range.first == range.last ? index->direct[{sheet, range.first}] :
                                               index->ranges[sheet][{range.first, range.last}];
      if (users.empty() || users.back() != target) { users.push_back(target); ++edges; }
    };
    auto ranges = [&](auto& self, const SheetCommand& node) -> void {
      if (node.operation == Aggregate::kGetPivotData && node.arguments.size() >= 2) {
        auto* ref = std::get_if<SheetCommand::RangeArgument>(&node.arguments[1]);
        if (ref && ref->sheet < worksheet_styles.size())
          for (const auto& report : worksheet_styles[ref->sheet].pivots)
            if (report.ReferencedBy(ref->cells)) add(ref->sheet, report.result);
      }
      for (const auto& arg : node.arguments) {
        const auto* nested = std::get_if<SheetCommand::Subexpression>(&arg);
        if (!nested) continue;
        if ((*nested)->operation == Aggregate::kRange && (*nested)->arguments.size() == 2) {
          auto a = RangeEndpoint((*nested)->arguments.front()), b = RangeEndpoint((*nested)->arguments.back());
          if (a && b && a->sheet == b->sheet) {
            index->computed[a->sheet].push_back({target, *nested, Enclose(a->cells, b->cells)});
            ++edges;
          } else index->always.insert(target);
        }
        self(self, **nested);
      }
    };
    if (!volatile_formula) ranges(ranges, *command);
    if (command->arguments.empty()) add(cell.section, command->range);
    AnyReference(*command, [&](const SheetCommand::RangeArgument& ref) {
      add(ref.sheet, ref.cells);
      return false;
    }, ReferenceUse::kIndex);
    if (edges > 4 * kMaxDocumentBlocks) { dependencies_.reset(); return; }
  }
  lookup_candidates_ = std::move(candidates);
  dependencies_ = std::move(index);
}

bool OfficeDocument::CollectDirtyFormulas(size_t first_change, std::set<FormulaCell>& dirty) const {
  dirty.clear();
  if (!dependencies_ || script_revision_ || !lookup_arrays_.empty()) return false;
  dirty = dependencies_->always;
  std::vector<FormulaCell> pending(dirty.begin(), dirty.end());
  auto mark = [&](const FormulaCell& key) {
    if (dirty.insert(key).second) pending.push_back(key);
  };
  // Imported references remain valid for unchanged formulas. An edited formula
  // can introduce new precedents, so keep it as a root on subsequent passes.
  for (size_t i = 0; i < position_; ++i) {
    const auto& edit = history_[i];
    if (!edit.added_worksheets.empty()) return false;
    auto seed = [&](const FormulaCell& key) {
      if (i < first_change) {
        const size_t pos = CellPosition(key.first, key.second);
        if (pos >= blocks.size()) return;
        const auto& block = blocks[pos];
        if (block.section != key.first || block.row != key.second.row || block.column != key.second.column ||
            (!block.HasStoredFormula() && !EnteredFormula(block))) return;
      }
      mark(key);
    };
    if (edit.sheet_cell) seed(*edit.sheet_cell);
    for (const auto& [key, prior] : edit.script_cells) seed(key);
  }
  std::set<const std::vector<FormulaCell>*> consumed;
  // Narrow an INDEX endpoint using literal selectors and current scalar cells.
  // A calculated selector keeps the conservative envelope, avoiding recursive
  // recalculation while the dirty set itself is being constructed.
  auto endpoint = [&](const SheetCommand::Argument& arg) {
    auto bounds = RangeEndpoint(arg).value().cells;
    auto* node = std::get_if<SheetCommand::Subexpression>(&arg);
    if (!node) return bounds;
    int row = 1, col = (*node)->arguments.size() == 2 && bounds.Height() > 1 ? 0 : 1;
    for (size_t k = 1; k < std::min<size_t>(3, (*node)->arguments.size()); ++k) {
      auto* expr = std::get_if<SheetCommand::Subexpression>(&(*node)->arguments[k]);
      if (!expr || (*expr)->arguments.size() != 1) return bounds;
      const auto& selector = (*expr)->arguments.front();
      std::optional<double> number;
      if (auto* literal = std::get_if<double>(&selector)) number = *literal;
      else if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&selector);
               ref && !ref->spill_anchor && ref->cells.first == ref->cells.last) {
        number = 0;
        if (!VisitStoredSheetCells(ref->sheet, ref->cells, [&](const Block& cell) {
              if (cell.HasStoredFormula() || EnteredFormula(cell)) return false;
              number = CellNumber(cell);
              return number.has_value();
            })) return bounds;
      }
      const bool horizontal = k == 2 || ((*node)->arguments.size() == 2 && bounds.Height() == 1);
      if (!number || !std::isfinite(*number) || *number < 0 ||
          *number > (horizontal ? bounds.Width() : bounds.Height())) return bounds;
      (horizontal ? col : row) = int(*number);
    }
    if (row) bounds.last.row = bounds.first.row += row - 1;
    if (col) bounds.last.column = bounds.first.column += col - 1;
    return bounds;
  };
  std::map<const DependencyIndex::ComputedRange*, CellRange> actual;
  size_t comparisons = 0;
  for (size_t i = 0; i < pending.size(); ++i) {
    const auto [sheet, address] = pending[i];
    auto direct = dependencies_->direct.find({sheet, address});
    if (direct != dependencies_->direct.end()) for (const auto& user : direct->second) mark(user);
    if (auto candidates = dependencies_->computed.find(sheet); candidates != dependencies_->computed.end()) {
      for (const auto& entry : candidates->second) {
        if (++comparisons > 8 * kMaxDocumentBlocks) return false;
        if (!entry.envelope.Contains(address) || dirty.contains(entry.user)) continue;
        auto [it, fresh] = actual.try_emplace(&entry);
        if (fresh) {
          const auto& args = entry.expression->arguments;
          it->second = Enclose(endpoint(args.front()), endpoint(args.back()));
        }
        if (it->second.Contains(address)) mark(entry.user);
      }
    }
    auto ranges = dependencies_->ranges.find(sheet);
    if (ranges == dependencies_->ranges.end()) continue;
    for (const auto& [ends, users] : ranges->second) {
      if (ends.first.row > address.row) break;
      if (++comparisons > 8 * kMaxDocumentBlocks) return false;
      if (CellRange{ends.first, ends.second}.Contains(address) && consumed.insert(&users).second)
        for (const auto& user : users) mark(user);
    }
  }
  return true;
}

bool OfficeDocument::FormulaNeedsCalculation(const Block& cell) const {
  if (!dependencies_ || script_revision_ || WorkbookRequestsCalculation() || worksheet_styles[cell.section].recalc_on_load) return true;
  if (dirty_revision_ != CellValueRevision()) {
    dirty_revision_ = CellValueRevision();
    all_formulas_dirty_ = !CollectDirtyFormulas(0, dirty_formulas_);
  }
  return all_formulas_dirty_ || dirty_formulas_.contains({cell.section, {cell.row, cell.column}});
}

double OfficeDocument::CalculationDateTime() const {
  // Scalar formulas, spill producers, and iterative passes share a clock.
  const auto revision = CellValueRevision();
  if (calculation_date_time_ && calculation_date_time_->first == revision)
    return calculation_date_time_->second;
  base::Time::Exploded local;
  base::Time::Now().LocalExplode(&local);
  using namespace std::chrono;
  const sys_days today = year(local.year) / local.month / local.day_of_month;
  const sys_days epoch = date1904 ? year(1904)/1/1 : year(1899)/12/31;
  const int milliseconds = ((local.hour * 60 + local.minute) * 60 + local.second) * 1000 + local.millisecond;
  const double serial = (today - epoch).count() + (!date1904 && today >= sys_days(year(1900)/3/1)) +
                        milliseconds / 86400000.;
  calculation_date_time_.emplace(revision, serial);
  return serial;
}

void OfficeDocument::RecalculateOnOpen() {
  calculation_date_time_.reset();
  random_seeds_.clear();
  auto profile = ProfileSheetFormulas("open-recalculation");
  IndexFormulaDependencies();
  const bool full = !manual_calculation && (WorkbookRequestsCalculation() ||
      std::ranges::any_of(worksheet_styles, &WorksheetStyles::recalc_on_load));
  // Recompute spill producers with their precedents once, before scalar dependents.
  RefreshLookupArrays(full);
  if (manual_calculation) return;
  bool changed_table = false;
  for (const auto& [key, array] : lookup_arrays_) {
    const auto& tables = worksheet_styles[key.first].data_tables;
    auto table = tables.find(key.second);
    if (table == tables.end()) continue;
    const auto& range = table->second.results;
    size_t matched = 0;
    VisitStoredSheetCells(key.first, range, [&](const Block& block) {
      const size_t i = (block.row - range.first.row) * range.Width() + block.column - range.first.column;
      auto cached = block.HasStoredFormula() ? OriginalResult(block) : ScalarValue(block, {});
      if (cached != array.values[i]) return false;
      ++matched;
      return true;
    });
    if (matched != array.values.size()) { changed_table = true; break; }
  }
  if (changed_table) ++calculation_generation_;
  if (full || changed_table) CalculateWorkbook(true, true);
  else if (dependencies_ && dependencies_->volatile_on_open) {
    // At open there are no edited formulas outside the dependency index.
    // An incomplete index or a spill dependency still needs the general pass.
    std::set<FormulaCell> pending;
    if (!iterative_calculation && CollectDirtyFormulas(0, pending)) {
      dirty_formulas_ = std::move(pending);
      all_formulas_dirty_ = false;
      dirty_revision_ = CellValueRevision();
      CalculateWorkbook(false, false, {}, &dirty_formulas_);
    } else {
      all_formulas_dirty_ = true;
      dirty_revision_ = CellValueRevision();
      CalculateWorkbook(false);
    }
  } else if (std::ranges::any_of(blocks, [](const Block& cell) { return cell.calculate_always; }))
    CalculateWorkbook(true);
  else if (!dependencies_) CalculateWorkbook(false, true);
}

namespace {
template<class Map>
auto EntriesOnSheet(Map& map, size_t sheet) {
  return std::ranges::subrange(map.lower_bound({sheet, CellAddress{0, 0}}),
                               map.lower_bound({sheet + 1, CellAddress{0, 0}}));
}

// The dense cache holds only the first value of a lazy sequence.
auto SequenceParameters(const std::map<DocumentEdits::CellKey, CellRange>& ranges,
                        const std::map<DocumentEdits::CellKey, DocumentEdits::LookupArray>& arrays,
                        std::optional<size_t> sheet = std::nullopt) {
  std::map<DocumentEdits::CellKey, std::tuple<CellAddress, double, double>> parameters;
  const auto entries = sheet ? EntriesOnSheet(ranges, *sheet) : std::ranges::subrange(ranges.begin(), ranges.end());
  for (const auto& [key, area] : entries) {
    const auto& sequence = *arrays.at(key).sequence;
    parameters.emplace(key, std::tuple(area.last, sequence.start, sequence.step));
  }
  return parameters;
}
}  // namespace

void OfficeDocument::RecalculateWorksheet(size_t sheet) {
  if (sheet >= worksheet_styles.size() || sheet_locked[sheet] || opening_viewport) return;
  calculation_date_time_.reset();
  random_seeds_.erase(sheet);
  if (!lookup_candidates_) RefreshLookupArrays();
  // The worksheet pass may read spill ranges recursively. Keep those reads
  // on the current cache without marking other sheets up to date afterwards.
  base::AutoReset<std::optional<uint64_t>> scoped_revision(&lookup_revision_, CellValueRevision());
  const auto entries = EntriesOnSheet(lookup_cells_, sheet);
  decltype(lookup_cells_) previous(entries.begin(), entries.end());
  const auto sequences = SequenceParameters(sequence_ranges_, lookup_arrays_, sheet);
  RefreshLookupArrays(true, true, nullptr, sheet);
  if (!std::ranges::equal(previous, EntriesOnSheet(lookup_cells_, sheet)) ||
      sequences != SequenceParameters(sequence_ranges_, lookup_arrays_, sheet)) ++calculation_generation_;
  dirty_revision_.reset();
  CalculateWorkbook(false, WorkbookRequestsCalculation() || worksheet_styles[sheet].recalc_on_load, sheet);
}

void OfficeDocument::RebuildWorkbookCalculation() {
  lookup_candidates_.reset();
  dirty_revision_.reset();
  IndexFormulaDependencies(true);
  RecalculateWorkbook(true);
}

void OfficeDocument::RecalculateWorkbook(bool full, bool explicit_recalculation) {
  calculation_date_time_.reset();
  random_seeds_.clear();
  auto previous = std::move(lookup_cells_);
  const auto sequences = SequenceParameters(sequence_ranges_, lookup_arrays_);
  RefreshLookupArrays(true, explicit_recalculation);
  if (previous != lookup_cells_ || sequences != SequenceParameters(sequence_ranges_, lookup_arrays_))
    ++calculation_generation_;
  dirty_revision_.reset();
  CalculateWorkbook(false, full || WorkbookRequestsCalculation() ||
      std::ranges::any_of(worksheet_styles, &WorksheetStyles::recalc_on_load));
}

void OfficeDocument::CalculateWorkbook(bool opening, bool full, std::optional<size_t> only_sheet,
                                       const std::set<FormulaCell>* candidates) {
  const bool always_only = opening && !full;
  bool completed = full && !only_sheet && !opening_viewport && can_save_workbook_view;
  for (size_t sheet = 0; completed && sheet < worksheet_styles.size(); ++sheet) {
    const auto& styles = worksheet_styles[sheet];
    if (!styles.chart_sheet && sheet_locked[sheet]) completed = false;
    for (const auto& range : styles.array_results)
      if (!styles.fixed_formula_arrays.contains(range.first)) completed = false;
    for (const auto& [origin, range] : styles.lookup_arrays)
      if (!lookup_arrays_.contains({sheet, origin})) completed = false;
    for (const auto& [origin, table] : styles.data_tables)
      if (!lookup_arrays_.contains({sheet, origin}) || (opening && automatic_except_tables)) completed = false;
  }
  if (full) fully_calculated_revision_.reset();
  displayed_revision_.reset();
  conditional_expressions_.Clear();
  size_t section = SIZE_MAX, visits = 0;
  FormulaResults results;
  results.only_sheet = only_sheet;
  results.use_clean_caches = !opening && !full && !iterative_calculation && dependencies_ != nullptr;
  auto cells = base::span(blocks);
  if (only_sheet) {
    auto section_cells = std::ranges::equal_range(cells, *only_sheet, {}, &Block::section);
    cells = base::span(section_cells);
  }
  if (results.use_clean_caches && last_calculation_) {
    const auto [prior, revision] = *last_calculation_;
    std::set<FormulaCell> dirty;
    if (prior <= position_ && (!prior || history_[prior - 1].cell_value_revision == revision) &&
        CollectDirtyFormulas(prior, dirty)) {
      for (const auto& cell : cells) {
        const FormulaCell key{cell.section, {cell.row, cell.column}};
        if (dirty.contains(key) || !cell.HasStoredFormula()) continue;
        auto it = held_calculations_.lower_bound({cell.source_index, {}});
        for (; it != held_calculations_.end() && it->first.first == cell.source_index; ++it) {
          if (it->second.revision != revision) continue;
          auto command = CellCommand(cell);
          if (!command || it->first.second != command->Formula()) continue;
          it->second.revision = CellValueRevision();
          results.cells.emplace(key, it->second.result);
          break;
        }
      }
    }
  }
  calculation_candidates += candidates ? candidates->size() : cells.size();
  auto calculate = [&](const Block& cell) {
    if (always_only && !cell.calculate_always) return;
    if (!opening && sheet_locked[cell.section]) {
      if (cell.HasStoredFormula()) completed = false;
      return;
    }
    if (!candidates && results.use_clean_caches && cell.HasStoredFormula() && !FormulaNeedsCalculation(cell)) return;
    auto command = CellCommand(cell);
    if (!command || command->operation == Aggregate::kUnevaluated) {
      if (completed && (cell.HasStoredFormula() || cell.sheet_formula || EnteredFormula(cell)) &&
          !lookup_arrays_.contains({cell.section, {cell.row, cell.column}})) completed = false;
      if (always_only) opened_formula_results_.try_emplace(cell.source_index);
      return;
    }
    if (section != cell.section) {
      section = cell.section;
      if (results.cells.size() + results.lookup_entries >= kMaxDocumentBlocks) {
        results.cells.clear();
        results.lookups.clear();
        results.lookup_entries = 0;
      }
      visits = 0;
    }
    auto [entry, inserted] = results.cells.try_emplace({section, {cell.row, cell.column}});
    if (always_only) visits = 0;
    auto projected = lookup_cells_.find({section, {cell.row, cell.column}});
    if (projected != lookup_cells_.end()) entry->second = projected->second;
    else if (inserted || (always_only && !entry->second))
      entry->second = EvaluateSheetFormula(section, *command, results, visits, !always_only);
    if (always_only) {
      opened_formula_results_.emplace(cell.source_index, entry->second);
      if (entry->second && entry->second != OriginalResult(cell)) ++calculation_generation_;
      return;
    }
    if (!entry->second) { completed = false; return; }
    const auto* held = HeldResult(cell, *command);
    auto previous = held ? Calculation(*held) : OriginalResult(cell);
    if (previous != entry->second) ++calculation_generation_;
    // Keep the corrected opening value as the baseline for unrelated edits.
    // The XML cache remains separate so saving can detect what to write.
    if (full && !CellValueRevision() && cell.HasStoredFormula()) {
      if (entry->second != OriginalResult(cell)) opened_formula_results_[cell.source_index] = entry->second;
      else opened_formula_results_.erase(cell.source_index);
    }
    held_calculations_.insert_or_assign({cell.source_index, command->Formula()},
                                        HeldCalculation{*entry->second, CellValueRevision()});
  };
  if (candidates) {
    size_t pos = 0;
    for (const auto& [sheet, address] : *candidates) {
      auto matches = [&](const Block& cell) {
        return cell.section == sheet && cell.row == address.row && cell.column == address.column;
      };
      // Adjacent formulas are common in filled columns and table rows.
      if (pos >= cells.size()) break;
      if (!matches(cells[pos])) pos = CellPosition(sheet, address);
      if (pos < cells.size() && matches(cells[pos])) calculate(cells[pos++]);
    }
  } else for (const auto& cell : cells) calculate(cell);
  if (completed) {
    const bool pending = !calculation_complete || full_calculation_on_load ||
        std::ranges::any_of(worksheet_styles, &WorksheetStyles::recalc_on_load);
    calculation_complete = true;
    full_calculation_on_load = false;
    for (auto& styles : worksheet_styles) styles.recalc_on_load = false;
    fully_calculated_revision_ = CellValueRevision();
    if (pending) {
      calculation_flags_changed_ = true;
      ++calculation_generation_;
    }
  }
  if (!always_only) {
    if (full) dirty_revision_.reset();
    if (only_sheet) {
      last_calculation_.reset();
      std::erase_if(results.cells, [&](const auto& entry) { return entry.first.first != *only_sheet; });
      results.only_sheet.reset();
    } else last_calculation_.emplace(position_, CellValueRevision());
    displayed_revision_ = CellValueRevision();
    displayed_results_ = std::move(results);
    displayed_results_.use_clean_caches = false;
  }
}

void OfficeDocument::RefreshStoredFormulaCaches(ParagraphEdits& edits) const {
  std::set<size_t> changed_sheets;
  for (const auto& cell : blocks)
    if (edits.contains(cell.source_index)) changed_sheets.insert(cell.section);
  const bool indexed_edit = dependencies_ && !changed_sheets.empty();
  if (!indexed_edit && !manual_calculation && !changed_sheets.empty() && sections.size() > 1) {
    // A summary can depend on a sheet which is itself only an intermediate.
    std::map<size_t, std::set<size_t>> dependents;
    for (const auto& cell : blocks) {
      auto command = CellCommand(cell);
      if (!command) continue;
      // A text reference may resolve to a different worksheet after any edit.
      if (ContainsFunction(*command, Aggregate::kIndirect, Aggregate::kOffset, Aggregate::kRange)) changed_sheets.insert(cell.section);
      AnyReference(*command, [&](const SheetCommand::RangeArgument& ref) {
        if (ref.sheet != cell.section) dependents[ref.sheet].insert(cell.section);
        return false;
      });
    }
    std::vector<size_t> pending(changed_sheets.begin(), changed_sheets.end());
    for (size_t i = 0; i < pending.size(); ++i) {
      auto found = dependents.find(pending[i]);
      if (found == dependents.end()) continue;
      for (size_t sheet : found->second)
        if (changed_sheets.insert(sheet).second) pending.push_back(sheet);
    }
  }
  size_t section = SIZE_MAX, visits = 0;
  FormulaResults results;
  for (const auto& cell : blocks) {
    if (cell.sheet_formula || !cell.HasStoredFormula()) continue;
    auto command = CellCommand(cell);
    if (!command) continue;
    Calculation value;
    if (auto* held = HeldResult(cell, *command)) value = *held;
    else {
      if (manual_calculation || (!indexed_edit && !changed_sheets.contains(cell.section)) ||
          !FormulaNeedsCalculation(cell)) continue;
      if (section != cell.section) {
        section = cell.section;
        results.cells.clear();
        results.lookups.clear();
        results.lookup_entries = 0;
        visits = 0;
      }
      auto [entry, inserted] = results.cells.try_emplace({section, {cell.row, cell.column}});
      if (inserted) entry->second = EvaluateSheetFormula(section, *command, results, visits, false);
      value = entry->second;
    }
    if (value == OriginalResult(cell) && (value || !cell.formula_cache)) continue;
    auto& edit = edits[cell.source_index];
    edit.refresh_cache = true;
    edit.refreshed_cache = value;
  }
}

namespace {

std::optional<double> ParseTimeOfDay(std::string_view text) {
  text = base::TrimWhitespaceASCII(text, base::TRIM_ALL);
  const bool am = base::EndsWith(text, "AM", base::CompareCase::INSENSITIVE_ASCII);
  const bool pm = base::EndsWith(text, "PM", base::CompareCase::INSENSITIVE_ASCII);
  if (am || pm) text = base::TrimWhitespaceASCII(text.substr(0, text.size() - 2), base::TRIM_TRAILING);
  const auto colon = text.find(':');
  if (colon != 1 && colon != 2) return {};
  const auto minutes = text.substr(colon + 1, 2);
  int h, m;
  if (text.substr(0, colon).find_first_not_of("0123456789") != text.npos ||
      !base::StringToInt(text.substr(0, colon), &h) || h > 23 || minutes.size() != 2 ||
      minutes.find_first_not_of("0123456789") != text.npos ||
      !base::StringToInt(minutes, &m) || m > 59) return {};
  if (am || pm) {
    if (!h || h > 12) return {};
    h = h % 12 + (pm ? 12 : 0);
  }
  double seconds = 0;
  if (text.size() > colon + 3) {
    const auto tail = text.substr(colon + 4);
    if (text[colon + 3] != ':' || tail.size() < 2 ||
        tail.substr(0, 2).find_first_not_of("0123456789") != tail.npos ||
        (tail.size() > 2 && (tail[2] != '.' || tail.size() == 3 ||
                             tail.substr(3).find_first_not_of("0123456789") != tail.npos)) ||
        !base::StringToDouble(tail, &seconds) || seconds >= 60) return {};
  }
  return (h * 3600 + m * 60 + seconds) / 86400.;
}

// Excel supplies the current year when a date contains only a month and day.
std::optional<double> MonthDayInCurrentYear(std::u16string_view text) {
  UErrorCode status = U_ZERO_ERROR;
  std::unique_ptr<UDateTimePatternGenerator, decltype(&udatpg_close)> patterns(udatpg_open(nullptr, &status), udatpg_close);
  if (U_FAILURE(status)) return {};
  base::Time::Exploded today;
  base::Time::Now().LocalExplode(&today);
  for (std::u16string_view skeleton : {u"Md", u"MMMd", u"MMMMd"}) {
    status = U_ZERO_ERROR;
    std::array<char16_t, 128> pattern;
    int length = udatpg_getBestPattern(patterns.get(), skeleton.data(), skeleton.size(), pattern.data(), pattern.size(), &status);
    if (U_FAILURE(status)) continue;
    std::unique_ptr<UDateFormat, decltype(&udat_close)> parser(
        udat_open(UDAT_PATTERN, UDAT_PATTERN, nullptr, u"UTC", 3, pattern.data(), length, &status), udat_close);
    if (U_FAILURE(status)) continue;
    std::unique_ptr<UCalendar, decltype(&ucal_close)> calendar(ucal_clone(udat_getCalendar(parser.get()), &status), ucal_close);
    if (U_FAILURE(status)) continue;
    const auto jan1 = std::chrono::sys_days(std::chrono::year(today.year) / 1 / 1);
    ucal_setMillis(calendar.get(), jan1.time_since_epoch().count() * 86400000., &status);
    ucal_setAttribute(calendar.get(), UCAL_LENIENT, false);
    udat_setLenient(parser.get(), false);
    int32_t end = 0;
    udat_parseCalendar(parser.get(), calendar.get(), text.data(), text.size(), &end, &status);
    const double ms = ucal_getMillis(calendar.get(), &status);
    if (U_SUCCESS(status) && end == static_cast<int32_t>(text.size())) return ms / 86400000.;
  }
  return {};
}

FormulaResult ParseValueText(std::u16string_view source, Aggregate operation, bool date1904) {
  const bool date_value = operation == Aggregate::kDateValue;
  const bool time_value = operation == Aggregate::kTimeValue;
  auto text = base::TrimWhitespace(source, base::TRIM_ALL);
  if (text.empty()) return FormulaResult{"#VALUE!"};
  auto utf8 = base::UTF16ToUTF8(text);
  if (!date_value && !time_value && utf8.find_first_not_of("0123456789+-Ee") == utf8.npos) {
    if (auto number = ParseSheetNumber(utf8)) return FormulaResult{*number};
  }
  if (!date_value) {
    if (auto time = ParseTimeOfDay(utf8)) return FormulaResult{*time};
  }
  auto temporal = [&](double serial) -> FormulaResult {
    if (date_value && (serial < (date1904 ? 0 : 1) || serial >= (date1904 ? 2957004 : 2958466)))
      return FormulaResult{"#VALUE!"};
    return FormulaResult{date_value ? std::floor(serial) : time_value ? serial - std::floor(serial) : serial};
  };
  if (auto serial = ExcelDateSerial(utf8, date1904)) return temporal(*serial);
  std::optional<double> clock_part;
  if (date_value || time_value) {
    const auto colon = utf8.find(':');
    const auto date_end = colon == utf8.npos ? utf8.npos : utf8.find_last_of(" T", colon);
    if (date_end != utf8.npos && date_end > 0) {
      if (auto clock = ParseTimeOfDay(std::string_view(utf8).substr(date_end + 1))) {
        clock_part = *clock;
        utf8.resize(date_end);
        if (auto day = ExcelDateSerial(utf8, date1904)) return temporal(*day + *clock_part);
        text = base::TrimWhitespace(text.substr(0, base::UTF8ToUTF16(utf8).size()), base::TRIM_ALL);
      }
    }
  }
  if (!time_value && !date_value) for (auto style : {UNUM_DECIMAL, UNUM_PERCENT, UNUM_CURRENCY, UNUM_SCIENTIFIC}) {
    UErrorCode status = U_ZERO_ERROR;
    std::unique_ptr<UNumberFormat, decltype(&unum_close)> parser(
        unum_open(style, nullptr, 0, nullptr, nullptr, &status), unum_close);
    if (U_FAILURE(status)) continue;
    int32_t end = 0;
    double value = unum_parseDouble(parser.get(), text.data(), text.size(), &end, &status);
    if (U_SUCCESS(status) && end == static_cast<int32_t>(text.size()) && std::isfinite(value)) return FormulaResult{value};
  }
  for (auto date : {UDAT_SHORT, UDAT_MEDIUM, UDAT_LONG, UDAT_NONE}) {
    for (auto time : {UDAT_NONE, UDAT_SHORT, UDAT_MEDIUM}) {
      if (date == UDAT_NONE && (time == UDAT_NONE || date_value || clock_part)) continue;
      UErrorCode status = U_ZERO_ERROR;
      std::unique_ptr<UDateFormat, decltype(&udat_close)> parser(
          udat_open(time, date, nullptr, u"UTC", 3, nullptr, 0, &status), udat_close);
      if (U_FAILURE(status)) continue;
      udat_setLenient(parser.get(), false);
      int32_t end = 0;
      double days = udat_parse(parser.get(), text.data(), text.size(), &end, &status) / 86400000.;
      if (U_FAILURE(status) || end != static_cast<int32_t>(text.size())) continue;
      if (date == UDAT_NONE) return FormulaResult{days - std::floor(days)};
      double serial = days + (date1904 ? 24107 : 25569);
      if (!date1904 && serial < 61) --serial;
      if (serial >= 0) return temporal(serial + clock_part.value_or(0));
    }
  }
  if (date_value || time_value) {
    if (auto days = MonthDayInCurrentYear(text)) return temporal(*days + (date1904 ? 24107 : 25569) + clock_part.value_or(0));
  }
  return FormulaResult{"#VALUE!"};
}

std::optional<double> OperandNumber(const SheetOperand& operand) {
  if (const auto* number = std::get_if<double>(&operand)) return *number;
  if (const auto* text = std::get_if<std::u16string>(&operand))
    return ParseSheetNumber(base::UTF16ToUTF8(base::TrimWhitespace(*text, base::TRIM_ALL)));
  if (const auto* flag = std::get_if<bool>(&operand)) return *flag ? 1.0 : 0.0;
  return 0.0;
}

bool FormulaIsTrue(const Calculation& result) {
  if (!result) return false;
  if (auto* flag = std::get_if<bool>(&result->value)) return *flag;
  return result->Number().value_or(0) != 0;
}

std::optional<bool> LookupMode(const SheetOperand& operand) {
  if (auto value = OperandNumber(operand)) return *value != 0;
  const auto* text = std::get_if<std::u16string>(&operand);
  if (text && base::EqualsCaseInsensitiveASCII(*text, u"TRUE")) return true;
  if (text && base::EqualsCaseInsensitiveASCII(*text, u"FALSE")) return false;
  return {};
}

int CompareOperands(SheetOperand left, SheetOperand right) {
  auto blank_as = [](const SheetOperand& other) -> SheetOperand {
    return std::visit([](const auto& value) -> SheetOperand { return std::decay_t<decltype(value)>{}; }, other);
  };
  if (std::holds_alternative<std::monostate>(left)) left = blank_as(right);
  if (std::holds_alternative<std::monostate>(right)) right = blank_as(left);
  if (auto* text = std::get_if<std::u16string>(&left)) *text = base::i18n::FoldCase(*text);
  if (auto* text = std::get_if<std::u16string>(&right)) *text = base::i18n::FoldCase(*text);
  return left < right ? -1 : left == right ? 0 : 1;
}

class ExcelRegex {
 public:
  bool Compile(std::u16string_view text, bool ignore_case, bool captures = false) {
    const auto pattern = base::UTF16ToUTF8(text);
    int error;
    PCRE2_SIZE offset;
    code_.reset(pcre2_compile(reinterpret_cast<PCRE2_SPTR>(pattern.data()), pattern.size(),
        PCRE2_UTF | PCRE2_UCP | (ignore_case ? PCRE2_CASELESS : 0), &error, &offset, nullptr));
    if (!code_) return false;
    data_.reset(captures ? pcre2_match_data_create_from_pattern(code_.get(), nullptr) : pcre2_match_data_create(1, nullptr));
    context_.reset(pcre2_match_context_create(nullptr));
    if (!data_ || !context_) return false;
    pcre2_set_match_limit(context_.get(), 100000);
    pcre2_set_depth_limit(context_.get(), 512);
    return true;
  }
  std::optional<bool> Matches(std::u16string_view text) const {
    const auto subject = base::UTF16ToUTF8(text);
    const int status = pcre2_match(code_.get(), reinterpret_cast<PCRE2_SPTR>(subject.data()),
        subject.size(), 0, 0, data_.get(), context_.get());
    if (status == PCRE2_ERROR_NOMATCH) return false;
    if (status < 0) return {};
    return true;
  }
  Calculation Extract(std::u16string_view text, int mode, DocumentEdits::LookupArray* array) const {
    const auto subject = base::UTF16ToUTF8(text);
    DocumentEdits::LookupArray output;
    bool overflow = false;
    if (!VisitMatches(subject, [&](size_t, uint32_t, base::span<const size_t> positions) {
          const size_t groups = mode == 2 ? positions.size() / 2 : 1;
          for (size_t group = mode == 2 ? 1 : 0; group < groups; ++group) {
            const size_t begin = positions[2 * group], end = positions[2 * group + 1];
            if (output.values.size() >= kMaxDocumentBlocks) { overflow = true; return false; }
            output.values.push_back(FormulaResult{begin == PCRE2_UNSET ? std::u16string() :
                base::UTF8ToUTF16(std::string_view(subject).substr(begin, end - begin))});
            if (!array) return false;
          }
          return mode == 1;
        })) return FormulaResult{"#VALUE!"};
    if (overflow) return FormulaResult{"#SPILL!"};
    if (output.values.empty()) return FormulaResult{"#N/A"};
    if (!array || mode == 0) return std::move(output.values.front());
    output.columns = mode == 2 ? static_cast<int>(output.values.size()) : 1;
    *array = std::move(output);
    return array->values.front();
  }

  Calculation Replace(std::u16string_view text, std::u16string_view replacement, double occurrence) const {
    const auto subject = base::UTF16ToUTF8(text);
    const auto format = base::UTF16ToUTF8(replacement);
    size_t start = 0;
    uint32_t options = PCRE2_SUBSTITUTE_UNSET_EMPTY;
    if (occurrence == 0) options |= PCRE2_SUBSTITUTE_GLOBAL;
    else {
      if (occurrence < 0) {
        size_t count = 0;
        if (!VisitMatches(subject, [&](size_t, uint32_t, base::span<const size_t>) {
              ++count;
              return true;
            })) return FormulaResult{"#VALUE!"};
        occurrence += double(count) + 1;
        if (occurrence < 1) return FormulaResult{std::u16string(text)};
      }
      size_t count = 0;
      bool found = false;
      if (!VisitMatches(subject, [&](size_t offset, uint32_t flags, base::span<const size_t>) {
            if (++count != occurrence) return true;
            found = true;
            start = offset;
            options |= flags | PCRE2_SUBSTITUTE_MATCHED;
            return false;
          })) return FormulaResult{"#VALUE!"};
      if (!found) return FormulaResult{std::u16string(text)};
    }
    // Bound the native output before allocating it. A UTF-16 code unit takes
    // at most three UTF-8 bytes, and PCRE2 also writes a terminating zero.
    constexpr size_t max_buffer = 3 * 32767 + 1;
    std::string buffer(std::min(max_buffer, subject.size() + format.size() + 1), '\0');
    for (;;) {
      size_t size = buffer.size();
      const int status = pcre2_substitute(code_.get(), reinterpret_cast<PCRE2_SPTR>(subject.data()),
          subject.size(), start, options, data_.get(), context_.get(), reinterpret_cast<PCRE2_SPTR>(format.data()),
          format.size(), reinterpret_cast<PCRE2_UCHAR*>(buffer.data()), &size);
      if (status == PCRE2_ERROR_NOMEMORY && buffer.size() < max_buffer) {
        buffer.resize(max_buffer);
        continue;
      }
      if (status < 0) return FormulaResult{"#VALUE!"};
      std::u16string result;
      if (!base::UTF8ToUTF16(buffer.data(), size, &result) || result.size() > 32767) return FormulaResult{"#VALUE!"};
      return FormulaResult{std::move(result)};
    }
  }
 private:
  bool VisitMatches(const std::string& subject,
                    base::FunctionRef<bool(size_t, uint32_t, base::span<const size_t>)> visit) const {
    size_t offset = 0;
    uint32_t options = 0;
    while (offset <= subject.size()) {
      // UTF16ToUTF8 produced valid UTF-8. A byte-level pattern can nevertheless
      // end inside a character, which is not a valid starting offset in UTF mode.
      if (offset < subject.size() && (subject[offset] & 0xc0) == 0x80) return false;
      const uint32_t match_options = options | PCRE2_NO_UTF_CHECK;
      const int status = pcre2_match(code_.get(), reinterpret_cast<PCRE2_SPTR>(subject.data()),
          subject.size(), offset, match_options, data_.get(), context_.get());
      if (status == PCRE2_ERROR_NOMATCH) {
        if (!options || offset == subject.size()) break;
        // A zero-length match already consumed this position. Advance one code point.
        do { ++offset; } while (offset < subject.size() && (subject[offset] & 0xc0) == 0x80);
        options = 0;
        continue;
      }
      if (status < 0) return false;
      const size_t pairs = pcre2_get_ovector_count(data_.get());
      // SAFETY: PCRE2 allocates two offsets for each pair in the match data.
      const auto positions = UNSAFE_BUFFERS(base::span(pcre2_get_ovector_pointer(data_.get()), 2 * pairs));
      if (!visit(offset, match_options, positions)) break;
      offset = positions[1];
      options = positions[0] == offset ? PCRE2_NOTEMPTY_ATSTART | PCRE2_ANCHORED : 0;
    }
    return true;
  }
  std::unique_ptr<pcre2_code, decltype(&pcre2_code_free)> code_{nullptr, pcre2_code_free};
  std::unique_ptr<pcre2_match_data, decltype(&pcre2_match_data_free)> data_{nullptr, pcre2_match_data_free};
  std::unique_ptr<pcre2_match_context, decltype(&pcre2_match_context_free)> context_{nullptr, pcre2_match_context_free};
};

std::unique_ptr<RE2> ExcelWildcard(std::u16string_view text, bool ignore_case = false) {
  std::string pattern = ignore_case ? "(?is)" : "(?s)";
  std::u16string literal;
  auto flush = [&] { pattern += RE2::QuoteMeta(base::UTF16ToUTF8(literal)); literal.clear(); };
  for (size_t i = 0; i < text.size(); ++i) {
    const char16_t ch = text[i];
    if (ch == u'~' && i + 1 < text.size() && std::u16string_view(u"*?~").contains(text[i + 1])) {
      literal += text[++i];
    } else if (ch == u'*' || ch == u'?') {
      flush();
      pattern += ch == u'*' ? ".*" : ".";
    } else literal += ch;
  }
  flush();
  return std::make_unique<RE2>(pattern);
}

// RE2 matches Unicode code points. In legacy workbooks give each surrogate
// its own code point, so '?' and returned positions count UTF-16 units.
std::u16string SearchUnits(std::u16string_view text, bool unicode) {
  if (unicode) return std::u16string(text);
  std::u16string units;
  for (char16_t ch : text) {
    if (ch >= 0xd800 && ch <= 0xdfff) {
      const uint32_t cp = 0xf0000 + ch - 0xd800;
      units += static_cast<char16_t>(0xd800 + ((cp - 0x10000) >> 10));
      units += static_cast<char16_t>(0xdc00 + (cp & 1023));
    } else units += ch;
  }
  return units;
}

FormulaResult FindText(const std::u16string& needle, const std::u16string& haystack, double start,
                       bool search, bool unicode) {
  start = std::trunc(start);
  if (!std::isfinite(start) || start < 1 || start > haystack.size()) return FormulaResult{"#VALUE!"};
  auto subject = base::UTF16ToUTF8(SearchUnits(haystack, unicode));
  std::vector<size_t> offsets;
  for (size_t i = 0; i < subject.size(); ++i)
    if ((static_cast<unsigned char>(subject[i]) & 0xc0) != 0x80) offsets.push_back(i);
  offsets.push_back(subject.size());
  const size_t index = static_cast<size_t>(start) - 1;
  if (index + 1 >= offsets.size()) return FormulaResult{"#VALUE!"};
  if (needle.empty()) return FormulaResult{start};
  auto pattern = SearchUnits(needle, unicode);
  size_t found;
  if (search) {
    auto regex = ExcelWildcard(pattern, true);
    absl::string_view match;
    if (!regex->Match(subject, offsets[index], subject.size(), RE2::UNANCHORED, &match, 1)) return FormulaResult{"#VALUE!"};
    found = match.data() - subject.data();
  } else {
    found = subject.find(base::UTF16ToUTF8(pattern), offsets[index]);
    if (found == subject.npos) return FormulaResult{"#VALUE!"};
  }
  return FormulaResult{static_cast<double>(std::ranges::lower_bound(offsets, found) - offsets.begin() + 1)};
}

// Normalize width variants only. Other compatibility characters remain distinct.
std::u16string DuplicateKey(std::u16string_view text, bool fold_width) {
  if (!fold_width) return base::i18n::FoldCase(text);
  UErrorCode status = U_ZERO_ERROR;
  const auto* nfkc = icu::Normalizer2::getNFKCInstance(status);
  const auto* nfc = icu::Normalizer2::getNFCInstance(status);
  if (U_FAILURE(status)) return base::i18n::FoldCase(text);
  icu::UnicodeString normalized;
  for (char16_t c : text) {
    const int type = u_getIntPropertyValue(c, UCHAR_DECOMPOSITION_TYPE);
    if (type == U_DT_WIDE || type == U_DT_NARROW) {
      icu::UnicodeString part;
      nfkc->getRawDecomposition(c, part);
      normalized.append(part);
    } else normalized.append(c);
  }
  auto composed = nfc->normalize(normalized, status);
  if (U_FAILURE(status)) return base::i18n::FoldCase(text);
  return base::i18n::FoldCase(std::u16string_view(composed.getBuffer(), composed.length()));
}

// Round the shortest decimal representation so binary approximations of ties
// such as 1.005 do not fall on the wrong side of the rounding boundary.
FormulaResult RoundDecimal(double value, double digits, Aggregate operation) {
  if (operation == Aggregate::kInt) return FormulaResult{std::floor(value)};
  if (!value) return FormulaResult{0.0};
  if (digits <= -309) return operation == Aggregate::kRoundUp ? FormulaResult{"#NUM!"} : FormulaResult{0.0};
  if (digits > 325) return FormulaResult{value};
  std::string decimal = base::NumberToString(std::abs(value));
  int exponent = 0;
  auto exp = decimal.find_first_of("eE");
  if (exp != decimal.npos) {
    auto power = std::string_view(decimal).substr(exp + 1);
    if (power.starts_with('+')) power.remove_prefix(1);
    if (!base::StringToInt(power, &exponent)) return FormulaResult{"#NUM!"};
    decimal.resize(exp);
  }
  auto point = decimal.find('.');
  int before = point == decimal.npos ? decimal.size() : point;
  if (point != decimal.npos) decimal.erase(point, 1);
  const int keep = before + exponent + static_cast<int>(digits);
  if (keep < 0 && operation != Aggregate::kRoundUp) return FormulaResult{0.0};
  if (keep >= static_cast<int>(decimal.size())) return FormulaResult{value};
  const size_t cut = std::max(keep, 0);
  const bool up = operation == Aggregate::kRoundUp ? decimal.find_first_not_of('0', cut) != decimal.npos :
                  operation == Aggregate::kRound && decimal[cut] >= '5';
  decimal.resize(cut);
  if (up) {
    size_t i = decimal.size();
    while (i && decimal[i - 1] == '9') decimal[--i] = '0';
    if (i) ++decimal[i - 1];
    else decimal.insert(0, 1, '1');
  }
  if (decimal.empty() || decimal.find_first_not_of('0') == decimal.npos) return FormulaResult{0.0};
  auto rounded = ParseSheetNumber(decimal + "e" + base::NumberToString(-static_cast<int>(digits)));
  return rounded ? FormulaResult{std::copysign(*rounded, value)} : FormulaResult{"#NUM!"};
}

class ExcelCriterion {
 public:
  explicit ExcelCriterion(const FormulaResult& criterion) : value_(criterion.value) {
    auto* text = std::get_if<std::u16string>(&value_);
    if (!text) return;
    for (auto op : {u"<>", u"<=", u">=", u"<", u">", u"="}) {
      if (!text->starts_with(op)) continue;
      comparison_ = op;
      text->erase(0, comparison_.size());
      break;
    }
    *text = base::i18n::FoldCase(*text);
    if (auto number = ParseSheetNumber(base::UTF16ToUTF8(*text))) { value_ = *number; return; }
    for (auto code : {"#DIV/0!", "#N/A", "#VALUE!", "#REF!", "#NUM!", "#NAME?", "#NULL!", "#CALC!", "#SPILL!", "#GETTING_DATA"}) {
      if (base::EqualsCaseInsensitiveASCII(*text, base::ASCIIToUTF16(code))) { value_ = std::string(code); return; }
    }
    if (*text == u"true" || *text == u"false") { value_ = *text == u"true"; return; }
    if ((comparison_ != u"=" && comparison_ != u"<>") || text->find_first_of(u"*?~") == text->npos) return;
    pattern_ = ExcelWildcard(*text);
  }

  bool numeric() const { return std::holds_alternative<double>(value_); }

  bool Matches(const Calculation& candidate) const {
    const bool unequal = comparison_ == u"<>";
    if (!candidate) {
      auto* text = std::get_if<std::u16string>(&value_);
      return text && ((*text == u"" && !unequal && comparison_ == u"=") || (!text->empty() && unequal));
    }
    auto actual = candidate->value;
    if (auto* text = std::get_if<std::u16string>(&actual)) {
      *text = base::i18n::FoldCase(*text);
      if (pattern_) return RE2::FullMatch(base::UTF16ToUTF8(*text), *pattern_) != unequal;
      if (std::holds_alternative<double>(value_) && (comparison_ == u"=" || unequal)) {
        if (auto n = ParseSheetNumber(base::UTF16ToUTF8(*text))) actual = *n;
      }
    }
    if (actual.index() != value_.index()) return unequal;
    if (comparison_ == u"<") return actual < value_;
    if (comparison_ == u">") return actual > value_;
    if (comparison_ == u"<=") return actual <= value_;
    if (comparison_ == u">=") return actual >= value_;
    return (actual == value_) != unequal;
  }

 private:
  decltype(FormulaResult::value) value_;
  std::u16string_view comparison_ = u"=";
  std::unique_ptr<RE2> pattern_;
};

std::u16string OperandText(const SheetOperand& operand) {
  if (auto* text = std::get_if<std::u16string>(&operand)) return *text;
  if (auto* number = std::get_if<double>(&operand)) return base::NumberToString16(*number);
  if (auto* flag = std::get_if<bool>(&operand)) return *flag ? u"TRUE" : u"FALSE";
  return {};
}

// Match code points, retaining UTF-16 offsets so the original text and casing survive.
std::u32string TextCodePoints(std::u16string_view text, bool ignore_case, std::vector<size_t>* offsets) {
  std::u32string result;
  for (base::i18n::UTF16CharIterator it(text); !it.end(); it.Advance()) {
    if (offsets) offsets->push_back(it.array_pos());
    result.push_back(ignore_case ? u_foldCase(it.get(), U_FOLD_CASE_DEFAULT) : it.get());
  }
  if (offsets) offsets->push_back(text.size());
  return result;
}

Calculation SplitText(std::u16string_view input, const std::vector<std::pair<std::u16string, bool>>& delimiters,
                      bool ignore_empty, bool ignore_case, const FormulaResult& pad, DocumentEdits::LookupArray* array) {
  std::vector<size_t> offset;
  auto text = TextCodePoints(input, ignore_case, &offset);
  std::map<char32_t, std::vector<std::pair<std::u32string, bool>>> groups;
  for (const auto& [delimiter, row] : delimiters) {
    auto key = TextCodePoints(delimiter, ignore_case, nullptr);
    groups[key.front()].emplace_back(std::move(key), row);
  }
  std::vector<std::vector<std::u16string_view>> rows(1);
  size_t width = 0, work = 0;
  for (size_t begin = 0, i = 0; i <= text.size();) {
    size_t length = 0;
    bool row = false;
    if (i < text.size()) {
      if (auto group = groups.find(text[i]); group != groups.end()) {
        for (const auto& [key, newline] : group->second) {
          work += std::min(key.size(), text.size()-i);
          if (work > 64 * kMaxDocumentBlocks) return FormulaResult{"#VALUE!"};
          if (std::u32string_view(text).substr(i).starts_with(key)) { length = key.size(); row = newline; break; }
        }
      }
      if (!length) { ++i; continue; }
    }
    if (begin != i || !ignore_empty) {
      rows.back().push_back(input.substr(offset[begin], offset[i]-offset[begin]));
      width = std::max(width, rows.back().size());
    }
    if (i == text.size()) break;
    if (row && (!ignore_empty || !rows.back().empty())) rows.emplace_back();
    i += length;
    begin = i;
  }
  if (rows.back().empty()) rows.pop_back();
  if (rows.empty()) return FormulaResult{"#CALC!"};
  if (width > 16384 || rows.size() > kMaxDocumentBlocks / width) return FormulaResult{"#SPILL!"};
  if (!array) return FormulaResult{std::u16string(rows.front().front())};
  const size_t cells = width * rows.size();
  if (const auto* text_pad = std::get_if<std::u16string>(&pad.value); text_pad && !text_pad->empty()) {
    size_t padding = cells;
    for (const auto& row : rows) padding -= row.size();
    constexpr size_t max_units = 32 * 1024 * 1024;
    if (padding > max_units / text_pad->size()) return FormulaResult{"#SPILL!"};
  }
  DocumentEdits::LookupArray output{static_cast<int>(width), {}};
  output.values.reserve(cells);
  for (const auto& row : rows) {
    for (auto token : row) output.values.push_back(FormulaResult{std::u16string(token)});
    output.values.insert(output.values.end(), width-row.size(), pad);
  }
  *array = std::move(output);
  return array->values.front();
}
}  // namespace

std::string_view ApplySheetOperator(SheetCommand::Operator op, std::vector<SheetOperand>& operands) {
  using Op = SheetCommand::Operator;
  if (operands.empty()) return "#VALUE!";
  if (op == Op::kNegate || op == Op::kPercent) {
    auto n = OperandNumber(operands.back());
    if (!n) return "#VALUE!";
    operands.back() = op == Op::kPercent ? *n / 100 : -*n;
    return {};
  }
  auto right = std::move(operands.back());
  operands.pop_back();
  if (operands.empty()) return "#VALUE!";
  auto& left = operands.back();
  if (op == Op::kConcat) {
    auto text = OperandText(left) + OperandText(right);
    if (!FitsExcelCell(text)) return "#VALUE!";
    left = std::move(text);
    return {};
  }
  if (op >= Op::kEqual) {
    int order = CompareOperands(std::move(left), std::move(right));
    switch (op) {
      case Op::kEqual: left = order == 0; break;
      case Op::kNotEqual: left = order != 0; break;
      case Op::kLess: left = order < 0; break;
      case Op::kGreater: left = order > 0; break;
      case Op::kLessEqual: left = order <= 0; break;
      case Op::kGreaterEqual: left = order >= 0; break;
      default: return "#VALUE!";
    }
    return {};
  }
  auto a = OperandNumber(left), b = OperandNumber(right);
  if (!a || !b) return "#VALUE!";
  switch (op) {
    case Op::kAdd: *a += *b; break;
    case Op::kSubtract: *a -= *b; break;
    case Op::kMultiply: *a *= *b; break;
    case Op::kPower:
      if (*a == 0 && *b < 0) return "#DIV/0!";
      if (*a == 0 && *b == 0) return "#NUM!";
      *a = std::pow(*a, *b);
      break;
    case Op::kDivide:
      if (*b == 0) return "#DIV/0!";
      *a /= *b;
      break;
    default: return "#VALUE!";
  }
  if (!std::isfinite(*a)) return "#NUM!";
  left = *a;
  return {};
}

namespace {
bool MatchesDateGroup(const AutoFilterColumn& filter, double serial, bool date1904) {
  if (serial < 0 || serial >= (date1904 ? 2957004.0 : 2958466.0)) return false;
  int day = static_cast<int>(serial);
  auto date = ExcelCalendarDate(day, date1904);
  int y = int(date.year()), m = unsigned(date.month()), d = unsigned(date.day());
  if (filter.kind == AutoFilterColumn::kCalendarMonths) return filter.calendar_months & (1u << (m - 1));
  if (!date1904 && day == 60) d = 29;
  // Excel serials written with 15 significant digits can fall just below an
  // exact second. Recover milliseconds before selecting the containing second.
  const int seconds = std::min(86399, static_cast<int>(std::llround((serial - day) * 86400000) / 1000));
  std::array<int, 6> key{y, m, d, seconds / 3600, seconds / 60 % 60, seconds % 60};
  for (size_t i = key.size(); i; --i) {
    if (filter.dates.contains(key)) return true;
    key[i - 1] = -1;
  }
  return false;
}
}  // namespace

std::u16string OfficeDocument::FilterValue(const Block& cell) const {
  auto value = CalculatedValue(cell);
  if (!value) value = cell.HasStoredFormula() ? OriginalResult(cell) : ScalarValue(cell, {});
  if (value && std::holds_alternative<bool>(value->value)) return std::get<bool>(value->value) ? u"TRUE" : u"FALSE";
  const DifferentialStyle base;
  auto display = CellDisplay(cell, nullptr, value, &base);
  return display.empty() ? cell.CellValueText() : display;
}

std::optional<uint32_t> OfficeDocument::FilterColor(size_t sheet, CellAddress address, const Block* cell,
                                                    const DifferentialStyle& conditional, bool fill) const {
  auto color = fill ? conditional.fill : conditional.foreground;
  const size_t style_id = cell ? cell->cell_style : worksheet_styles[sheet].At(address);
  if (!color && style_id < cell_styles.size()) {
    const auto& style = cell_styles[style_id].appearance;
    color = fill ? style.fill : style.foreground;
  }
  if (!color) {
    const auto style = worksheet_styles[sheet].TableStyleAt(address);
    color = fill ? style.fill : style.foreground;
  }
  return color;
}

namespace {
std::pair<double, double> DateInterval(std::string_view type, bool date1904) {
  using namespace std::chrono;
  base::Time::Exploded local;
  base::Time::Now().LocalExplode(&local);
  const year_month_day date = year(local.year) / local.month / local.day_of_month;
  const sys_days today(date);
  const int shift = type.starts_with("last") || type == "yesterday" ? -1 :
                    type.starts_with("next") || type == "tomorrow" ? 1 : 0;
  sys_days start, end;
  if (type == "last7Days") {
    start = today - days(6);
    end = today + days(1);
  } else if (type.ends_with("Week")) {
    start = today - days(weekday(today).c_encoding()) + days(7 * shift);
    end = start + days(7);
  } else if (type == "yearToDate") {
    start = date.year()/1/1;
    end = today + days(1);
  } else if (type.ends_with("Year") || type.ends_with("Month") || type.ends_with("Quarter")) {
    const int span = type.ends_with("Year") ? 12 : type.ends_with("Quarter") ? 3 : 1;
    auto month = date.year() / (1 + (local.month - 1) / span * span) + months(shift * span);
    start = month/1;
    end = (month + months(span))/1;
  } else {
    start = today + days(shift);
    end = start + days(1);
  }
  const sys_days epoch = date1904 ? year(1904)/1/1 : year(1899)/12/31;
  auto serial = [&](sys_days day) { return (day - epoch).count() + (!date1904 && day >= sys_days(year(1900)/3/1)); };
  return {serial(start), serial(end)};
}
}  // namespace

bool OfficeDocument::UpdateFilterBounds(size_t sheet, CellRange range, AutoFilterColumn& filter) const {
  if (filter.kind == AutoFilterColumn::kDynamicInterval) {
    std::tie(filter.threshold, filter.upper_bound) = DateInterval(filter.dynamic_type, date1904);
    filter.has_bounds = true;
    return true;
  }
  std::vector<double> samples;
  size_t numeric_count = 0;
  long double mean = 0;
  if (range.first.row < range.last.row) {
    CellRange data{{range.first.row + 1, filter.column}, {range.last.row, filter.column}};
    if (!VisitSheetCells(sheet, data, [&](const Block& cell) {
      const bool formula = cell.HasStoredFormula() || EnteredFormula(cell).has_value();
      auto value = formula ? CalculatedValue(cell) : ScalarValue(cell, {});
      if (!value && cell.HasStoredFormula()) value = OriginalResult(cell);
      if (!value) return !formula;
      if (auto* number = std::get_if<double>(&value->value)) {
        if (filter.kind == AutoFilterColumn::kRank) samples.push_back(*number);
        else mean = std::lerp(mean, static_cast<long double>(*number), 1.L / ++numeric_count);
      }
      return true;
    })) return false;
  }
  if (filter.kind != AutoFilterColumn::kRank) {
    filter.has_bounds = numeric_count > 0;
    filter.threshold = static_cast<double>(mean);
    return true;
  }
  filter.rank_cutoff.reset();
  if (samples.empty()) return true;
  const size_t count = samples.size();
  const size_t rank = std::clamp(static_cast<size_t>(filter.percent ? count * filter.rank / 100 : filter.rank),
                                 size_t{1}, count);
  const size_t index = filter.top ? count - rank : rank - 1;
  std::ranges::nth_element(samples, samples.begin() + index);
  filter.rank_cutoff = samples[index];
  return true;
}

void OfficeDocument::ClassifyFilterRows(size_t sheet, CellRange range, base::span<const int> hidden_rows,
                                        const AutoFilterColumn& filter, std::optional<size_t> filter_index, bool reapply) {
  auto& styles = worksheet_styles[sheet];
  std::vector<ExcelCriterion> comparisons;
  for (const auto& text : filter.comparisons) comparisons.emplace_back(FormulaResult{text});
  // Evaluate the saved filter once. Editing a value does not reapply Excel's filter.
  auto end = std::ranges::upper_bound(hidden_rows, range.last.row);
  for (auto it = std::ranges::upper_bound(hidden_rows, range.first.row); it != end; ++it) {
    const int row = *it;
    const bool filtered = styles.filtered_rows.contains(row);
    const bool uncertain = styles.uncertain_filter_rows.contains(row);
    if (filtered && (!filter_index || !styles.sole_filter.contains(row))) continue;
    auto record = [&] {
      if (!filter_index) return;
      if (filtered || uncertain) styles.sole_filter.erase(row);
      else styles.sole_filter.emplace(row, std::pair(*filter_index, filter.column));
    };
    if (filter.kind == AutoFilterColumn::kUnknown || (!reapply && !filter.dynamic_type.empty() && !filter.has_bounds)) {
      record();
      if (!styles.filtered_rows.contains(row)) styles.uncertain_filter_rows.insert(row);
      continue;
    }
    const CellAddress address{row, filter.column};
    Calculation value;
    std::u16string raw, display;
    bool known = true;
    std::optional<CellIcon> icon;
    bool color_match = false, has_cell = false;
    VisitSheetCells(sheet, {address, address}, [&](const Block& cell) {
      value = cell.HasStoredFormula() ? OriginalResult(cell) : ScalarValue(cell, {});
      known = !cell.HasStoredFormula() || value.has_value();
      has_cell = true;
      if (filter.kind == AutoFilterColumn::kIcon || filter.kind == AutoFilterColumn::kColor ||
          (reapply && (filter.kind == AutoFilterColumn::kRank || !filter.dynamic_type.empty()))) {
        if (cell.HasStoredFormula() || EnteredFormula(cell)) {
          if (auto calculated = CalculatedValue(cell)) value = calculated;
          known = value.has_value();
        }
        if (filter.kind == AutoFilterColumn::kIcon && known) icon = ConditionalStyle(cell, value).icon;
        if (filter.kind == AutoFilterColumn::kColor) {
          const auto conditional = ConditionalStyle(cell, value);
          const auto base_color = FilterColor(sheet, address, &cell, conditional, filter.fill_color);
          color_match = base_color == filter.color;
          if (!filter.fill_color && !conditional.foreground && !cell.runs.empty()) {
            bool has_text = false, matching_run = false;
            for (const auto& run : cell.runs) {
              if (run.text.empty()) continue;
              has_text = true;
              matching_run |= (run.rgb ? run.rgb : base_color) == filter.color;
            }
            if (has_text) color_match = matching_run;
          }
          if (styles.conditions.empty()) known = true;
        }
      }
      if (filter.kind == AutoFilterColumn::kValues && value) {
        raw = cell.CellValueText();
        if (std::holds_alternative<bool>(value->value)) raw = std::get<bool>(value->value) ? u"TRUE" : u"FALSE";
        const DifferentialStyle base_style;
        display = CellDisplay(cell, nullptr, value, &base_style);
      }
      return true;
    });
    if (!known) {
      record();
      if (!styles.filtered_rows.contains(row)) styles.uncertain_filter_rows.insert(row);
      continue;
    }
    bool matches;
    if (filter.kind == AutoFilterColumn::kColor) {
      if (!has_cell) {
        DifferentialStyle conditional;
        if (!styles.conditions.empty()) {
          Block blank;
          blank.section = sheet;
          blank.row = row;
          blank.column = filter.column;
          blank.cell_style = styles.At(address);
          conditional = ConditionalStyle(blank);
        }
        color_match = FilterColor(sheet, address, nullptr, conditional, filter.fill_color) == filter.color;
      }
      matches = color_match;
    } else if (filter.kind == AutoFilterColumn::kIcon) {
      matches = filter.icon_id < 0 ? (!icon || icon->family == CellIcon::kNoIcons) : icon && icon->family == filter.icon_family && icon->level == filter.icon_id;
    } else if (filter.kind == AutoFilterColumn::kRank) {
      const double* number = value ? std::get_if<double>(&value->value) : nullptr;
      matches = number && filter.rank_cutoff && (filter.top ? *number >= *filter.rank_cutoff : *number <= *filter.rank_cutoff);
    } else if (filter.kind == AutoFilterColumn::kValues) {
      matches = !value || (raw.empty() && display.empty()) ? filter.blanks :
          filter.values.contains(base::i18n::FoldCase(raw)) || filter.values.contains(base::i18n::FoldCase(display));
      if (!matches && !filter.dates.empty() && value && value->Number())
        matches = MatchesDateGroup(filter, *value->Number(), date1904);
    } else if (filter.kind == AutoFilterColumn::kCalendarMonths) {
      matches = value && value->Number() && MatchesDateGroup(filter, *value->Number(), date1904);
    } else if (filter.kind != AutoFilterColumn::kCustom) {
      const double* n = value ? std::get_if<double>(&value->value) : nullptr;
      matches = filter.has_bounds && n && (filter.kind == AutoFilterColumn::kDynamicInterval ? *n >= filter.threshold && *n < filter.upper_bound :
                      filter.kind == AutoFilterColumn::kAboveAverage ? *n > filter.threshold : *n < filter.threshold);
    } else {
      auto accepts = [&](const ExcelCriterion& criterion) { return criterion.Matches(value); };
      matches = filter.match_all ? std::ranges::all_of(comparisons, accepts) : std::ranges::any_of(comparisons, accepts);
    }
    if (!matches) {
      record();
      styles.filtered_rows.insert(row);
      styles.uncertain_filter_rows.erase(row);
    }
  }
}

Calculation OfficeDocument::EvaluateSheetFormula(size_t section, const SheetCommand& command,
    FormulaResults& results, size_t& visits, bool force, const PendingCell* pending,
    DocumentEdits::LookupArray* spill, std::optional<SheetCommand::RangeArgument>* reference, std::string* hyperlink) const {
  if (format != "xlsx" || section >= reserved_cells.size()) return {};
  ++formula_evaluations;
  using Dependency = std::pair<size_t, CellAddress>;
  struct Frame { Dependency cell; SheetCommand formula; };
  std::optional<Frame> deferred;
  std::optional<Dependency> circular;
  auto wait_for_spill = [&](size_t sheet, const CellRange& range) {
    if (results.pending_tables) {
      const auto& tables = *results.pending_tables;
      for (auto it = tables.lower_bound({sheet, range.first}); it != tables.end() && it->first.first == sheet &&
           it->first.second <= range.last; ++it) {
        if (++visits > 4 * kMaxDocumentBlocks) return true;
        if (range.Contains(it->first.second)) {
          results.required_spill = it->second;
          return true;
        }
      }
    }
    if (results.pending_spills.empty()) return false;
    auto [input, added] = results.spill_input_bounds.try_emplace(sheet, range);
    if (!added) {
      auto& bounds = input->second;
      bounds.first.row = std::min(bounds.first.row, range.first.row);
      bounds.first.column = std::min(bounds.first.column, range.first.column);
      bounds.last.row = std::max(bounds.last.row, range.last.row);
      bounds.last.column = std::max(bounds.last.column, range.last.column);
    }
    if (results.sequence_footprints) for (const auto& [key, area] : EntriesOnSheet(*results.sequence_footprints, sheet)) {
      if (!area.Intersection(range).IsValid()) continue;
      if (auto it = results.pending_spills.find(key); it != results.pending_spills.end()) {
        results.required_spill = it->second;
        return true;
      }
    }
    for (auto it = results.pending_spills.lower_bound({sheet, range.first}); it != results.pending_spills.end() &&
         it->first.first == sheet && it->first.second <= range.last; ++it) {
      if (++visits > 4 * kMaxDocumentBlocks) return true;
      if (range.Contains(it->first.second)) {
        results.required_spill = it->second;
        return true;
      }
    }
    return false;
  };
  struct BoundValue {
    Calculation scalar;
    DocumentEdits::LookupArray array;
  };
  // Identify random draws by calculation cycle, formula cell and invocation.
  // A deferred dependency may restart its caller, and display/save can use
  // independent result caches during the same calculation cycle.
  CellAddress random_origin = command.target.value_or(command.reference_origin);
  uint64_t random_draw = 0;
  auto next_random = [&](size_t sheet) {
    auto [seed, fresh] = random_seeds_.try_emplace(sheet);
    if (fresh) seed->second = base::RandUint64();
    const std::array<uint64_t, 4> input{seed->second, CellValueRevision(),
        uint64_t(uint32_t(random_origin.row)) << 32 | uint32_t(random_origin.column), random_draw++};
    const size_t bits = base::FastHash(base::as_byte_span(input));
    constexpr int width = std::numeric_limits<size_t>::digits;
    constexpr int precision = std::min(width, 53);
    return std::ldexp(static_cast<double>(bits >> (width - precision)), -precision);
  };
  std::map<size_t, BoundValue*> locals;
  auto evaluate = [&](auto& self, size_t current_sheet, const SheetCommand& cmd, size_t depth,
                      bool blank_as_text = false, bool* was_blank = nullptr,
                      DocumentEdits::LookupArray* array = nullptr,
                      std::optional<SheetCommand::RangeArgument>* reference_result = nullptr, std::string* link = nullptr) -> Calculation {
    if (circular || results.required_spill) return {};
    if (deferred || depth > 128 || cmd.operation == Aggregate::kUnevaluated || !cmd.range.IsValid()) return {};
    if (cmd.operation == Aggregate::kLetVariable) {
      auto it = locals.find(size_t(std::get<double>(cmd.arguments.front())));
      if (it == locals.end()) return {};
      if (array) *array = it->second->array;
      return it->second->scalar;
    }
    const bool scan_values = cmd.operation == Aggregate::kScan, reduce = cmd.operation == Aggregate::kReduce;
    if (scan_values || reduce || cmd.operation == Aggregate::kMap || cmd.operation == Aggregate::kByRow || cmd.operation == Aggregate::kByCol) {
      const bool by_column = cmd.operation == Aggregate::kByCol;
      const bool by_row = cmd.operation == Aggregate::kByRow;
      const size_t count = cmd.arguments.size() / 2;
      std::vector<DocumentEdits::LookupArray> inputs(count);
      std::vector<BoundValue> parameters(count);
      size_t cells = 0, rows = 0;
      int width = 0;
      for (size_t i = 0; i < count; ++i) {
        const auto& expr = *std::get<SheetCommand::Subexpression>(cmd.arguments[2*i + 1]);
        auto& input = inputs[i];
        auto first = self(self, current_sheet, expr, depth + 1, false, nullptr, &input);
        if (!first) return {};
        if (input.values.empty()) input.values.push_back(std::move(*first));
        cells += input.values.size();
        if (cells > kMaxDocumentBlocks || input.columns <= 0) return {};
        width = std::max(width, input.columns);
        rows = std::max(rows, input.values.size() / input.columns);
      }
      if (!rows || !width || rows > kMaxDocumentBlocks / width) return {};
      auto bindings = locals;
      for (size_t i = 0; i < count; ++i)
        bindings[size_t(std::get<double>(cmd.arguments[2*i]))] = &parameters[i];
      base::AutoReset scope(&locals, std::move(bindings));
      if (scan_values || reduce) {
        auto& accumulator = parameters[0];
        accumulator.scalar = inputs[0].values.front();
        if (inputs[0].values.size() > 1) accumulator.array = std::move(inputs[0]);
        const auto& input = inputs[1];
        size_t begin = 0;
        if (reduce && cmd.omitted_accumulator) accumulator.scalar = input.values[begin++];
        DocumentEdits::LookupArray output{input.columns, {}};
        if (scan_values && array) output.values.reserve(input.values.size());
        Calculation first;
        const auto& body = *std::get<SheetCommand::Subexpression>(cmd.arguments.back());
        for (size_t i = begin; i < input.values.size(); ++i) {
          if (++visits > 4 * kMaxDocumentBlocks) return {};
          parameters[1].scalar = input.values[i];
          DocumentEdits::LookupArray nested;
          auto next = self(self, current_sheet, body, depth + 1, false, nullptr, &nested);
          if (!next) return {};
          if (scan_values && nested.values.size() > 1) return FormulaResult{"#CALC!"};
          accumulator.scalar = std::move(next);
          accumulator.array = std::move(nested);
          if (scan_values) {
            if (!first) first = accumulator.scalar;
            if (array) output.values.push_back(*accumulator.scalar);
          }
        }
        if (array) *array = scan_values ? std::move(output) : std::move(accumulator.array);
        return scan_values ? first : accumulator.scalar;
      }
      DocumentEdits::LookupArray output{by_row ? 1 : width, {}};
      for (size_t row = 0; row < (by_column ? 1 : rows); ++row) for (int col = 0; col < output.columns; ++col) {
        if (++visits > 4 * kMaxDocumentBlocks) return {};
        for (size_t i = 0; i < count; ++i) {
          const auto& input = inputs[i];
          auto& parameter = parameters[i];
          const size_t offset = row * input.columns + col;
          if (by_row) {
            parameter.array.columns = input.columns;
            parameter.array.values.assign(input.values.begin() + offset, input.values.begin() + offset + input.columns);
          } else if (by_column) {
            parameter.array.columns = 1;
            parameter.array.values.clear();
            for (size_t k = col; k < input.values.size(); k += input.columns)
              parameter.array.values.push_back(input.values[k]);
          }
          parameter.scalar = col < input.columns && offset < input.values.size() ?
              input.values[offset] : FormulaResult{"#N/A"};
        }
        DocumentEdits::LookupArray nested;
        auto result = self(self, current_sheet, *std::get<SheetCommand::Subexpression>(cmd.arguments.back()),
                           depth + 1, false, nullptr, &nested);
        if (!result) return {};
        if (nested.values.size() > 1) return FormulaResult{"#CALC!"};
        output.values.push_back(std::move(*result));
      }
      auto first = output.values.front();
      if (array) *array = std::move(output);
      return first;
    }
    if (cmd.operation == Aggregate::kLet) {
      auto outer = locals;
      std::vector<BoundValue> values(cmd.arguments.size() / 2);
      for (size_t i = 0; i < values.size(); ++i) {
        const auto& expr = *std::get<SheetCommand::Subexpression>(cmd.arguments[2 * i + 1]);
        const bool range = expr.arguments.size() == 1 && std::holds_alternative<SheetCommand::RangeArgument>(expr.arguments.front());
        if (!range) values[i].scalar = self(self, current_sheet, expr, depth + 1, false, nullptr, &values[i].array);
        locals[size_t(std::get<double>(cmd.arguments[2 * i]))] = &values[i];
      }
      auto result = self(self, current_sheet, *std::get<SheetCommand::Subexpression>(cmd.arguments.back()),
                         depth + 1, blank_as_text, was_blank, array, reference_result, link);
      locals.swap(outer);
      return result;
    }
    if (results.pending_tables || !results.pending_spills.empty()) {
      for (const auto& arg : cmd.arguments) {
        auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg);
        if (!ref) continue;
        const bool address_only = cmd.operation == Aggregate::kIsRef || cmd.operation == Aggregate::kIsFormula || cmd.operation == Aggregate::kFormulaText || cmd.operation == Aggregate::kRows || cmd.operation == Aggregate::kColumns || cmd.operation == Aggregate::kRow || cmd.operation == Aggregate::kColumn || cmd.operation == Aggregate::kRange ||
            (reference_result && cmd.operation == Aggregate::kIndex && &arg == &cmd.arguments.front());
        if ((!address_only || ref->spill_anchor) && wait_for_spill(ref->sheet, ref->cells)) return {};
      }
    }
    auto resolve_spill = [&](SheetCommand::RangeArgument& range, Calculation& failure) {
      const auto anchor = std::pair(range.sheet, range.cells.first);
      if (range.sheet < worksheet_styles.size() && (worksheet_styles[range.sheet].fixed_formula_arrays.contains(anchor.second) ||
          worksheet_styles[range.sheet].data_tables.contains(anchor.second))) {
        failure = FormulaResult{"#REF!"};
        return false;
      }
      if (auto it = results.pending_spills.find(anchor); it != results.pending_spills.end()) {
        results.required_spill = it->second;
        return false;
      }
      RefreshLookupArrays();
      range.spill_anchor = false;
      if (auto it = lookup_arrays_.find(anchor); it != lookup_arrays_.end()) {
        const auto& values = it->second.values;
        if (values.empty()) failure = FormulaResult{"#REF!"};
        else if (values.size() == 1 && !values.front().Operand()) failure = values.front();
        else range.cells = it->second.Range(anchor.second);
        return !failure;
      }
      if (range.sheet < worksheet_styles.size()) {
        const auto& styles = worksheet_styles[range.sheet];
        if (auto stored = styles.lookup_arrays.find(anchor.second); stored != styles.lookup_arrays.end()) {
          range.cells = stored->second;
          return true;
        }
        if (auto saved = styles.cached_dynamic_ranges.find(anchor.second); saved != styles.cached_dynamic_ranges.end()) {
          if (!manual_calculation && (WorkbookRequestsCalculation() || styles.recalc_on_load || CellValueRevision())) return false;
          range.cells = saved->second;
          return true;
        }
      }
      failure = FormulaResult{"#REF!"};
      return false;
    };
    if (std::ranges::any_of(cmd.arguments, [](const auto& arg) {
          const auto* range = std::get_if<SheetCommand::RangeArgument>(&arg);
          return range && range->spill_anchor;
        })) {
      SheetCommand resolved = cmd;
      Calculation failure;
      for (auto& arg : resolved.arguments) {
        auto* range = std::get_if<SheetCommand::RangeArgument>(&arg);
        if (range && range->spill_anchor && !resolve_spill(*range, failure)) {
          if (!IsTypePredicate(cmd.operation) || !failure) return failure;
          arg = FormulaLiteral(*failure);
        }
      }
      return self(self, current_sheet, resolved, depth + 1, blank_as_text, was_blank, array, reference_result, link);
    }
    if (cmd.operation == Aggregate::kIsRef && cmd.arguments.size() == 1) {
      const auto& input = cmd.arguments.front();
      if (std::holds_alternative<SheetCommand::RangeArgument>(input)) return FormulaResult{true};
      if (const auto* expression = std::get_if<SheetCommand::Subexpression>(&input)) {
        std::optional<SheetCommand::RangeArgument> range;
        auto value = self(self, current_sheet, **expression, depth + 1, false, nullptr, nullptr, &range);
        if (!value && !range) return {};
        return FormulaResult{range.has_value()};
      }
      return FormulaResult{false};
    }
    auto needs_range = [&](const SheetCommand::Argument& argument) {
      return IsComputedRange(argument) || (IsRangeChoice(argument) &&
          RequiresReference(cmd.operation, &argument - cmd.arguments.data()));
    };
    if (cmd.operation != Aggregate::kArithmetic && cmd.operation != Aggregate::kRange &&
        cmd.operation != Aggregate::kIfs && cmd.operation != Aggregate::kChoose && cmd.operation != Aggregate::kSwitch &&
        cmd.operation != Aggregate::kIf && cmd.operation != Aggregate::kIfError && cmd.operation != Aggregate::kIfNa &&
        cmd.operation != Aggregate::kSumProduct && std::ranges::any_of(cmd.arguments, needs_range)) {
      SheetCommand resolved = cmd;
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        const auto& argument = cmd.arguments[i];
        if (!needs_range(argument)) continue;
        std::optional<SheetCommand::RangeArgument> range;
        auto value = self(self, current_sheet, *std::get<SheetCommand::Subexpression>(argument),
                          depth + 1, false, nullptr, nullptr, &range);
        if (!range) return value && value->Operand() ? Calculation(FormulaResult{"#VALUE!"}) : value;
        resolved.arguments[i] = *range;
      }
      if ((cmd.operation == Aggregate::kSumIf || cmd.operation == Aggregate::kAverageIf) &&
          resolved.arguments.size() == 3) {
        auto& sum = std::get<SheetCommand::RangeArgument>(resolved.arguments.back());
        if (!ExtendCriteriaRange(sum, std::get<SheetCommand::RangeArgument>(resolved.arguments.front())))
          return FormulaResult{"#REF!"};
      }
      return self(self, current_sheet, resolved, depth + 1, blank_as_text, was_blank, array, reference_result, link);
    }
    if (link && cmd.operation == Aggregate::kArithmetic && cmd.arguments.size() == 1) {
      if (auto* nested = std::get_if<SheetCommand::Subexpression>(&cmd.arguments.front()))
        return self(self, current_sheet, **nested, depth + 1, blank_as_text, was_blank, array, reference_result, link);
    }
    if (reference_result && cmd.operation == Aggregate::kArithmetic && cmd.arguments.size() == 1) {
      if (const auto* ref = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments.front())) {
        *reference_result = *ref;
        return {};
      }
      if (auto* nested = std::get_if<SheetCommand::Subexpression>(&cmd.arguments.front()))
        return self(self, current_sheet, **nested, depth + 1, blank_as_text, was_blank, array, reference_result);
    }
    auto scalar_argument = [&](size_t index, bool blank_as_string = false) -> Calculation {
      if (index >= cmd.arguments.size()) return {};
      const auto* item = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[index]);
      return item ? self(self, current_sheet, **item, depth + 1, blank_as_string) : Calculation{};
    };
    auto read_cell = [&](size_t sheet, CellAddress address, bool as_text = false, bool* blank = nullptr) {
      SheetCommand ref{Aggregate::kArithmetic, {}, {}, {}};
      ref.arguments.emplace_back(SheetCommand::RangeArgument{sheet, {address, address}});
      return self(self, sheet, ref, depth + 1, as_text, blank);
    };
    if (cmd.operation == Aggregate::kSheet || cmd.operation == Aggregate::kSheets) {
      bool count = cmd.operation == Aggregate::kSheets;
      size_t section = current_sheet;
      if (cmd.arguments.empty()) {
        if (count) return FormulaResult{double(workbook_tab_numbers.size())};
      } else if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments.front())) {
        section = ref->sheet;
      } else {
        std::optional<SheetCommand::RangeArgument> reference;
        const auto* expr = std::get_if<SheetCommand::Subexpression>(&cmd.arguments.front());
        if (!expr) return FormulaResult{"#VALUE!"};
        auto value = self(self, current_sheet, **expr, depth + 1, false, nullptr, nullptr, &reference);
        if (reference) section = reference->sheet;
        else {
          if (!value || !value->Operand()) return value;
          if (count) return FormulaResult{"#REF!"};
          if (auto* name = std::get_if<std::u16string>(&value->value)) {
            auto found = workbook_tab_numbers.find(base::i18n::FoldCase(*name));
            if (found != workbook_tab_numbers.end()) return FormulaResult{double(found->second)};
            return FormulaResult{"#N/A"};
          }
          return FormulaResult{"#REF!"};
        }
      }
      if (section >= section_tab_numbers.size()) return FormulaResult{"#REF!"};
      return FormulaResult{count ? 1. : double(section_tab_numbers[section])};
    }
    if (cmd.operation == Aggregate::kGetPivotData) {
      if (cmd.arguments.size() < 2 || cmd.arguments.size() % 2) return FormulaResult{"#REF!"};
      auto* ref = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments[1]);
      if (!ref || ref->sheet >= worksheet_styles.size()) return FormulaResult{"#REF!"};
      const WorksheetStyles::PivotTable* report = nullptr;
      for (const auto& table : worksheet_styles[ref->sheet].pivots)
        if (table.ReferencedBy(ref->cells)) report = &table;
      if (!report) return FormulaResult{"#REF!"};
      auto data = scalar_argument(0);
      if (!data || !data->Operand()) return data;
      auto measure = report->measures.find(base::i18n::FoldCase(OperandText(*data->Operand())));
      if (measure == report->measures.end()) return FormulaResult{"#REF!"};
      std::map<int, int> rows, columns, requested;
      for (size_t i = 2; i < cmd.arguments.size(); i += 2) {
        auto field = scalar_argument(i), item = scalar_argument(i + 1);
        if (!field || !field->Operand()) return field;
        if (!item || !item->Operand()) return item;
        auto f = report->field_names.find(base::i18n::FoldCase(OperandText(*field->Operand())));
        if (f == report->field_names.end()) return FormulaResult{"#REF!"};
        auto lookup = report->member_names.find(f->second);
        if (lookup == report->member_names.end()) return FormulaResult{"#REF!"};
        auto member = lookup->second.find(base::i18n::FoldCase(OperandText(*item->Operand())));
        if (member == lookup->second.end()) return FormulaResult{"#REF!"};
        auto [previous, inserted] = requested.emplace(f->second, member->second);
        if (!inserted && previous->second != member->second) return FormulaResult{"#REF!"};
        if (report->row_axis.fields.contains(f->second)) rows[f->second] = member->second;
        else if (report->column_axis.fields.contains(f->second)) columns[f->second] = member->second;
        else {
          auto page = std::ranges::find(report->page_fields, f->second, &WorksheetStyles::PivotTable::PageField::field);
          if (page == report->page_fields.end() || !std::ranges::any_of(page->items, [&](const auto& entry) {
                return entry.selected && entry.index == member->second;
              })) return FormulaResult{"#REF!"};
        }
      }
      auto position = [&](const auto& axis, const auto& members) -> int {
        for (size_t i = 0; i < axis.lines.size(); ++i) {
          const auto& line = axis.lines[i];
          if (line.visible && (line.measure < 0 || line.measure == measure->second) && line.members == members) return i;
        }
        return -1;
      };
      int row = position(report->row_axis, rows), col = position(report->column_axis, columns);
      if (row < 0 || col < 0) return FormulaResult{"#REF!"};
      return read_cell(ref->sheet, {report->data_origin.row + row, report->data_origin.column + col});
    }
    auto intersection_cell = [&](const CellRange& area) -> std::optional<CellAddress> {
      CellAddress cell = area.first;
      if (area.first != area.last) {
        if (area.Width() == 1) cell.row = cmd.reference_origin.row;
        else if (area.Height() == 1) cell.column = cmd.reference_origin.column;
        else return {};
        if (!area.Contains(cell)) return {};
      }
      return cell;
    };
    auto intersect = [&](const SheetCommand::RangeArgument& range) -> Calculation {
      auto cell = intersection_cell(range.cells);
      if (!cell) return FormulaResult{"#VALUE!"};
      return read_cell(range.sheet, *cell, blank_as_text, was_blank);
    };
    if (cmd.operation == Aggregate::kSingle) {
      if (cmd.arguments.size() != 1) return {};
      if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments.front())) return intersect(*ref);
      auto* arg = std::get_if<SheetCommand::Subexpression>(&cmd.arguments.front());
      if (!arg) return {};
      DocumentEdits::LookupArray values;
      std::optional<SheetCommand::RangeArgument> range;
      auto value = self(self, current_sheet, **arg, depth + 1, blank_as_text, was_blank, &values, &range);
      return range ? intersect(*range) : value;
    }
    if (cmd.operation == Aggregate::kSumProduct) {
      // The intersection of occupied offsets contributes to the sum. Visit all
      // ranges, including unmatched offsets, so errors still propagate.
      std::vector<const SheetCommand::RangeArgument*> ranges;
      for (const auto& argument : cmd.arguments) {
        const auto* expr = std::get_if<SheetCommand::Subexpression>(&argument);
        if (!expr || (*expr)->operation != Aggregate::kArithmetic || (*expr)->arguments.size() != 1) break;
        const auto* ref = std::get_if<SheetCommand::RangeArgument>(&(*expr)->arguments.front());
        if (!ref || ref->spill_anchor) break;
        ranges.push_back(ref);
      }
      // For A*B Excel coerces each operand before multiplying. Comma-separated
      // arguments instead treat nonnumeric entries as zero.
      bool multiply_expression = false;
      if (cmd.arguments.size() == 1 && ranges.empty()) {
        const auto* expr = std::get_if<SheetCommand::Subexpression>(&cmd.arguments.front());
        if (expr && (*expr)->operation == Aggregate::kArithmetic && (*expr)->arguments.size() == 3) {
          const auto& args = (*expr)->arguments;
          const auto* op = std::get_if<SheetCommand::Operator>(&args[2]);
          const auto* left = std::get_if<SheetCommand::RangeArgument>(&args[0]);
          const auto* right = std::get_if<SheetCommand::RangeArgument>(&args[1]);
          if (op && *op == SheetCommand::Operator::kMultiply && left && right &&
              !left->spill_anchor && !right->spill_anchor && left->cells.Width() == right->cells.Width() &&
              left->cells.Height() == right->cells.Height()) {
            ranges = {left, right};
            multiply_expression = true;
          }
        }
      }
      if (!ranges.empty() && (multiply_expression || ranges.size() == cmd.arguments.size())) {
        const auto& shape = ranges.front()->cells;
        for (const auto* ref : ranges)
          if (ref->cells.Width() != shape.Width() || ref->cells.Height() != shape.Height()) return FormulaResult{"#VALUE!"};
        std::map<CellAddress, double> products;
        for (size_t i = 0; i < ranges.size(); ++i) {
          const auto* ref = ranges[i];
          if (wait_for_spill(ref->sheet, ref->cells)) return {};
          std::map<CellAddress, double> next;
          Calculation error;
          auto visit = [&](CellAddress address) {
            auto value = read_cell(ref->sheet, address);
            if (!value || std::holds_alternative<std::string>(value->value)) {
              error = std::move(value);
              return false;
            }
            const auto number = multiply_expression ? OperandNumber(*value->Operand()) : value->Number();
            if (multiply_expression && !number) {
              error = FormulaResult{"#VALUE!"};
              return false;
            }
            if (!number || *number == 0) return true;
            CellAddress offset{address.row - ref->cells.first.row, address.column - ref->cells.first.column};
            if (i == 0) next.emplace(offset, *number);
            else if (auto it = products.find(offset); it != products.end()) next.emplace(offset, it->second * *number);
            return true;
          };
          const bool includes_pending = pending && pending->sheet == ref->sheet && ref->cells.Contains(pending->address);
          if (!VisitSheetCells(ref->sheet, ref->cells, [&](const Block& block) {
                CellAddress address{block.row, block.column};
                return (includes_pending && pending->address == address) || visit(address);
              }, &visits) || (includes_pending && !visit(pending->address))) return error;
          products.swap(next);
        }
        double total = 0;
        for (const auto& [offset, product] : products) total += product;
        return std::isfinite(total) ? FormulaResult{total} : FormulaResult{"#NUM!"};
      }
      std::vector<double> products;
      int columns = 0;
      for (const auto& argument : cmd.arguments) {
        const auto* expression = std::get_if<SheetCommand::Subexpression>(&argument);
        if (!expression) return {};
        DocumentEdits::LookupArray evaluated;
        auto first = self(self, current_sheet, **expression, depth + 1, false, nullptr, &evaluated);
        if (!first) return {};
        if (evaluated.values.empty()) evaluated.values.push_back(std::move(*first));
        if (!columns) {
          columns = evaluated.columns;
          products.assign(evaluated.values.size(), 1.);
        } else if (columns != evaluated.columns || products.size() != evaluated.values.size()) {
          return FormulaResult{"#VALUE!"};
        }
        for (size_t i = 0; i < products.size(); ++i) {
          if (++visits > 4 * kMaxDocumentBlocks) return {};
          const auto& value = evaluated.values[i];
          if (std::holds_alternative<std::string>(value.value)) return value;
          products[i] *= value.Number().value_or(0.);
        }
      }
      double total = 0;
      for (double product : products) total += product;
      return std::isfinite(total) ? FormulaResult{total} : FormulaResult{"#NUM!"};
    }
    // Apply the ordinary scalar expression to each position. Keep individual
    // errors in the result so one invalid element does not discard its peers.
    if (array && (cmd.operation == Aggregate::kArithmetic || IsElementwiseMath(cmd.operation) || IsTypePredicate(cmd.operation) || IsTextConversion(cmd.operation)) && cmd.MaySpill()) {
      SheetCommand projected = cmd;
      std::map<size_t, DocumentEdits::LookupArray> inputs;
      int width = 1, height = 1;
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        const auto& arg = cmd.arguments[i];
        if (auto* range = std::get_if<SheetCommand::RangeArgument>(&arg)) {
          width = std::max(width, range->cells.Width());
          height = std::max(height, range->cells.Height());
        } else if (auto* literal = std::get_if<SheetCommand::ArrayArgument>(&arg)) {
          width = std::max(width, (*literal)->columns);
          height = std::max(height, static_cast<int>((*literal)->cells.size() / (*literal)->columns));
          inputs.emplace(i, DocumentEdits::LookupArray{(*literal)->columns, (*literal)->cells});
        } else if (auto* nested = std::get_if<SheetCommand::Subexpression>(&arg)) {
          if (cmd.operation == Aggregate::kArithmetic && cmd.arguments.size() == 1)
            return self(self, current_sheet, **nested, depth + 1, blank_as_text, was_blank, array, reference_result);
          DocumentEdits::LookupArray values;
          auto first = self(self, current_sheet, **nested, depth + 1, false, nullptr, &values);
          if (!first) return {};
          if (values.values.empty()) projected.arguments[i] = FormulaLiteral(*first);
          else {
            width = std::max(width, values.columns);
            height = std::max(height, int(values.values.size() / values.columns));
            inputs.emplace(i, std::move(values));
          }
        }
      }
      if (int64_t(width) * height > int64_t(kMaxDocumentBlocks)) return {};
      DocumentEdits::LookupArray output{width, {}};
      for (int r = 0; r < height; ++r) for (int c = 0; c < width; ++c) {
        if (++visits > 4 * kMaxDocumentBlocks) return {};
        for (size_t i = 0; i < cmd.arguments.size(); ++i) {
          if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments[i])) {
            const auto& area = ref->cells;
            const CellAddress address{area.first.row + (area.Height() == 1 ? 0 : r),
                                      area.first.column + (area.Width() == 1 ? 0 : c)};
            if (area.Contains(address))
              projected.arguments[i] = SheetCommand::RangeArgument{ref->sheet, {address, address}};
            else projected.arguments[i] = SheetCommand::ErrorLiteral{"#N/A"};
          }
        }
        for (const auto& [index, input] : inputs) {
          const int rows = int(input.values.size() / input.columns);
          int y = rows == 1 ? 0 : r, x = input.columns == 1 ? 0 : c;
          projected.arguments[index] = y < rows && x < input.columns ? FormulaLiteral(input.values[y * input.columns + x]) :
                                                                       SheetCommand::ErrorLiteral{"#N/A"};
        }
        auto result = self(self, current_sheet, projected, depth + 1, blank_as_text);
        if (!result) return {};
        output.values.push_back(std::move(*result));
      }
      if (output.values.size() == 1) return std::move(output.values.front());
      *array = std::move(output);
      return array->values.front();
    }
    if (cmd.operation == Aggregate::kToday || cmd.operation == Aggregate::kNow) {
      const double time = CalculationDateTime();
      return FormulaResult{cmd.operation == Aggregate::kToday ? std::floor(time) : time};
    }
    if (cmd.operation == Aggregate::kHour || cmd.operation == Aggregate::kMinute || cmd.operation == Aggregate::kSecond) {
      auto input = scalar_argument(0);
      if (!input || !input->Operand()) return input;
      auto serial = OperandNumber(*input->Operand());
      if (!serial) {
        const auto text = base::UTF16ToUTF8(OperandText(*input->Operand()));
        serial = ParseTimeOfDay(text);
        if (!serial) serial = ExcelDateSerial(text, date1904);
      }
      if (!serial) return FormulaResult{"#VALUE!"};
      if (!std::isfinite(*serial) || *serial < 0 || *serial >= (date1904 ? 2957004 : 2958466)) return FormulaResult{"#NUM!"};
      const int seconds = static_cast<int>(std::round((*serial - std::floor(*serial)) * 86400)) % 86400;
      return FormulaResult{double(cmd.operation == Aggregate::kHour ? seconds / 3600 :
                                  cmd.operation == Aggregate::kMinute ? seconds / 60 % 60 : seconds % 60)};
    }
    if (cmd.operation == Aggregate::kDate || cmd.operation == Aggregate::kTime) {
      std::array<int, 3> parts;
      for (size_t i = 0; i < parts.size(); ++i) {
        auto arg = scalar_argument(i);
        if (!arg || !arg->Operand()) return arg;
        auto number = OperandNumber(*arg->Operand());
        if (!number) return FormulaResult{"#VALUE!"};
        if (!std::isfinite(*number) || *number > INT_MAX || *number < INT_MIN) return FormulaResult{"#NUM!"};
        parts[i] = static_cast<int>(*number);
      }
      if (cmd.operation == Aggregate::kTime) {
        if (std::ranges::any_of(parts, [](int value) { return value < -32767 || value > 32767; })) return FormulaResult{"#NUM!"};
        const int total = parts[0] * 3600 + parts[1] * 60 + parts[2];
        if (total < 0) return FormulaResult{"#NUM!"};
        return FormulaResult{(total % 86400) / 86400.};
      }
      auto [y, m, d] = parts;
      if (y < 0 || y > 9999) return FormulaResult{"#NUM!"};
      if (y < 1900) y += 1900;
      // Normalize the month before adding days. Gregorian years repeat every 400 years.
      const int64_t months = int64_t(y) * 12 + m - 1;
      const int64_t cycles = (months < 0 ? months - 4799 : months) / 4800;
      const int month_in_cycle = months - cycles * 4800;
      using namespace std::chrono;
      const sys_days month_start = year(month_in_cycle / 12) / (month_in_cycle % 12 + 1) / 1;
      const sys_days epoch = date1904 ? year(1904)/1/1 : year(1899)/12/31;
      int64_t first = (month_start - epoch).count() + cycles * 146097;
      if (!date1904 && first >= 60) ++first;
      const int64_t serial = first + d - 1;
      if (serial < 0 || serial >= (date1904 ? 2957004 : 2958466)) return FormulaResult{"#NUM!"};
      return FormulaResult{static_cast<double>(serial)};
    }
    const bool intl = cmd.operation == Aggregate::kWorkdayIntl || cmd.operation == Aggregate::kNetworkdaysIntl;
    if (intl || cmd.operation == Aggregate::kWorkday || cmd.operation == Aggregate::kNetworkdays) {
      const bool count_days = cmd.operation == Aggregate::kNetworkdays || cmd.operation == Aggregate::kNetworkdaysIntl;
      const int last = date1904 ? 2957003 : 2958465;
      auto date_number = [&](const FormulaResult& value) {
        auto number = OperandNumber(*value.Operand());
        if (!number && std::holds_alternative<std::u16string>(value.value))
          number = ExcelDateSerial(base::UTF16ToUTF8(std::get<std::u16string>(value.value)), date1904);
        return number;
      };
      auto first = scalar_argument(0);
      if (!first || !first->Operand()) return first;
      auto second = scalar_argument(1);
      if (!second || !second->Operand()) return second;
      auto a = date_number(*first), b = count_days ? date_number(*second) : OperandNumber(*second->Operand());
      if (!a || !b) return FormulaResult{"#VALUE!"};
      if (!std::isfinite(*a) || !std::isfinite(*b) || *a < 0 || *a >= last + 1. ||
          std::abs(*b) >= last + 1. || (count_days && *b < 0)) return FormulaResult{"#NUM!"};
      int start = static_cast<int>(*a), end = static_cast<int>(*b);
      std::string mask = "0000011";
      if (intl && cmd.arguments.size() >= 3) {
        auto weekend = scalar_argument(2);
        if (!weekend || !weekend->Operand()) return weekend;
        if (auto* s = std::get_if<std::u16string>(&weekend->value)) {
          mask = base::UTF16ToUTF8(*s);
          if (mask.size() != 7 || mask.find_first_not_of("01") != mask.npos || (!count_days && mask == "1111111")) return FormulaResult{"#VALUE!"};
        } else {
          auto n = weekend->Number();
          if (!n || *n != std::trunc(*n) || *n < 1 || *n > 17 || (*n > 7 && *n < 11)) return FormulaResult{"#NUM!"};
          mask.assign(7, '0');
          const int code = static_cast<int>(*n);
          if (code >= 11) mask[(code - 5) % 7] = '1';
          else mask[(code + 4) % 7] = mask[(code + 5) % 7] = '1';
        }
      }
      auto weekday = [&](int day) { return mask[(day + (date1904 ? 4 : 5)) % 7] == '0'; };
      std::vector<int> holidays;
      const size_t slot = intl ? 3 : 2;
      if (cmd.arguments.size() > slot) {
        auto add_holiday = [&](const FormulaResult& date) -> Calculation {
          if (!date.Operand()) return date;
          auto number = date_number(date);
          if (number) {
            if (!std::isfinite(*number) || *number < 0 || *number >= last + 1.) return FormulaResult{"#NUM!"};
            const int day = static_cast<int>(*number);
            if (weekday(day)) holidays.push_back(day);
          }
          return {};
        };
        const auto& argument = cmd.arguments[slot];
        if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&argument)) {
          Calculation failure;
          bool saw_pending = false;
          auto visit = [&](CellAddress address) {
            auto value = read_cell(ref->sheet, address);
            if (!value) return false;
            failure = add_holiday(*value);
            return !failure;
          };
          if (!VisitSheetCells(ref->sheet, ref->cells, [&](const Block& cell) {
            CellAddress address{cell.row, cell.column};
            saw_pending |= pending && pending->sheet == ref->sheet && pending->address == address;
            return visit(address);
          }, &visits)) return failure;
          if (!saw_pending && pending && pending->sheet == ref->sheet && ref->cells.Contains(pending->address) &&
              !visit(pending->address)) return failure;
        } else {
          DocumentEdits::LookupArray dates;
          if (auto* literal = std::get_if<SheetCommand::ArrayArgument>(&argument)) dates.values = (*literal)->cells;
          else {
            auto* expr = std::get_if<SheetCommand::Subexpression>(&argument);
            if (!expr) return {};
            auto value = self(self, current_sheet, **expr, depth + 1, false, nullptr, &dates);
            if (!value) return {};
            if (dates.values.empty()) dates.values.push_back(*value);
          }
          for (const auto& date : dates.values)
            if (auto error = add_holiday(date)) return error;
        }
        std::ranges::sort(holidays);
        holidays.erase(std::unique(holidays.begin(), holidays.end()), holidays.end());
      }
      const int per_week = std::ranges::count(mask, '0');
      auto count = [&](int low, int high) {
        if (low > high) return 0;
        const int days = high - low + 1;
        int result = days / 7 * per_week;
        for (int i = 0; i < days % 7; ++i) result += weekday(low + i);
        return result - int(std::upper_bound(holidays.begin(), holidays.end(), high) -
                            std::lower_bound(holidays.begin(), holidays.end(), low));
      };
      if (count_days) return FormulaResult{double(end < start ? -count(end, start) : count(start, end))};
      if (!end) return FormulaResult{double(start)};
      const bool forward = end > 0;
      int lo = forward ? start + 1 : 0, hi = forward ? last : start - 1;
      if (count(lo, hi) < std::abs(end)) return FormulaResult{"#NUM!"};
      while (lo < hi) {
        int mid = lo + (hi - lo + !forward) / 2;
        if (forward) {
          if (count(start + 1, mid) >= end) hi = mid;
          else lo = mid + 1;
        } else if (count(mid, start - 1) >= -end) lo = mid;
        else hi = mid - 1;
      }
      return FormulaResult{double(lo)};
    }
    if (cmd.operation == Aggregate::kDays || cmd.operation == Aggregate::kDateDif) {
      std::array<double, 2> dates;
      for (size_t i = 0; i < dates.size(); ++i) {
        auto arg = scalar_argument(i);
        if (!arg || !arg->Operand()) return arg;
        if (auto* text = std::get_if<std::u16string>(&arg->value)) {
          auto parsed = ParseValueText(*text, Aggregate::kDateValue, date1904);
          if (!parsed.Number()) return parsed;
          dates[i] = *parsed.Number();
        } else {
          auto n = OperandNumber(*arg->Operand());
          if (!n) return FormulaResult{"#VALUE!"};
          if (!std::isfinite(*n) || *n < 0 || *n >= (date1904 ? 2957004. : 2958466.)) return FormulaResult{"#NUM!"};
          dates[i] = *n;
        }
      }
      if (cmd.operation == Aggregate::kDays) return FormulaResult{dates[0] - dates[1]};
      using namespace std::chrono;
      const int start = static_cast<int>(dates[0]), end = static_cast<int>(dates[1]);
      auto unit_value = scalar_argument(2);
      if (!unit_value || !unit_value->Operand()) return unit_value;
      auto* text = std::get_if<std::u16string>(&unit_value->value);
      if (start > end || !text) return FormulaResult{"#NUM!"};
      const auto unit = base::ToUpperASCII(*text);
      if (unit == u"D") return FormulaResult{double(end - start)};
      auto a = ExcelCalendarDate(start, date1904), b = ExcelCalendarDate(end, date1904);
      const int d1 = !date1904 && start == 60 ? 29 : int(unsigned(a.day()));
      const int d2 = !date1904 && end == 60 ? 29 : int(unsigned(b.day()));
      int months = (int(b.year()) - int(a.year())) * 12 + int(unsigned(b.month())) - int(unsigned(a.month())) - (d2 < d1);
      if (unit == u"M") return FormulaResult{double(months)};
      if (unit == u"Y") return FormulaResult{double(months / 12)};
      if (unit == u"YM") return FormulaResult{double(months % 12)};
      // Normalize the anniversary through the first of the month to preserve Excel serial 60.
      auto serial_first = [&](year_month ym) {
        const sys_days epoch = date1904 ? year(1904)/1/1 : year(1899)/12/31;
        return int((sys_days(ym/1) - epoch).count()) + (!date1904 && ym >= year(1900)/March);
      };
      if (unit == u"YD") {
        auto anniversary = (a.year() + years(months / 12))/a.month();
        return FormulaResult{double(end - (serial_first(anniversary) + d1 - 1))};
      }
      if (unit == u"MD") {
        auto month = b.year()/b.month();
        if (d2 < d1) month -= std::chrono::months(1);
        return FormulaResult{double(end - (serial_first(month) + d1 - 1))};
      }
      return FormulaResult{"#NUM!"};
    }
    if (cmd.operation == Aggregate::kDays360 || cmd.operation == Aggregate::kYearFrac) {
      using namespace std::chrono;
      std::array<int, 2> serials;
      for (size_t i = 0; i < 2; ++i) {
        auto arg = scalar_argument(i);
        if (!arg || !arg->Operand()) return arg;
        auto n = OperandNumber(*arg->Operand());
        if (!n && std::holds_alternative<std::u16string>(arg->value))
          n = ExcelDateSerial(base::UTF16ToUTF8(std::get<std::u16string>(arg->value)), date1904);
        if (!n) return FormulaResult{"#VALUE!"};
        if (!std::isfinite(*n) || *n < 0 || *n >= (date1904 ? 2957004. : 2958466.)) return FormulaResult{"#NUM!"};
        serials[i] = static_cast<int>(*n);
      }
      const bool fraction = cmd.operation == Aggregate::kYearFrac;
      int basis = 0;
      if (cmd.arguments.size() == 3) {
        auto arg = scalar_argument(2);
        if (!arg || !arg->Operand()) return arg;
        auto n = OperandNumber(*arg->Operand());
        if (!n) return FormulaResult{"#VALUE!"};
        if (fraction && !(std::trunc(*n) >= 0 && std::trunc(*n) <= 4)) return FormulaResult{"#NUM!"};
        basis = fraction ? static_cast<int>(*n) : (*n != 0 ? 4 : 0);
      }
      if (fraction && serials[0] > serials[1]) std::swap(serials[0], serials[1]);
      const int actual = serials[1] - serials[0];
      if (basis == 2 || basis == 3) return FormulaResult{actual / (basis == 2 ? 360. : 365.)};
      auto a = ExcelCalendarDate(serials[0], date1904), b = ExcelCalendarDate(serials[1], date1904);
      int d1 = unsigned(a.day()), d2 = unsigned(b.day());
      if (!date1904 && serials[0] == 60) d1 = 29;
      if (!date1904 && serials[1] == 60) d2 = 29;
      const int y1 = int(a.year()), y2 = int(b.year());
      auto leap = [&](year y) { return y.is_leap() || (!date1904 && int(y) == 1900); };
      if (basis == 1) {
        double divisor = 365;
        if (y2 == y1) divisor += leap(a.year());
        else if (y2 == y1 + 1 && std::pair(b.month(), d2) <= std::pair(a.month(), d1)) {
          divisor += (leap(a.year()) && a.month() <= February) ||
                     (leap(b.year()) && (b.month() > February || (b.month() == February && d2 == 29)));
        } else {
          divisor = ((sys_days((b.year() + years(1))/1/1) - sys_days(a.year()/1/1)).count() +
                     (!date1904 && y1 <= 1900 && y2 >= 1900)) / double(y2 - y1 + 1);
        }
        return FormulaResult{actual / divisor};
      }
      auto month_end = [&](year_month_day date, int d) {
        return d == (date.month() == February && leap(date.year()) ? 29 :
                     int(unsigned((date.year()/date.month()/last).day())));
      };
      if (basis == 4) {
        d1 = std::min(d1, 30);
        d2 = std::min(d2, 30);
      } else if (fraction) {
        const bool feb = a.month() == February && month_end(a, d1);
        if (feb && b.month() == February && month_end(b, d2)) d2 = 30;
        if (d2 == 31 && d1 >= 30) d2 = 30;
        if (feb || d1 == 31) d1 = 30;
      } else {
        if (month_end(a, d1)) d1 = 30;
        if (month_end(b, d2)) d2 = d1 < 30 ? 31 : 30;
      }
      const int days360 = (y2 - y1) * 360 + (int(unsigned(b.month())) - int(unsigned(a.month()))) * 30 + d2 - d1;
      return FormulaResult{fraction ? days360 / 360. : double(days360)};
    }
    const bool shift_month = cmd.operation == Aggregate::kEDate || cmd.operation == Aggregate::kEoMonth;
    const bool week = cmd.operation == Aggregate::kWeekday || cmd.operation == Aggregate::kWeekNum || cmd.operation == Aggregate::kIsoWeekNum;
    if (week || shift_month || cmd.operation == Aggregate::kDay || cmd.operation == Aggregate::kMonth || cmd.operation == Aggregate::kYear) {
      auto input = scalar_argument(0);
      if (!input || !input->Operand()) return input;
      auto number = OperandNumber(*input->Operand());
      if (!number && std::holds_alternative<std::u16string>(input->value))
        number = ExcelDateSerial(base::UTF16ToUTF8(std::get<std::u16string>(input->value)), date1904);
      if (!number) return FormulaResult{cmd.operation == Aggregate::kEoMonth ? "#NUM!" : "#VALUE!"};
      if (!std::isfinite(*number) || *number < 0 || *number >= (date1904 ? 2957004. : 2958466.))
        return FormulaResult{"#NUM!"};
      using namespace std::chrono;
      int day = static_cast<int>(*number);
      if (week) {
        int mode = cmd.operation == Aggregate::kIsoWeekNum ? 21 : 1;
        if (cmd.arguments.size() == 2) {
          auto type = scalar_argument(1);
          if (!type || !type->Operand()) return type;
          auto n = OperandNumber(*type->Operand());
          if (!n) return FormulaResult{"#VALUE!"};
          if (!std::isfinite(*n) || *n < 1 || *n >= 22) return FormulaResult{"#NUM!"};
          mode = static_cast<int>(*n);
        }
        if (cmd.operation == Aggregate::kWeekday) {
          if (mode > 3 && (mode < 11 || mode > 17)) return FormulaResult{"#NUM!"};
          const int sunday_based = (day + (date1904 ? 5 : 6)) % 7;
          const int first = mode == 1 ? 0 : mode <= 3 ? 1 : (mode - 10) % 7;
          return FormulaResult{double((sunday_based - first + 7) % 7 + (mode != 3))};
        }
        const sys_days date = ExcelCalendarDate(day, date1904);
        if (mode == 21) {
          const auto thursday = date + days(4 - int(weekday(date).iso_encoding()));
          const sys_days january = year_month_day(thursday).year()/1/1;
          return FormulaResult{double(1 + (thursday - january).count() / 7)};
        }
        if (mode > 2 && (mode < 11 || mode > 17)) return FormulaResult{"#NUM!"};
        const int start = mode <= 2 ? mode - 1 : (mode - 10) % 7;
        const auto year_value = !date1904 && day == 0 ? year(1900) : year_month_day(date).year();
        const sys_days january = year_value/1/1;
        int ordinal = (date - january).count();
        int first_weekday = weekday(january).c_encoding();
        if (!date1904 && year_value == year(1900)) {
          ordinal = day - 1;
          first_weekday = 0;  // Excel counts the fictitious 1900-02-29.
        }
        return FormulaResult{double(1 + (ordinal + (first_weekday - start + 7) % 7) / 7)};
      }
      if (shift_month) {
        auto offset = scalar_argument(1);
        if (!offset || !offset->Operand()) return offset;
        auto delta = OperandNumber(*offset->Operand());
        if (!delta) return FormulaResult{"#VALUE!"};
        if (!std::isfinite(*delta) || std::abs(*delta) > 120000) return FormulaResult{"#NUM!"};
        const auto input_date = !date1904 && day == 0 ? year(1900)/1/1 : ExcelCalendarDate(day, date1904);
        auto month = input_date.year()/input_date.month() + months(static_cast<int>(*delta));
        if (int(month.year()) < (date1904 ? 1904 : 1900) || int(month.year()) > 9999) return FormulaResult{"#NUM!"};
        const bool leap_bug = !date1904 && month == year(1900)/2;
        const unsigned last_day = leap_bug ? 29 : unsigned((month/last).day());
        const unsigned original_day = !date1904 && day == 60 ? 29 : unsigned(input_date.day());
        const unsigned target = cmd.operation == Aggregate::kEoMonth ? last_day : std::min(last_day, original_day);
        if (leap_bug && target == 29) return FormulaResult{60.};
        const sys_days result = month/target;
        const sys_days epoch = date1904 ? year(1904)/1/1 : year(1899)/12/31;
        return FormulaResult{double((result - epoch).count() + (!date1904 && result >= sys_days(year(1900)/3/1)))};
      }
      if (cmd.operation == Aggregate::kDay) {
        if (!date1904 && (day == 0 || day == 60)) return FormulaResult{day == 60 ? 29. : 0.};
        return FormulaResult{double(unsigned(ExcelCalendarDate(*number, date1904).day()))};
      }
      if (!date1904 && !day) return FormulaResult{cmd.operation == Aggregate::kYear ? 1900. : 1.};
      const year_month_day date{sys_days(date1904 ? year(1904)/1/1 : year(1899)/12/31) +
                                days(day - (!date1904 && day >= 60))};
      return FormulaResult{cmd.operation == Aggregate::kYear ? double(int(date.year())) : double(unsigned(date.month()))};
    }
    using DynamicReference = std::variant<Calculation, SheetCommand::RangeArgument>;
    auto dynamic_reference = [&](const SheetCommand& call, size_t level) -> DynamicReference {
      auto argument = [&](size_t i) -> Calculation {
        if (i >= call.arguments.size()) return {};
        auto* expr = std::get_if<SheetCommand::Subexpression>(&call.arguments[i]);
        return expr ? self(self, current_sheet, **expr, level + 1) : Calculation{};
      };
      if (call.operation == Aggregate::kRange) {
        std::optional<SheetCommand::RangeArgument> combined;
        for (const auto& arg : call.arguments) {
          std::optional<SheetCommand::RangeArgument> ref;
          if (auto* direct = std::get_if<SheetCommand::RangeArgument>(&arg)) ref = *direct;
          else if (auto* nested = std::get_if<SheetCommand::Subexpression>(&arg)) {
            auto result = self(self, current_sheet, **nested, level + 1, false, nullptr, nullptr, &ref);
            if (!ref && (!result || !result->Operand())) return result;
          } else if (auto* error = std::get_if<SheetCommand::ErrorLiteral>(&arg)) return FormulaResult{error->code};
          if (!ref) return FormulaResult{"#VALUE!"};
          if (!combined) combined = *ref;
          else {
            if (ref->sheet != combined->sheet) return FormulaResult{"#REF!"};
            auto& bounds = combined->cells;
            bounds.first.row = std::min(bounds.first.row, ref->cells.first.row);
            bounds.first.column = std::min(bounds.first.column, ref->cells.first.column);
            bounds.last.row = std::max(bounds.last.row, ref->cells.last.row);
            bounds.last.column = std::max(bounds.last.column, ref->cells.last.column);
          }
        }
        if (!combined) return FormulaResult{"#REF!"};
        if (!reference_result && wait_for_spill(combined->sheet, combined->cells)) return Calculation{};
        return *combined;
      }
      if (call.operation == Aggregate::kOffset) {
        if (call.arguments.size() < 3 || call.arguments.size() > 5) return FormulaResult{"#VALUE!"};
        std::optional<SheetCommand::RangeArgument> base_ref;
        const auto& base_arg = call.arguments.front();
        if (auto* direct = std::get_if<SheetCommand::RangeArgument>(&base_arg)) base_ref = *direct;
        else if (auto* nested = std::get_if<SheetCommand::Subexpression>(&base_arg)) {
          auto result = self(self, current_sheet, **nested, level + 1, false, nullptr, nullptr, &base_ref);
          if (!base_ref && (!result || !result->Operand())) return result;
        } else if (auto* error = std::get_if<SheetCommand::ErrorLiteral>(&base_arg)) return FormulaResult{error->code};
        if (!base_ref) return FormulaResult{"#VALUE!"};
        const auto& base = base_ref->cells;
        std::array<double, 4> args{0., 0., double(base.Height()), double(base.Width())};
        for (size_t i = 1; i < call.arguments.size(); ++i) {
          if (i >= 3 && std::holds_alternative<std::string>(call.arguments[i])) continue;
          auto value = argument(i);
          if (!value || !value->Operand()) return value;
          auto number = OperandNumber(*value->Operand());
          if (!number || !std::isfinite(*number)) return FormulaResult{"#VALUE!"};
          args[i - 1] = std::trunc(*number);
        }
        const double row = base.first.row + args[0], col = base.first.column + args[1];
        if (args[2] <= 0 || args[3] <= 0) return FormulaResult{"#REF!"};
        if (row < 1 || col < 0 || row + args[2] - 1 > 1048576 || col + args[3] > 16384)
          return FormulaResult{"#REF!"};
        CellRange range{{int(row), int(col)}, {int(row + args[2] - 1), int(col + args[3] - 1)}};
        if (!reference_result && wait_for_spill(base_ref->sheet, range)) return Calculation{};
        return SheetCommand::RangeArgument{base_ref->sheet, range};
      }
      auto from = argument(0);
      if (!from || std::holds_alternative<std::string>(from->value)) return from;
      bool use_a1 = true;
      if (call.arguments.size() == 2) {
        auto mode = argument(1);
        if (!mode || !mode->Operand()) return mode;
        auto a1 = LookupMode(*mode->Operand());
        if (!a1) return FormulaResult{"#VALUE!"};
        use_a1 = *a1;
      }
      const auto* literal = std::get_if<std::u16string>(&from->value);
      if (use_a1 && literal) {
        if (auto cell = ParseCellAddress(std::u16string_view(*literal), true)) {
          ++indirect_local;
          CellRange single{*cell, *cell};
          if (!reference_result && wait_for_spill(current_sheet, single)) return Calculation{};
          return SheetCommand::RangeArgument{current_sheet, single};
        }
      }
      ++indirect_general;
      std::string name = base::UTF16ToUTF8(literal ? *literal : OperandText(*from->Operand()));
      size_t sheet = current_sheet;
      std::string_view address = name;
      // Table column names can contain '!', so recognize a complete structured
      // reference before interpreting a worksheet qualifier.
      const auto bracket = address.find('[');
      if (use_a1 && bracket != address.npos && TableTokenLength(address.substr(bracket)) == address.size() - bracket) {
        auto parsed = TableReference(*this, current_sheet, call.reference_origin, address.substr(0, bracket), address.substr(bracket));
        if (!parsed) return FormulaResult{"#REF!"};
        if (auto* error = std::get_if<SheetCommand::ErrorLiteral>(&*parsed)) return FormulaResult{error->code};
        auto ref = std::get<SheetCommand::RangeArgument>(*parsed);
        if (!reference_result && wait_for_spill(ref.sheet, ref.cells)) return Calculation{};
        return ref;
      }
      if (size_t bang = address.rfind('!'); bang != address.npos) {
        std::string qualifier(address.substr(0, bang));
        if (qualifier.starts_with("'") && qualifier.ends_with("'") && qualifier.size() >= 2) {
          qualifier = qualifier.substr(1, qualifier.size() - 2);
          base::ReplaceSubstringsAfterOffset(&qualifier, 0, "''", "'");
        }
        auto found = sheet_by_name.find(base::i18n::FoldCase(base::UTF8ToUTF16(qualifier)));
        if (found == sheet_by_name.end()) return FormulaResult{"#REF!"};
        sheet = found->second;
        address.remove_prefix(bang + 1);
      }
      auto range = use_a1 ? FunctionRange(address) : IndirectR1C1(address, call.reference_origin);
      if (!range) {
        auto defined = DefinedRange(sheet, address);
        if (!defined) return FormulaResult{"#REF!"};
        range = defined->cells;
        sheet = defined->sheet;
      }
      if (!reference_result && wait_for_spill(sheet, *range)) return Calculation{};
      return SheetCommand::RangeArgument{sheet, *range};
    };
    if (cmd.operation == Aggregate::kRow || cmd.operation == Aggregate::kColumn || cmd.operation == Aggregate::kIsFormula || cmd.operation == Aggregate::kFormulaText || cmd.operation == Aggregate::kPhonetic) {
      const bool rows = cmd.operation == Aggregate::kRow;
      if (cmd.arguments.empty()) return FormulaResult{double(rows ? cmd.reference_origin.row : cmd.reference_origin.column + 1)};
      const auto& arg = cmd.arguments.front();
      std::optional<SheetCommand::RangeArgument> reference;
      if (cmd.operation == Aggregate::kPhonetic) {
        if (auto* literal = std::get_if<std::string>(&arg)) return FormulaResult{base::UTF8ToUTF16(*literal)};
      }
      if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg)) reference = *ref;
      else if (auto* error = std::get_if<SheetCommand::ErrorLiteral>(&arg)) return FormulaResult{error->code};
      else if (auto* nested = std::get_if<SheetCommand::Subexpression>(&arg)) {
        if (cmd.operation == Aggregate::kPhonetic && (*nested)->operation == Aggregate::kIndexAreas) return FormulaResult{"#N/A"};
        auto value = self(self, current_sheet, **nested, depth + 1, false, nullptr, nullptr, &reference);
        if (!reference && (!value || !value->Operand() ||
            (cmd.operation == Aggregate::kPhonetic && std::holds_alternative<std::u16string>(value->value)))) return value;
      }
      if (!reference) return FormulaResult{"#VALUE!"};
      const auto& area = reference->cells;
      if (cmd.operation == Aggregate::kPhonetic) {
        bool blank = false;
        auto value = read_cell(reference->sheet, area.first, true, &blank);
        if (!value || !value->Operand()) return value;
        auto text = blank ? std::u16string() : OperandText(*value->Operand());
        if (pending && pending->sheet == reference->sheet && pending->address == area.first)
          return FormulaResult{std::move(text)};
        const size_t pos = CellPosition(reference->sheet, area.first);
        if (pos >= blocks.size()) return FormulaResult{std::move(text)};
        const auto& cell = blocks[pos];
        if (cell.section != reference->sheet || CellAddress{cell.row, cell.column} != area.first ||
            cell.runs.empty() || cell.runs.front().phonetics.empty() || cell.Text() != text) return FormulaResult{std::move(text)};
        std::u16string reading;
        size_t end = 0;
        for (const auto& span : cell.runs.front().phonetics) {
          if (span.start < end || span.end <= span.start || span.end > text.size()) continue;
          reading.append(text, end, span.start - end).append(span.reading);
          end = span.end;
        }
        reading.append(text, end);
        return FormulaResult{std::move(reading)};
      }
      if (cmd.operation == Aggregate::kIsFormula) {
        if (external_book_scopes.contains(reference->sheet)) return FormulaResult{"#N/A"};
        auto has_formula = [&](CellAddress address) {
          const size_t position = CellPosition(reference->sheet, address);
          return position < blocks.size() && blocks[position].section == reference->sheet &&
              CellAddress{blocks[position].row, blocks[position].column} == address &&
              (blocks[position].HasStoredFormula() || EnteredFormula(blocks[position]));
        };
        if (array && area.first != area.last) {
          const int64_t count = area.CellCount();
          if (count > int64_t(kMaxDocumentBlocks)) return {};
          array->columns = area.Width();
          array->values.reserve(count);
          for (int offset = 0; offset < count; ++offset) array->values.push_back(FormulaResult{has_formula(area.AddressAt(offset))});
          return array->values.front();
        }
        return FormulaResult{has_formula(area.first)};
      }
      if (cmd.operation == Aggregate::kFormulaText) {
        if (external_book_scopes.contains(reference->sheet)) return FormulaResult{"#N/A"};
        const size_t position = CellPosition(reference->sheet, area.first);
        if (position >= blocks.size()) return FormulaResult{"#N/A"};
        const auto& cell = blocks[position];
        if (cell.section != reference->sheet || cell.row != area.first.row || cell.column != area.first.column)
          return FormulaResult{"#N/A"};
        if (!cell.HasStoredFormula() && !EnteredFormula(cell)) return FormulaResult{"#N/A"};
        auto formula = FormulaTooltip(cell);
        if (formula.empty() || formula.size() > 8192) return FormulaResult{"#N/A"};
        return FormulaResult{std::move(formula)};
      }
      const int first = rows ? area.first.row : area.first.column + 1;
      const int count = rows ? area.Height() : area.Width();
      if (array && count > 1) {
        if (size_t(count) > kMaxDocumentBlocks) return {};
        array->columns = rows ? 1 : count;
        array->values.reserve(count);
        for (int i = 0; i < count; ++i) array->values.push_back(FormulaResult{double(first + i)});
      }
      return FormulaResult{double(first)};
    }
    if (cmd.operation == Aggregate::kIndirect || cmd.operation == Aggregate::kOffset || cmd.operation == Aggregate::kRange) {
      auto ref = dynamic_reference(cmd, depth);
      if (auto* error = std::get_if<Calculation>(&ref)) return *error;
      const auto& range = std::get<SheetCommand::RangeArgument>(ref);
      if (reference_result) {
        *reference_result = range;
        return {};
      }
      if (array && range.cells.first != range.cells.last) {
        const auto count = range.cells.CellCount();
        if (count > int64_t(kMaxDocumentBlocks)) return {};
        DocumentEdits::LookupArray output;
        output.columns = range.cells.Width();
        output.values.reserve(count);
        for (int r = range.cells.first.row; r <= range.cells.last.row; ++r) {
          for (int c = range.cells.first.column; c <= range.cells.last.column; ++c) {
            auto value = read_cell(range.sheet, {r, c});
            if (!value) return {};
            output.values.push_back(std::move(*value));
          }
        }
        *array = std::move(output);
        return array->values.front();
      }
      return intersect(range);
    }
    if (cmd.operation == Aggregate::kRandArray) {
      std::array<double, 5> params{1, 1, 0, 1, 0};
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        auto value = scalar_argument(i);
        if (!value || !value->Operand()) return value;
        auto number = OperandNumber(*value->Operand());
        if (!number || !std::isfinite(*number)) return FormulaResult{"#VALUE!"};
        params[i] = *number;
      }
      const double rows = std::trunc(params[0]), cols = std::trunc(params[1]);
      if (rows < 1 || cols < 1 || params[2] >= params[3]) return FormulaResult{"#VALUE!"};
      if (rows > 1048576 || cols > 16384) return FormulaResult{"#SPILL!"};
      const bool whole = params[4] != 0;
      const double low = whole ? std::ceil(params[2]) : params[2];
      const double high = whole ? std::floor(params[3]) : params[3];
      if (low > high) return FormulaResult{"#VALUE!"};
      auto draw = [&] {
        const double u = next_random(current_sheet);
        if (!whole) return std::lerp(low, high, u);
        const long double span = static_cast<long double>(high) - low + 1;
        return std::min(high, static_cast<double>(low + std::floor(u * span)));
      };
      if (!array) return FormulaResult{draw()};
      if (rows * cols > kMaxDocumentBlocks) return FormulaResult{"#NUM!"};
      array->columns = static_cast<int>(cols);
      const size_t count = static_cast<size_t>(rows * cols);
      array->values.reserve(count);
      for (size_t i = 0; i < count; ++i) array->values.emplace_back(FormulaResult{draw()});
      return array->values.front();
    }
    if (cmd.operation == Aggregate::kSequence) {
      std::array<double, 4> params{1, 1, 1, 1};
      if (cmd.arguments.empty() || cmd.arguments.size() > params.size()) return FormulaResult{"#VALUE!"};
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        auto value = scalar_argument(i);
        if (!value || !value->Operand()) return value;
        auto number = OperandNumber(*value->Operand());
        if (!number || !std::isfinite(*number)) return FormulaResult{"#VALUE!"};
        params[i] = *number;
      }
      const double rows = std::trunc(params[0]), cols = std::trunc(params[1]);
      if (params[0] < 0 || params[1] < 0) return FormulaResult{"#VALUE!"};
      if (rows == 0 || cols == 0) return FormulaResult{"#CALC!"};
      if (rows > 1048576 || cols > 16384) return FormulaResult{"#SPILL!"};
      if (!array) return FormulaResult{params[2]};
      if (rows * cols > kMaxDocumentBlocks) {
        if (array != spill || &cmd != &command) return {};
        array->columns = static_cast<int>(cols);
        array->sequence.emplace(static_cast<int>(rows), params[2], params[3]);
        array->values.emplace_back(FormulaResult{params[2]});
        return array->values.front();
      }
      array->columns = static_cast<int>(cols);
      const size_t count = static_cast<size_t>(rows * cols);
      array->values.reserve(count);
      for (size_t i = 0; i < count; ++i) {
        const double n = std::fma(double(i), params[3], params[2]);
        array->values.push_back(std::isfinite(n) ? FormulaResult{n} : FormulaResult{"#NUM!"});
      }
      return array->values.front();
    }
    if (cmd.operation == Aggregate::kIndex && !cmd.arguments.empty()) {
      const auto* first = std::get_if<SheetCommand::Subexpression>(&cmd.arguments.front());
      const SheetCommand* areas = first && (*first)->operation == Aggregate::kIndexAreas ? first->get() : nullptr;
      if (areas || cmd.arguments.size() == 4) {
        double selected = 1;
        if (cmd.arguments.size() == 4) {
          auto area = scalar_argument(3);
          if (!area || !area->Operand()) return area;
          auto number = OperandNumber(*area->Operand());
          if (!number || !std::isfinite(*number)) return FormulaResult{"#VALUE!"};
          selected = std::trunc(*number);
        }
        const size_t count = areas ? areas->arguments.size() : 1;
        if (selected < 1 || selected > count) return FormulaResult{"#REF!"};
        SheetCommand resolved = cmd;
        if (areas) {
          const auto& chosen = std::get<SheetCommand::RangeArgument>(areas->arguments[size_t(selected) - 1]);
          for (const auto& argument : areas->arguments)
            if (std::get<SheetCommand::RangeArgument>(argument).sheet != chosen.sheet) return FormulaResult{"#VALUE!"};
          resolved.arguments.front() = chosen;
        } else if (std::holds_alternative<SheetCommand::ArrayArgument>(cmd.arguments.front()))
          return FormulaResult{"#VALUE!"};
        if (resolved.arguments.size() == 4) resolved.arguments.pop_back();
        return self(self, current_sheet, resolved, depth + 1, blank_as_text, was_blank, array, reference_result, link);
      }
    }
    const bool sort_by = cmd.operation == Aggregate::kSortBy;
    const bool sorting = cmd.operation == Aggregate::kSort || sort_by;
    const bool distinct = cmd.operation == Aggregate::kUnique;
    if (cmd.operation == Aggregate::kIndex || cmd.operation == Aggregate::kFilter || distinct || sorting) {
      if (sort_by && cmd.arguments.size() < 2) return FormulaResult{"#VALUE!"};
      if (cmd.arguments.size() < (distinct || sorting ? 1u : 2u) || (!sort_by && cmd.arguments.size() > (sorting ? 4u : 3u))) return {};
      const auto* source = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments[0]);
      DocumentEdits::LookupArray input;
      int rows, cols;
      std::optional<SheetCommand::RangeArgument> dynamic_source;
      if (const auto* literal = std::get_if<SheetCommand::ArrayArgument>(&cmd.arguments.front())) {
        input.columns = (*literal)->columns;
        input.values = (*literal)->cells;
      } else if (!source) {
        const auto* nested = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[0]);
        if (!nested && (distinct || sorting)) {
          const auto& scalar = cmd.arguments.front();
          if (auto* n = std::get_if<double>(&scalar)) input.values.push_back(FormulaResult{*n});
          else if (auto* b = std::get_if<bool>(&scalar)) input.values.push_back(FormulaResult{*b});
          else if (auto* str = std::get_if<std::string>(&scalar)) input.values.push_back(FormulaResult{base::UTF8ToUTF16(*str)});
          else if (auto* error = std::get_if<SheetCommand::ErrorLiteral>(&scalar)) return FormulaResult{error->code};
          else return {};
        } else if (!nested) return {};
        if (nested) {
          auto value = self(self, current_sheet, **nested, depth + 1, false, nullptr, &input, &dynamic_source);
          if (dynamic_source) source = &*dynamic_source;
          else if (!value) return {};
          else if (input.values.empty()) {
            if (!value->Operand()) return value;
            input.values.push_back(std::move(*value));
          }
        }
      }
      if (source) {
        if (!source->cells.IsValid()) return {};
        rows = source->cells.Height();
        cols = source->cells.Width();
      } else {
        cols = input.columns;
        if (cols <= 0 || input.values.empty()) return {};
        rows = static_cast<int>(input.values.size()) / cols;
      }
      auto element = [&](int r, int c) -> Calculation {
        if (!source) return input.values[size_t(r) * cols + c];
        return read_cell(source->sheet, {source->cells.first.row + r, source->cells.first.column + c});
      };
      if (sorting) {
        if (int64_t(rows) * cols > int64_t(kMaxDocumentBlocks)) return {};
        bool horizontal = false;
        int key = 0;
        double direction = 1;
        if (!sort_by) {
          std::array<double, 3> options{1, 1, 0};
          for (size_t i = 1; i < cmd.arguments.size(); ++i) {
            auto value = scalar_argument(i);
            if (!value || !value->Operand()) return value;
            auto number = OperandNumber(*value->Operand());
            if (!number || !std::isfinite(*number)) return FormulaResult{"#VALUE!"};
            options[i - 1] = *number;
          }
          horizontal = options[2] != 0;
          if (options[0] < 1 || options[0] > (horizontal ? rows : cols) ||
              std::trunc(options[0]) != options[0]) return FormulaResult{"#VALUE!"};
          key = int(options[0]) - 1;
          direction = options[1];
        }
        struct SortKey { int position; FormulaResult value; bool blank; };
        std::vector<SortKey> order;
        UErrorCode status = U_ZERO_ERROR;
        std::unique_ptr<icu::Collator> collator(icu::Collator::createInstance(status));
        if (collator) collator->setStrength(icu::Collator::SECONDARY);
        // Stable passes from the least significant key keep memory proportional to one vector.
        const int last_key = sort_by ? int((cmd.arguments.size() - 2) / 2) * 2 + 1 : 0;
        for (int arg = last_key; arg >= 0; arg -= 2) {
          const auto* range = source;
          const auto* values = &input.values;
          DocumentEdits::LookupArray computed;
          if (sort_by) {
            const auto& by = cmd.arguments[arg];
            range = std::get_if<SheetCommand::RangeArgument>(&by);
            int h = 1, w = 1;
            if (range) {
              if (!range->cells.IsValid()) return FormulaResult{"#REF!"};
              h = range->cells.Height();
              w = range->cells.Width();
            } else {
              if (auto* literal = std::get_if<SheetCommand::ArrayArgument>(&by)) {
                values = &(*literal)->cells;
                w = (*literal)->columns;
              } else {
                SheetCommand expression{Aggregate::kArithmetic, {}, {}, {}};
                expression.arguments.push_back(by);
                auto value = self(self, current_sheet, expression, depth + 1, false, nullptr, &computed);
                if (!value) return {};
                if (computed.values.empty()) {
                  if (!value->Operand()) return value;
                  computed.values.push_back(std::move(*value));
                }
                values = &computed.values;
                w = computed.columns;
              }
              if (w <= 0) return FormulaResult{"#VALUE!"};
              h = static_cast<int>(values->size()) / w;
            }
            const bool vertical_key = w == 1 && h == rows;
            const bool horizontal_key = h == 1 && w == cols;
            if (!vertical_key && !horizontal_key) return FormulaResult{"#VALUE!"};
            if (arg == last_key) horizontal = !vertical_key;
            else if (horizontal ? !horizontal_key : !vertical_key) return FormulaResult{"#VALUE!"};
            direction = 1;
            if (size_t(arg + 1) < cmd.arguments.size()) {
              auto value = scalar_argument(arg + 1);
              if (!value || !value->Operand()) return value;
              direction = OperandNumber(*value->Operand()).value_or(0);
            }
          }
          if (direction != 1 && direction != -1) return FormulaResult{"#VALUE!"};
          const int count = horizontal ? cols : rows;
          if (order.empty()) for (int i = 0; i < count; ++i) order.push_back({i, FormulaResult{0.}, false});
          for (auto& item : order) {
            const int r = horizontal ? key : item.position, c = horizontal ? item.position : key;
            item.blank = false;
            if (range) {
              auto value = read_cell(range->sheet, {range->cells.first.row + r, range->cells.first.column + c}, false, &item.blank);
              if (!value) return {};
              item.value = std::move(*value);
            } else item.value = (*values)[sort_by ? item.position : r * cols + c];
          }
          std::stable_sort(order.begin(), order.end(), [&](const SortKey& a, const SortKey& b) {
            if (a.blank != b.blank) return !a.blank;
            const auto* a_text = std::get_if<std::u16string>(&a.value.value);
            const auto* b_text = std::get_if<std::u16string>(&b.value.value);
            if (collator && a_text && b_text) {
              const auto cmp = base::i18n::CompareString16WithCollator(*collator, *a_text, *b_text);
              return direction > 0 ? cmp == UCOL_LESS : cmp == UCOL_GREATER;
            }
            const auto left = a.value.Operand(), right = b.value.Operand();
            const int comparison = left && right ? CompareOperands(*left, *right) : int(!left) - int(!right);
            return comparison * direction < 0;
          });
        }
        if (order.empty()) return FormulaResult{"#CALC!"};
        if (!array) return element(horizontal ? 0 : order.front().position, horizontal ? order.front().position : 0);
        DocumentEdits::LookupArray output{cols, {}};
        for (int r = 0; r < rows; ++r) for (int c = 0; c < cols; ++c) {
          auto value = element(horizontal ? r : order[r].position, horizontal ? order[c].position : c);
          if (!value) return {};
          output.values.push_back(std::move(*value));
        }
        *array = std::move(output);
        return array->values.front();
      }
      if (distinct) {
        std::array<bool, 2> options{};
        for (size_t i = 1; i < cmd.arguments.size(); ++i) {
          auto flag = scalar_argument(i);
          if (!flag || !flag->Operand()) return flag;
          auto n = OperandNumber(*flag->Operand());
          if (!n) return FormulaResult{"#VALUE!"};
          options[i - 1] = *n != 0;
        }
        const auto [by_column, once] = options;
        const int tracks = by_column ? cols : rows, width = by_column ? rows : cols;
        using Record = std::map<int, FormulaResult>;
        std::map<int, Record> records;
        auto remember = [&](int r, int c, FormulaResult value) {
          // A reference to an empty cell yields numeric zero in the result array.
          if (value.Number() == 0.) return;
          records[by_column ? c : r].emplace(by_column ? r : c, std::move(value));
        };
        if (source) {
          auto visit = [&](CellAddress addr) {
            auto value = read_cell(source->sheet, addr);
            if (!value) return false;
            remember(addr.row - source->cells.first.row, addr.column - source->cells.first.column, std::move(*value));
            return true;
          };
          if (!VisitSheetCells(source->sheet, source->cells, [&](const Block& cell) {
                return visit({cell.row, cell.column});
              }, &visits)) return {};
          if (pending && pending->sheet == source->sheet && source->cells.Contains(pending->address) &&
              !visit(pending->address)) return {};
        } else {
          for (int r = 0; r < rows; ++r) for (int c = 0; c < cols; ++c)
            remember(r, c, std::move(input.values[size_t(r) * cols + c]));
        }
        using Key = std::vector<std::pair<int, decltype(FormulaResult::value)>>;
        struct Occurrences { int first, count; };
        std::map<Key, Occurrences> counts;
        int first_empty = 0;
        for (const auto& [track, record] : records) {
          if (track == first_empty) ++first_empty;
          Key key;
          for (const auto& [at, value] : record) {
            auto& entry = key.emplace_back(at, value.value).second;
            if (auto* text = std::get_if<std::u16string>(&entry)) *text = base::i18n::FoldCase(*text);
          }
          ++counts.try_emplace(std::move(key), track, 0).first->second.count;
        }
        if (first_empty < tracks) counts.emplace(Key{}, Occurrences{first_empty, tracks - int(records.size())});
        std::vector<int> selected;
        for (const auto& [key, item] : counts)
          if (!once || item.count == 1) selected.push_back(item.first);
        if (selected.empty()) return FormulaResult{"#CALC!"};
        std::sort(selected.begin(), selected.end());
        if (!array) {
          const auto& record = records[selected.front()];
          return record.contains(0) ? record.at(0) : FormulaResult{0.};
        }
        if (selected.size() > kMaxDocumentBlocks / width) return {};
        array->columns = by_column ? int(selected.size()) : width;
        array->values.assign(selected.size() * width, FormulaResult{0.});
        for (size_t i = 0; i < selected.size(); ++i) {
          for (auto& [at, value] : records[selected[i]])
            array->values[by_column ? at * selected.size() + i : i * width + at] = std::move(value);
        }
        return array->values.front();
      }
      if (cmd.operation == Aggregate::kIndex) {
        int row = 1, col = cmd.arguments.size() == 2 && rows > 1 ? 0 : 1;
        for (size_t i = 1; i < cmd.arguments.size(); ++i) {
          auto value = scalar_argument(i);
          if (!value || !value->Operand()) return value;
          auto n = OperandNumber(*value->Operand());
          if (!n || !std::isfinite(*n) || *n < 0) return FormulaResult{"#VALUE!"};
          const bool horizontal = i == 2 || (cmd.arguments.size() == 2 && rows == 1);
          if (std::trunc(*n) > (horizontal ? cols : rows)) return FormulaResult{"#REF!"};
          (horizontal ? col : row) = int(*n);
        }
        const int width = col ? 1 : cols, height = row ? 1 : rows;
        if (source && (reference_result || !array)) {
          CellAddress start{source->cells.first.row + std::max(row - 1, 0),
                            source->cells.first.column + std::max(col - 1, 0)};
          SheetCommand::RangeArgument range{source->sheet, {start, {start.row + height - 1, start.column + width - 1}}};
          if (!reference_result) return intersect(range);
          *reference_result = range;
          return {};
        }
        if (width == 1 && height == 1) return element(std::max(row - 1, 0), std::max(col - 1, 0));
        if (!array) return FormulaResult{"#VALUE!"};
        if (int64_t(width) * height > int64_t(kMaxDocumentBlocks)) return {};
        DocumentEdits::LookupArray output{width, {}};
        for (int r = 0; r < height; ++r) for (int c = 0; c < width; ++c) {
          if (++visits > 4 * kMaxDocumentBlocks) return {};
          auto value = element(row ? row - 1 : r, col ? col - 1 : c);
          if (!value) return {};
          output.values.push_back(std::move(*value));
        }
        *array = std::move(output);
        return array->values.front();
      }
      SheetCommand predicate{Aggregate::kArithmetic, {}, {}, {}};
      const auto* test = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[1]);
      if (test && (*test)->operation == Aggregate::kArithmetic) predicate = **test;
      else predicate.arguments.push_back(cmd.arguments[1]);
      std::vector<std::pair<size_t, CellRange>> vectors;
      std::vector<std::pair<size_t, DocumentEdits::LookupArray>> masks;
      std::optional<bool> vertical_mask;
      auto compatible = [&](int height, int width) {
        if (width == 1 && height == 1) return true;
        const bool vertical = width == 1;
        if ((vertical_mask && *vertical_mask != vertical) ||
            (vertical ? height != rows : height != 1 || width != cols)) return false;
        vertical_mask = vertical;
        return true;
      };
      for (size_t i = 0; i < predicate.arguments.size(); ++i) {
        auto& arg = predicate.arguments[i];
        if (auto* array_arg = std::get_if<SheetCommand::ArrayArgument>(&arg)) {
          const auto& literal = **array_arg;
          if (!compatible(static_cast<int>(literal.cells.size()) / literal.columns, literal.columns))
            return FormulaResult{"#VALUE!"};
          if (literal.cells.size() > 1) masks.emplace_back(i, DocumentEdits::LookupArray{literal.columns, literal.cells});
          else arg = FormulaLiteral(literal.cells.front());
        }
        if (auto* nested = std::get_if<SheetCommand::Subexpression>(&arg)) {
          DocumentEdits::LookupArray mask;
          std::optional<SheetCommand::RangeArgument> reference;
          auto value = self(self, current_sheet, **nested, depth + 1, false, nullptr, &mask, &reference);
          if (reference) arg = *reference;
          else {
            if (!value) return {};
            if (!mask.values.empty() && !compatible(static_cast<int>(mask.values.size()) / mask.columns, mask.columns))
              return FormulaResult{"#VALUE!"};
            if (mask.values.size() > 1) masks.emplace_back(i, std::move(mask));
            else arg = FormulaLiteral(*value);
          }
        }
        if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg)) {
          Calculation failure;
          if (ref->spill_anchor && !resolve_spill(*ref, failure)) return failure;
          if (!compatible(ref->cells.Height(), ref->cells.Width())) return FormulaResult{"#VALUE!"};
          if (ref->cells.CellCount() > 1) vectors.emplace_back(i, ref->cells);
        }
      }
      const bool by_row = vertical_mask.value_or(rows == 1);
      const int count = by_row ? rows : cols;
      if (!vertical_mask && count != 1) return FormulaResult{"#VALUE!"};
      std::vector<int> selected;
      for (int i = 0; i < count; ++i) {
        if (++visits > 4 * kMaxDocumentBlocks) return {};
        for (const auto& [index, range] : vectors) {
          auto address = range.first.OffsetAlong(by_row, i);
          std::get<SheetCommand::RangeArgument>(predicate.arguments[index]).cells = {address, address};
        }
        for (const auto& [index, mask] : masks) predicate.arguments[index] = FormulaLiteral(mask.values[i]);
        auto include = self(self, current_sheet, predicate, depth + 1);
        if (!include || !include->Operand()) return include;
        auto flag = LookupMode(*include->Operand());
        if (!flag) return FormulaResult{"#VALUE!"};
        if (*flag) selected.push_back(i);
      }
      if (selected.empty()) return cmd.arguments.size() == 3 ? scalar_argument(2) : Calculation(FormulaResult{"#CALC!"});
      const int width = by_row ? cols : static_cast<int>(selected.size());
      const int height = by_row ? static_cast<int>(selected.size()) : rows;
      if (int64_t(width) * height > int64_t(kMaxDocumentBlocks)) return {};
      if (!array && (width > 1 || height > 1)) return FormulaResult{"#VALUE!"};
      DocumentEdits::LookupArray output{width, {}};
      output.values.reserve(size_t(width) * height);
      for (int r = 0; r < height; ++r) for (int c = 0; c < width; ++c) {
        if (++visits > 4 * kMaxDocumentBlocks) return {};
        auto value = element(by_row ? selected[r] : r, by_row ? c : selected[c]);
        if (!value) return {};
        output.values.push_back(std::move(*value));
      }
      if (!array) return output.values.front();
      *array = std::move(output);
      return array->values.front();
    }
    const bool dimensions = cmd.operation == Aggregate::kRows || cmd.operation == Aggregate::kColumns;
    const bool slicing = cmd.operation == Aggregate::kTake || cmd.operation == Aggregate::kDrop;
    const bool stack = cmd.operation == Aggregate::kHStack || cmd.operation == Aggregate::kVStack;
    const bool choose_axes = cmd.operation == Aggregate::kChooseRows || cmd.operation == Aggregate::kChooseCols;
    const bool flatten = cmd.operation == Aggregate::kToRow || cmd.operation == Aggregate::kToCol;
    const bool transpose = cmd.operation == Aggregate::kTranspose;
    const bool split = cmd.operation == Aggregate::kTextSplit;
    const bool expand = cmd.operation == Aggregate::kExpand;
    const bool wrap = cmd.operation == Aggregate::kWrapRows || cmd.operation == Aggregate::kWrapCols;
    const bool correl = cmd.operation == Aggregate::kCorrel;
    const bool matrix = cmd.operation == Aggregate::kMmult;
    const bool xirr = cmd.operation == Aggregate::kXirr;
    const bool xnpv = cmd.operation == Aggregate::kXnpv;
    const bool mirr = cmd.operation == Aggregate::kMirr;
    const bool npv = cmd.operation == Aggregate::kNpv, irr = cmd.operation == Aggregate::kIrr;
    const bool make_histogram = cmd.operation == Aggregate::kFrequency;
    const bool percent_rank = cmd.operation == Aggregate::kPercentRankInc || cmd.operation == Aggregate::kPercentRankExc;
    const bool vector_lookup = cmd.operation == Aggregate::kLookup;
    const bool rank_position = cmd.operation == Aggregate::kRankEq || cmd.operation == Aggregate::kRankAvg;
    if (rank_position || vector_lookup || make_histogram || percent_rank || correl || matrix || xirr || xnpv || mirr || irr || npv || expand || wrap || flatten || choose_axes || transpose || split || dimensions || stack || slicing || cmd.operation == Aggregate::kXLookup || cmd.operation == Aggregate::kMatch || cmd.operation == Aggregate::kXMatch) {
      if (dimensions) {
        if (cmd.arguments.size() != 1) return {};
        if (const auto* literal = std::get_if<SheetCommand::ArrayArgument>(&cmd.arguments.front())) {
          const auto& data = **literal;
          return FormulaResult{double(cmd.operation == Aggregate::kRows ? data.cells.size() / data.columns : data.columns)};
        }
      }
      const bool xmatch = cmd.operation == Aggregate::kXMatch;
      const bool match = !vector_lookup && cmd.operation != Aggregate::kXLookup;
      if (!percent_rank && !make_histogram && !mirr && !npv && !irr && !expand && !wrap && !flatten && !choose_axes && !transpose && !split && !dimensions && !slicing && !stack && match && (cmd.arguments.size() < 2 || cmd.arguments.size() > (xmatch ? 4u : 3u))) return {};
      if (!vector_lookup && !match && (cmd.arguments.size() < 3 || cmd.arguments.size() > 6)) return {};
      struct Source {
        std::optional<SheetCommand::RangeArgument> range;
        DocumentEdits::LookupArray data;
        int Rows() const { return range ? range->cells.Height() : static_cast<int>(data.values.size()) / data.columns; }
        int Columns() const { return range ? range->cells.Width() : data.columns; }
      };
      auto resolve = [&](size_t index, Source& source, Calculation& failure) {
        const auto& arg = cmd.arguments[index];
        if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg)) {
          source.range = *ref;
          return true;
        }
        if (const auto* literal = std::get_if<SheetCommand::ArrayArgument>(&arg)) {
          source.data = {(*literal)->columns, (*literal)->cells};
          return true;
        }
        const auto* nested = std::get_if<SheetCommand::Subexpression>(&arg);
        if (!nested) return false;
        auto value = self(self, current_sheet, **nested, depth + 1, false, nullptr, &source.data, &source.range);
        if (results.required_spill || deferred) return false;
        if (source.range || !source.data.values.empty()) return true;
        if (!value || (!stack && !flatten && !wrap && !expand && !value->Operand())) { failure = value; return false; }
        source.data.values.push_back(std::move(*value));
        return true;
      };
      if (correl) {
        Source left, right;
        Calculation failure;
        if (!resolve(0, left, failure) || !resolve(1, right, failure)) return failure;
        if (int64_t(left.Rows()) * left.Columns() != int64_t(right.Rows()) * right.Columns())
          return FormulaResult{"#N/A"};
        std::map<int64_t, double> x;
        long double mx = 0, my = 0, xx = 0, yy = 0, xy = 0;
        size_t count = 0;
        for (const Source* source : {&left, &right}) {
          auto consume = [&](int64_t index, const FormulaResult& result) {
            if (!result.Operand()) { failure = result; return false; }
            const auto* number = std::get_if<double>(&result.value);
            if (!number) return true;
            if (source == &left) x.emplace(index, *number);
            else if (auto it = x.find(index); it != x.end()) {
              ++count;
              const long double dx = it->second - mx, dy = *number - my;
              mx += dx / count;
              my += dy / count;
              xx += dx * (it->second - mx);
              yy += dy * (*number - my);
              xy += dx * (*number - my);
            }
            return true;
          };
          if (!source->range) {
            for (size_t i = 0; i < source->data.values.size(); ++i)
              if (!consume(i, source->data.values[i])) return failure;
            continue;
          }
          const auto& ref = *source->range;
          if (wait_for_spill(ref.sheet, ref.cells)) return {};
          bool saw_pending = false;
          auto visit = [&](CellAddress address) {
            bool blank = false;
            auto result = read_cell(ref.sheet, address, false, &blank);
            return result && (blank || consume(int64_t(address.row - ref.cells.first.row) * source->Columns() +
                                               address.column - ref.cells.first.column, *result));
          };
          if (!VisitSheetCells(ref.sheet, ref.cells, [&](const Block& cell) {
            CellAddress address{cell.row, cell.column};
            saw_pending |= pending && pending->sheet == ref.sheet && pending->address == address;
            return visit(address);
          }, &visits)) return failure;
          if (!saw_pending && pending && pending->sheet == ref.sheet && ref.cells.Contains(pending->address) &&
              !visit(pending->address)) return failure;
        }
        if (count < 2 || xx <= 0 || yy <= 0) return FormulaResult{"#DIV/0!"};
        return FormulaResult{double(std::clamp(xy / std::sqrt(xx) / std::sqrt(yy), -1.L, 1.L))};
      }
      if (rank_position || make_histogram || percent_rank) {
        if (cmd.arguments.size() < 2 || cmd.arguments.size() > (make_histogram ? 2u : 3u)) return FormulaResult{"#VALUE!"};
        auto scalar = [&](size_t index) {
          auto* reference = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments[index]);
          return reference ? intersect(*reference) : scalar_argument(index);
        };
        std::optional<double> ranked_number;
        bool ascending = false;
        size_t ahead = 0, ties = 0;
        if (rank_position) {
          auto value = scalar(0);
          if (!value || !value->Operand()) return value;
          ranked_number = OperandNumber(*value->Operand());
          if (!ranked_number) return FormulaResult{"#VALUE!"};
          if (cmd.arguments.size() == 3) {
            auto order = scalar(2);
            if (!order || !order->Operand()) return order;
            auto number = OperandNumber(*order->Operand());
            if (!number) return FormulaResult{"#VALUE!"};
            ascending = *number != 0;
          }
        }
        std::vector<double> data, bins;
        for (size_t index = 0; index < (make_histogram ? 2u : 1u); ++index) {
          Source source;
          Calculation failure;
          if (!resolve(rank_position ? 1 : index, source, failure)) return failure;
          auto& numbers = index ? bins : data;
          auto collect = [&](const FormulaResult& result) {
            if (!result.Operand()) { failure = result; return false; }
            if (auto value = std::get_if<double>(&result.value)) {
              if (ranked_number) {
                ties += *value == *ranked_number;
                ahead += ascending ? *value < *ranked_number : *value > *ranked_number;
              } else numbers.push_back(*value);
            }
            return numbers.size() < kMaxDocumentBlocks;
          };
          if (source.range) {
            const auto& ref = *source.range;
            if (wait_for_spill(ref.sheet, ref.cells)) return {};
            bool saw_pending = false;
            auto visit = [&](CellAddress cell) {
              bool blank = false;
              auto result = read_cell(ref.sheet, cell, false, &blank);
              return result && (blank || collect(*result));
            };
            if (!VisitSheetCells(ref.sheet, ref.cells, [&](const Block& cell) {
              CellAddress address{cell.row, cell.column};
              saw_pending |= pending && pending->sheet == ref.sheet && pending->address == address;
              return visit(address);
            }, &visits)) return failure;
            if (!saw_pending && pending && pending->sheet == ref.sheet && ref.cells.Contains(pending->address) &&
                !visit(pending->address)) return failure;
          } else for (const auto& result : source.data.values) if (!collect(result)) return failure;
        }
        if (rank_position) {
          if (!ties) return FormulaResult{"#N/A"};
          const double adjustment = cmd.operation == Aggregate::kRankAvg ? (ties - 1) / 2. : 0.;
          return FormulaResult{1. + ahead + adjustment};
        }
        std::ranges::sort(data);
        if (make_histogram) {
          // Sort thresholds for counting, then restore the workbook's bin order.
          std::vector<size_t> order(bins.size());
          std::iota(order.begin(), order.end(), 0);
          std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return bins[a] < bins[b]; });
          DocumentEdits::LookupArray output{1, std::vector<FormulaResult>(bins.size() + 1, FormulaResult{0.})};
          auto start = data.begin();
          for (size_t bin : order) {
            auto end = std::upper_bound(start, data.end(), bins[bin]);
            output.values[bin] = FormulaResult{double(end - start)};
            start = end;
          }
          output.values.back() = FormulaResult{double(data.end() - start)};
          auto first = output.values.front();
          if (array) *array = std::move(output);
          return first;
        }
        auto argument = scalar(1);
        if (!argument || !argument->Operand()) return argument;
        auto x = OperandNumber(*argument->Operand());
        if (!x) return FormulaResult{"#VALUE!"};
        double precision = 3;
        if (cmd.arguments.size() == 3) {
          auto value = scalar(2);
          if (!value || !value->Operand()) return value;
          auto significance = OperandNumber(*value->Operand());
          if (!significance) return FormulaResult{"#VALUE!"};
          precision = std::trunc(*significance);
        }
        if (data.empty() || precision < 1) return FormulaResult{"#NUM!"};
        if (*x < data.front() || *x > data.back()) return FormulaResult{"#N/A"};
        auto upper = std::ranges::lower_bound(data, *x);
        double position = upper - data.begin();
        if (*upper != *x) position -= (*upper - *x) / (*upper - *std::prev(upper));
        const bool exclusive = cmd.operation == Aggregate::kPercentRankExc;
        const double rank = exclusive ? (position + 1) / (data.size() + 1) :
            data.size() > 1 ? position / (data.size() - 1) : 0.;
        if (precision >= 15) return FormulaResult{rank};
        const double scale = std::pow(10., precision);
        return FormulaResult{std::trunc(std::nextafter(rank * scale, std::numeric_limits<double>::infinity())) / scale};
      }
      if (irr || npv || mirr) {
        if (mirr ? cmd.arguments.size() != 3 : npv ? cmd.arguments.size() < 2 : cmd.arguments.empty() || cmd.arguments.size() > 2) return {};
        double rate = .1;
        if (npv || mirr || cmd.arguments.size() == 2) {
          auto arg = scalar_argument(npv ? 0 : 1);
          if (!arg || !arg->Operand()) return arg;
          auto number = OperandNumber(*arg->Operand());
          if (!number) return FormulaResult{"#VALUE!"};
          rate = *number;
        }
        std::vector<double> payments;
        for (size_t arg = npv ? 1 : 0; arg < (npv ? cmd.arguments.size() : 1); ++arg) {
          Source input;
          Calculation failure;
          if (!resolve(arg, input, failure)) {
            if (npv && failure && std::holds_alternative<std::string>(failure->value)) continue;
            return failure;
          }
          auto collect = [&](const FormulaResult& value, bool blank) {
            if (std::holds_alternative<std::string>(value.value)) {
              if (npv) return true;
              failure = value;
              return false;
            }
            if (auto number = value.Number(); number && !blank) payments.push_back(*number);
            return payments.size() <= kMaxDocumentBlocks;
          };
          if (!input.range) {
            for (const auto& value : input.data.values) if (!collect(value, false)) return failure;
            continue;
          }
          const auto& ref = *input.range;
          if (wait_for_spill(ref.sheet, ref.cells)) return {};
          // Omitted cells do not occupy a period. Walk populated addresses in
          // worksheet order, including virtual spill cells and the pending edit.
          std::vector<CellAddress> addresses;
          if (!VisitSheetCells(ref.sheet, ref.cells, [&](const Block& cell) {
                addresses.push_back({cell.row, cell.column});
                return addresses.size() <= kMaxDocumentBlocks;
              }, &visits)) return {};
          if (pending && pending->sheet == ref.sheet && ref.cells.Contains(pending->address)) {
            auto it = std::ranges::lower_bound(addresses, pending->address);
            if (it == addresses.end() || *it != pending->address) addresses.insert(it, pending->address);
          }
          for (const CellAddress address : addresses) {
            bool blank = false;
            auto value = read_cell(ref.sheet, address, false, &blank);
            if (!value || !collect(*value, blank)) return failure;
          }
        }
        if (mirr) {
          auto reinvest = scalar_argument(2);
          if (!reinvest || !reinvest->Operand()) return reinvest;
          auto growth = OperandNumber(*reinvest->Operand());
          if (!growth) return FormulaResult{"#VALUE!"};
          if (payments.size() < 2 || rate == -1) return FormulaResult{"#DIV/0!"};
          // Compound positive receipts forward and discount expenditures back
          // to the first period. Zeros still occupy a period.
          long double future = 0, present = 0;
          bool income = false, expense = false;
          for (size_t i = 0; i < payments.size(); ++i) {
            income |= payments[i] > 0;
            expense |= payments[i] < 0;
            future = future * (1.L + *growth) + std::max(0., payments[i]);
            present = present / (1.L + rate) - std::min(0., payments[payments.size()-1-i]);
          }
          if (!income || !expense || !present) return FormulaResult{"#DIV/0!"};
          const long double result = std::pow(future / present, 1.L / (payments.size()-1)) - 1;
          return std::isfinite(double(result)) ? FormulaResult{double(result)} : FormulaResult{"#NUM!"};
        }
        if (npv) {
          if (rate == -1 && !payments.empty()) return FormulaResult{"#DIV/0!"};
          long double result = 0;
          for (auto it = payments.rbegin(); it != payments.rend(); ++it) result = (result + *it) / (1.L + rate);
          return std::isfinite(double(result)) ? FormulaResult{double(result)} : FormulaResult{"#NUM!"};
        }
        if (rate <= -1 || !std::ranges::any_of(payments, [](double x) { return x > 0; }) ||
            !std::ranges::any_of(payments, [](double x) { return x < 0; })) return FormulaResult{"#NUM!"};
        // On either side of zero evaluate the polynomial in a variable of
        // magnitude <= 1. Both polynomials have the same admissible roots.
        long double guess = rate;
        for (int attempt = 0; attempt < 20; ++attempt) {
          const bool discounted = guess >= 0;
          const long double factor = discounted ? 1 / (1 + guess) : 1 + guess;
          long double value = 0, derivative = 0;
          for (size_t n = 0; n < payments.size(); ++n) {
            derivative = derivative * factor + value;
            value = value * factor + payments[discounted ? payments.size() - 1 - n : n];
          }
          if (!value) return FormulaResult{double(guess)};
          if (discounted) derivative *= -factor * factor;
          if (!derivative) break;
          long double next = guess - value / derivative;
          if (!std::isfinite(next)) break;
          if (next <= -1) next = (guess - 1) / 2;
          if (std::abs(next-guess) <= 1e-10L * (1 + std::abs(guess)) && std::isfinite(double(next)))
            return FormulaResult{double(next)};
          guess = next;
        }
        return FormulaResult{"#NUM!"};
      }
      if (xirr || xnpv) {
        Source cash, dates;
        Calculation error;
        if (!resolve(xnpv ? 1 : 0, cash, error) || !resolve(xnpv ? 2 : 1, dates, error)) return error;
        const int64_t n = int64_t(cash.Rows()) * cash.Columns();
        if (n < 2 || n > int64_t(kMaxDocumentBlocks) || n != int64_t(dates.Rows()) * dates.Columns()) return FormulaResult{"#NUM!"};
        double rate = .1;
        if (cmd.arguments.size() == 3) {
          auto value = scalar_argument(xnpv ? 0 : 2);
          if (!value || !value->Operand()) return value;
          auto guess = OperandNumber(*value->Operand());
          if (!guess) return FormulaResult{"#VALUE!"};
          rate = *guess;
        }
        if (!(rate > -1)) return FormulaResult{"#NUM!"};
        auto item = [&](const Source& src, size_t i) -> Calculation {
          if (!src.range) return src.data.values[i];
          const auto start = src.range->cells.first;
          return read_cell(src.range->sheet, {start.row + int(i / src.Columns()), start.column + int(i % src.Columns())}, false);
        };
        std::vector<std::pair<double, double>> schedule;
        bool positive = false, negative = false;
        double first = 0;
        for (int64_t i = 0; i < n; ++i) {
          auto value = item(cash, i), date = item(dates, i);
          if (!value || !value->Operand()) return value;
          if (!date || !date->Operand()) return date;
          auto amount = value->Number(), serial = date->Number();
          if (!serial || !amount || *serial < 0 || *serial >= (date1904 ? 2957004. : 2958466.)) return FormulaResult{"#VALUE!"};
          const double day = std::floor(*serial);
          if (!i) first = day;
          if (day < first) return FormulaResult{"#NUM!"};
          positive |= *amount > 0;
          negative |= *amount < 0;
          schedule.emplace_back(*amount, (day - first) / 365.);
        }
        if (!positive || !negative) return FormulaResult{"#NUM!"};
        if (xnpv) {
          const long double log_rate = std::log1p(static_cast<long double>(rate));
          long double sum = 0;
          for (auto [amount, years] : schedule)
            if (amount != 0.) sum += amount * std::exp(-years * log_rate);
          return std::isfinite(static_cast<double>(sum)) ? FormulaResult{static_cast<double>(sum)} : FormulaResult{"#NUM!"};
        }
        for (int iteration = 0; iteration < 100; ++iteration) {
          double sum = 0, slope = 0;
          const double log_rate = std::log1p(rate);
          for (auto [amount, years] : schedule) {
            const double value = amount * std::exp(-years * log_rate);
            sum += value;
            slope -= years * value / (1 + rate);
          }
          if (!std::isfinite(sum) || !std::isfinite(slope) || !slope) break;
          const double next = rate - sum / slope;
          if (!std::isfinite(next)) break;
          if (next > -1 && std::abs(next - rate) < 1.e-10 * std::max(1., std::abs(rate))) return FormulaResult{next};
          rate = next > -1 ? next : std::midpoint(rate, -1.);
        }
        return FormulaResult{"#NUM!"};
      }
      if (matrix) {
        if (cmd.arguments.size() != 2) return FormulaResult{"#VALUE!"};
        Source left, right;
        Calculation error;
        if (!resolve(0, left, error) || !resolve(1, right, error)) return error;
        const int rows = left.Rows(), inner = left.Columns(), cols = right.Columns();
        if (inner != right.Rows() || !inner || !rows || !cols) return FormulaResult{"#VALUE!"};
        const int64_t count = int64_t(rows) * cols;
        if (count > int64_t(kMaxDocumentBlocks) || count * inner > 4 * int64_t(kMaxDocumentBlocks)) return FormulaResult{"#NUM!"};
        auto numbers = [&](const Source& input, std::vector<double>& values) {
          for (int r = 0; r < input.Rows(); ++r) for (int c = 0; c < input.Columns(); ++c) {
            bool blank = false;
            auto value = input.range ? read_cell(input.range->sheet,
                {input.range->cells.first.row + r, input.range->cells.first.column + c}, false, &blank) :
                Calculation(input.data.values[size_t(r) * input.Columns() + c]);
            if (!value || !value->Operand()) { error = value; return false; }
            auto number = value->Number();
            if (blank || !number) { error = FormulaResult{"#VALUE!"}; return false; }
            values.push_back(*number);
          }
          return true;
        };
        std::vector<double> a, b;
        if (!numbers(left, a) || !numbers(right, b)) return error;
        DocumentEdits::LookupArray product;
        product.columns = cols;
        for (int r = 0; r < rows; ++r) for (int c = 0; c < cols; ++c) {
          double dot = 0;
          for (int k = 0; k < inner; ++k) dot += a[size_t(r) * inner + k] * b[size_t(k) * cols + c];
          FormulaResult value = std::isfinite(dot) ? FormulaResult{dot} : FormulaResult{"#NUM!"};
          if (!array) return value;
          product.values.push_back(std::move(value));
        }
        *array = std::move(product);
        return array->values.front();
      }
      if (split) {
        auto text = scalar_argument(0);
        if (!text || !text->Operand()) return text;
        const auto omitted = [&](size_t i) {
          return i >= cmd.arguments.size() || std::holds_alternative<std::string>(cmd.arguments[i]);
        };
        bool ignore_empty = false, ignore_case = false;
        for (size_t i = 3; i <= 4; ++i) {
          if (omitted(i)) continue;
          auto value = scalar_argument(i);
          if (!value || !value->Operand()) return value;
          auto number = OperandNumber(*value->Operand());
          if (!number || (i == 4 && *number != 0 && *number != 1)) return FormulaResult{"#VALUE!"};
          (i == 3 ? ignore_empty : ignore_case) = *number != 0;
        }
        Calculation pad = FormulaResult{"#N/A"};
        if (!omitted(5)) pad = scalar_argument(5);
        if (!pad) return {};
        std::vector<std::pair<std::u16string, bool>> delimiters;
        for (size_t axis : {2u, 1u}) {
          if (omitted(axis)) continue;
          Source source;
          Calculation failure;
          if (!resolve(axis, source, failure)) return failure;
          const int width = source.Columns();
          for (int r = 0; r < source.Rows(); ++r) for (int c = 0; c < width; ++c) {
            if (++visits > 4 * kMaxDocumentBlocks) return {};
            auto value = source.range ? read_cell(source.range->sheet,
                {source.range->cells.first.row+r, source.range->cells.first.column+c}, true) :
                Calculation(source.data.values[size_t(r)*width+c]);
            if (!value || !value->Operand()) return value;
            auto delimiter = OperandText(*value->Operand());
            if (!delimiter.empty()) delimiters.emplace_back(std::move(delimiter), axis == 2);
          }
        }
        if (delimiters.empty()) return FormulaResult{"#VALUE!"};
        return SplitText(OperandText(*text->Operand()), delimiters, ignore_empty, ignore_case, *pad, array);
      }
      if (expand) {
        Source source;
        Calculation failure;
        if (!resolve(0, source, failure)) return failure;
        if (source.data.sequence) return FormulaResult{"#NUM!"};
        std::array<int, 2> extent{source.Rows(), source.Columns()};
        for (size_t i = 1; i <= 2 && i < cmd.arguments.size(); ++i) {
          if (std::holds_alternative<std::string>(cmd.arguments[i])) continue;
          auto value = scalar_argument(i);
          if (!value || !value->Operand()) return value;
          auto n = OperandNumber(*value->Operand());
          if (!n || !std::isfinite(*n) || std::trunc(*n) < extent[i - 1]) return FormulaResult{"#VALUE!"};
          if (*n >= (i == 1 ? 1048577. : 16385.)) return FormulaResult{"#NUM!"};
          extent[i - 1] = static_cast<int>(*n);
        }
        const int64_t count = int64_t(extent[0]) * extent[1];
        if (!count || count > int64_t(kMaxDocumentBlocks)) return FormulaResult{"#NUM!"};
        Calculation pad = FormulaResult{"#N/A"};
        if (cmd.arguments.size() == 4 && !std::holds_alternative<std::string>(cmd.arguments[3])) pad = scalar_argument(3);
        if (!pad) return {};
        DocumentEdits::LookupArray output;
        output.columns = extent[1];
        if (array) output.values.reserve(count);
        for (int r = 0; r < extent[0]; ++r) for (int c = 0; c < extent[1]; ++c) {
          Calculation value = pad;
          if (r < source.Rows() && c < source.Columns()) {
            value = source.range ? read_cell(source.range->sheet,
                {source.range->cells.first.row + r, source.range->cells.first.column + c}) :
                Calculation(source.data.values[size_t(r) * source.Columns() + c]);
            if (!value) return {};
            if (auto op = value->Operand(); op && std::holds_alternative<std::monostate>(*op)) value = FormulaResult{0.};
          }
          if (!array) return value;
          output.values.push_back(std::move(*value));
        }
        *array = std::move(output);
        return array->values.front();
      }
      if (wrap) {
        Source source;
        Calculation error;
        if (!resolve(0, source, error)) return error;
        if (source.Rows() != 1 && source.Columns() != 1) return FormulaResult{"#VALUE!"};
        const int length = std::max(source.Rows(), source.Columns());
        auto count = scalar_argument(1);
        if (!count || !count->Operand()) return count;
        auto n = OperandNumber(*count->Operand());
        if (!n || !std::isfinite(*n)) return FormulaResult{"#VALUE!"};
        if (*n < 1) return FormulaResult{"#NUM!"};
        if (!length) return FormulaResult{"#CALC!"};
        const int stride = static_cast<int>(std::min(*n, double(length)));
        const int groups = (length - 1) / stride + 1;
        const bool rows = cmd.operation == Aggregate::kWrapRows;
        const int width = rows ? stride : groups;
        const int64_t cells = int64_t(groups) * stride;
        if (width > 16384 || cells > int64_t(kMaxDocumentBlocks)) return FormulaResult{"#SPILL!"};
        Calculation pad = FormulaResult{"#N/A"};
        if (cells > length && cmd.arguments.size() == 3 && !std::holds_alternative<std::string>(cmd.arguments[2])) {
          pad = scalar_argument(2);
          if (!pad) return {};
        }
        DocumentEdits::LookupArray output;
        output.columns = width;
        if (array) output.values.reserve(cells);
        for (int i = 0; i < cells; ++i) {
          const int offset = rows ? i : (i % width) * stride + i / width;
          Calculation value;
          if (offset >= length) value = pad;
          else if (source.range) {
            auto address = source.range->cells.first;
            if (source.Rows() == 1) address.column += offset;
            else address.row += offset;
            value = read_cell(source.range->sheet, address);
          } else value = source.data.values[offset];
          if (!value) return {};
          if (auto operand = value->Operand(); operand && std::holds_alternative<std::monostate>(*operand)) value = FormulaResult{0.};
          if (!array) return value;
          output.values.push_back(std::move(*value));
        }
        *array = std::move(output);
        return array->values.front();
      }
      if (flatten) {
        Source source;
        Calculation error;
        if (!resolve(0, source, error)) return error;
        int ignore = 0;
        bool by_column = false;
        for (size_t arg = 1; arg < cmd.arguments.size(); ++arg) {
          if (std::holds_alternative<std::string>(cmd.arguments[arg])) continue;
          auto value = scalar_argument(arg);
          if (!value || !value->Operand()) return value;
          auto n = OperandNumber(*value->Operand());
          if (!n || !std::isfinite(*n)) return FormulaResult{"#VALUE!"};
          if (arg == 2) by_column = *n != 0;
          else {
            if (*n < 0 || *n > 3 || *n != std::trunc(*n)) return FormulaResult{"#VALUE!"};
            ignore = static_cast<int>(*n);
          }
        }
        DocumentEdits::LookupArray output;
        const int width = source.Columns(), height = source.Rows();
        for (int64_t i = 0; i < int64_t(width) * height; ++i) {
          if (++visits > 4 * kMaxDocumentBlocks) return FormulaResult{"#NUM!"};
          int r = by_column ? i % height : i / width, c = by_column ? i / height : i % width;
          bool blank = false;
          auto value = source.range ? read_cell(source.range->sheet,
              {source.range->cells.first.row + r, source.range->cells.first.column + c}, false, &blank) :
              Calculation(source.data.values[size_t(r) * width + c]);
          if (!value) return {};
          blank |= value->Operand() && std::holds_alternative<std::monostate>(*value->Operand());
          if ((blank && (ignore & 1)) || (!value->Operand() && (ignore & 2))) continue;
          if (blank) value = FormulaResult{0.};
          if (!array) return value;
          if (output.values.size() >= kMaxDocumentBlocks) return FormulaResult{"#NUM!"};
          output.values.push_back(std::move(*value));
        }
        if (output.values.empty()) return FormulaResult{"#CALC!"};
        if (cmd.operation == Aggregate::kToRow && output.values.size() > 16384) return FormulaResult{"#NUM!"};
        output.columns = cmd.operation == Aggregate::kToRow ? output.values.size() : 1;
        *array = std::move(output);
        return array->values.front();
      }
      if (choose_axes) {
        Source source;
        Calculation error;
        if (!resolve(0, source, error)) return error;
        const bool rows = cmd.operation == Aggregate::kChooseRows;
        const int bound = rows ? source.Rows() : source.Columns();
        const int other = rows ? source.Columns() : source.Rows();
        auto at = [&](const Source& input, int r, int c) -> Calculation {
          if (input.range) return read_cell(input.range->sheet, {input.range->cells.first.row + r, input.range->cells.first.column + c});
          return input.data.values[size_t(r) * input.Columns() + c];
        };
        std::vector<int> indices;
        for (size_t i = 1; i < cmd.arguments.size(); ++i) {
          Source selector;
          if (!resolve(i, selector, error)) return error;
          if ((int64_t(selector.Rows()) * selector.Columns() + indices.size()) * other > kMaxDocumentBlocks)
            return FormulaResult{"#NUM!"};
          for (int r = 0; r < selector.Rows(); ++r) for (int c = 0; c < selector.Columns(); ++c) {
            if (++visits > 4 * kMaxDocumentBlocks) return {};
            auto v = at(selector, r, c);
            if (!v || !v->Operand()) return v;
            auto n = OperandNumber(*v->Operand());
            if (!n || !std::isfinite(*n) || std::trunc(*n) == 0 || std::abs(std::trunc(*n)) > bound) return FormulaResult{"#VALUE!"};
            int index = static_cast<int>(*n);
            indices.push_back(index > 0 ? index - 1 : bound + index);
          }
        }
        if (indices.empty()) return FormulaResult{"#VALUE!"};
        const int height = rows ? static_cast<int>(indices.size()) : other;
        DocumentEdits::LookupArray output{rows ? other : static_cast<int>(indices.size()), {}};
        for (int r = 0; r < height; ++r) for (int c = 0; c < output.columns; ++c) {
          if (++visits > 4 * kMaxDocumentBlocks) return {};
          auto v = at(source, rows ? indices[r] : r, rows ? c : indices[c]);
          if (!array || !v) return v;
          output.values.push_back(std::move(*v));
        }
        *array = std::move(output);
        return array->values.front();
      }
      if (transpose || slicing || dimensions) {
        Source source;
        Calculation failure;
        if (!resolve(0, source, failure)) return failure;
        if (dimensions) return FormulaResult{double(cmd.operation == Aggregate::kRows ? source.Rows() : source.Columns())};
        const bool take = cmd.operation == Aggregate::kTake;
        const std::array<int, 2> extent{source.Rows(), source.Columns()};
        std::array<int, 2> first{}, size = extent;
        for (size_t axis = 0; axis + 1 < cmd.arguments.size(); ++axis) {
          if (std::holds_alternative<std::string>(cmd.arguments[axis + 1])) continue;
          auto arg = scalar_argument(axis + 1);
          if (!arg || !arg->Operand()) return arg;
          auto numeric = OperandNumber(*arg->Operand());
          if (!numeric || !std::isfinite(*numeric)) return FormulaResult{"#VALUE!"};
          const double n = std::trunc(*numeric);
          const int count = int(std::min(std::abs(n), double(extent[axis])));
          if (!count || (!take && count == extent[axis])) return FormulaResult{"#CALC!"};
          size[axis] = take ? count : extent[axis] - count;
          if (take && n < 0) first[axis] = extent[axis] - count;
          if (!take && n > 0) first[axis] = count;
        }
        if (int64_t(size[0]) * size[1] > int64_t(kMaxDocumentBlocks)) return FormulaResult{"#NUM!"};
        DocumentEdits::LookupArray output{transpose ? size[0] : size[1], {}};
        if (transpose) std::swap(size[0], size[1]);
        for (int r = first[0]; r < first[0] + size[0]; ++r) for (int c = first[1]; c < first[1] + size[1]; ++c) {
          if (++visits > 4 * kMaxDocumentBlocks) return {};
          const int row = transpose ? c : r, col = transpose ? r : c;
          auto value = source.range ? read_cell(source.range->sheet,
              {source.range->cells.first.row + row, source.range->cells.first.column + col}) :
              Calculation(source.data.values[size_t(row) * extent[1] + col]);
          if (!array || !value) return value;
          output.values.push_back(std::move(*value));
        }
        *array = std::move(output);
        return array->values.front();
      }
      if (stack) {
        const bool horizontal = cmd.operation == Aggregate::kHStack;
        int width = 0, height = 0;
        std::vector<Source> sources;
        for (size_t i = 0; i < cmd.arguments.size(); ++i) {
          auto& source = sources.emplace_back();
          Calculation failure;
          if (!resolve(i, source, failure)) return failure;
          const int w = source.Columns(), h = source.Rows();
          width = horizontal ? width + w : std::max(width, w);
          height = horizontal ? std::max(height, h) : height + h;
          if (width > 16384 || height > 1048576 || int64_t(width) * height > int64_t(kMaxDocumentBlocks))
            return FormulaResult{"#SPILL!"};
        }
        if (!width || !height) return FormulaResult{"#VALUE!"};
        DocumentEdits::LookupArray output{width, {}};
        if (array) output.values.assign(size_t(width) * height, FormulaResult{"#N/A"});
        int offset = 0;
        for (const auto& source : sources) {
          for (int r = 0; r < source.Rows(); ++r) for (int c = 0; c < source.Columns(); ++c) {
            if (++visits > 4 * kMaxDocumentBlocks) return {};
            auto value = source.range ? read_cell(source.range->sheet,
                {source.range->cells.first.row + r, source.range->cells.first.column + c}) :
                Calculation(source.data.values[size_t(r) * source.Columns() + c]);
            if (!array || !value) return value;
            output.values[size_t(r + (horizontal ? 0 : offset)) * width + c + (horizontal ? offset : 0)] = std::move(*value);
          }
          offset += horizontal ? source.Columns() : source.Rows();
        }
        *array = std::move(output);
        return array->values.front();
      }
      Source lookup, returned;
      Calculation failure;
      const bool use_keys = match || (vector_lookup && cmd.arguments.size() == 2);
      if (!resolve(1, lookup, failure) || (!use_keys && !resolve(2, returned, failure))) return failure;
      const Source& values = use_keys ? lookup : returned;
      const auto* keys = lookup.range ? &*lookup.range : nullptr;
      const int rows = lookup.Rows(), cols = lookup.Columns();
      const bool array_lookup = vector_lookup && use_keys;
      if (!array_lookup && rows != 1 && cols != 1) return FormulaResult{"#VALUE!"};
      // The search vector fixes one dimension of the return range. The
      // matching slice may itself be an entire row or column.
      const bool vertical_keys = array_lookup ? rows >= cols : cols == 1;
      const bool column_keys = vertical_keys && (vector_lookup || rows == values.Rows());
      if (vector_lookup) {
        if (!array_lookup && ((values.Rows() != 1 && values.Columns() != 1) ||
            std::max(rows, cols) != std::max(values.Rows(), values.Columns()))) return FormulaResult{"#N/A"};
      } else if (!column_keys && !(rows == 1 && cols == values.Columns())) return FormulaResult{"#VALUE!"};
      const int result_size = vector_lookup ? 1 : column_keys ? values.Columns() : values.Rows();
      if (result_size > 1 && !array && !reference_result) return {};
      auto key = scalar_argument(0);
      if (!key || !key->Operand()) return key;
      const auto needle = *key->Operand();
      double match_mode = vector_lookup ? -1 : 0, search_mode = 1;
      if (match && !xmatch) {
        double type = 1;
        if (cmd.arguments.size() == 3) {
          auto mode = scalar_argument(2);
          if (!mode || !mode->Operand()) return mode;
          auto number = OperandNumber(*mode->Operand());
          if (!number) return FormulaResult{"#VALUE!"};
          type = *number;
        }
        match_mode = type > 0 ? -1 : type < 0 ? 1 : 2;
      }
      const size_t mode_index = xmatch ? 2 : 4;
      for (size_t i = mode_index; i < cmd.arguments.size(); ++i) {
        auto mode = scalar_argument(i);
        if (!mode || !mode->Operand()) return mode;
        auto number = OperandNumber(*mode->Operand());
        if (!number) return FormulaResult{"#VALUE!"};
        (i == mode_index ? match_mode : search_mode) = *number;
      }
      if (match_mode != 0 && match_mode != -1 && match_mode != 1 && match_mode != 2 && match_mode != 3) return FormulaResult{"#VALUE!"};
      if (search_mode != 1 && search_mode != -1 && search_mode != 2 && search_mode != -2) return FormulaResult{"#VALUE!"};
      const bool binary = !cmd.omitted_lookup_value && std::abs(search_mode) == 2;
      if (binary && match_mode == 2) return {};
      std::optional<ExcelRegex> regex;
      if (match_mode == 3) {
        const auto* text = std::get_if<std::u16string>(&needle);
        if (!text || binary || cmd.omitted_lookup_value || !regex.emplace().Compile(*text, false))
          return FormulaResult{"#VALUE!"};
      }
      std::unique_ptr<RE2> wildcard;
      if (const auto* text = std::get_if<std::u16string>(&needle); text && match_mode == 2)
        wildcard = ExcelWildcard(*text, true);
      auto address = [&](CellAddress first, int index) {
        return CellAddress{first.row + (vertical_keys ? index : 0), first.column + (vertical_keys ? 0 : index)};
      };
      const int length = std::max(rows, cols);
      std::vector<int> positions;
      // Whole-column references are common. A contiguous run of unstored
      // cells has one value, so only its first cell in search order matters.
      if (keys && !binary && length > 4096) {
        auto offset = [&](CellAddress cell) {
          return vertical_keys ? cell.row - keys->cells.first.row : cell.column - keys->cells.first.column;
        };
        std::vector<int> occupied;
        CellRange search_line = keys->cells;
        if (vertical_keys) search_line.last.column = search_line.first.column;
        else search_line.last.row = search_line.first.row;
        if (!VisitSheetCells(keys->sheet, search_line, [&](const Block& block) {
          occupied.push_back(offset({block.row, block.column}));
          return true;
        })) return {};
        if (pending && pending->sheet == keys->sheet && search_line.Contains(pending->address)) {
          int index = offset(pending->address);
          auto at = std::ranges::lower_bound(occupied, index);
          if (at == occupied.end() || *at != index) occupied.insert(at, index);
        }
        int next = 0;
        for (int index : occupied) {
          if (next < index) positions.push_back(search_mode > 0 ? next : index - 1);
          positions.push_back(index);
          next = index + 1;
        }
        if (next < length) positions.push_back(search_mode > 0 ? next : length - 1);
      }
      int low = 0, high = positions.empty() ? length - 1 : static_cast<int>(positions.size()) - 1;
      int found = -1;
      std::optional<SheetOperand> closest;
      while (low <= high) {
        if (++visits > 4 * kMaxDocumentBlocks) return {};
        const int position = binary ? low + (high - low) / 2 : search_mode > 0 ? low : high;
        const int index = positions.empty() ? position : positions[position];
        bool blank = false;
        auto cell = keys ? read_cell(keys->sheet, address(keys->cells.first, index), false, &blank) :
                           Calculation(lookup.data.values[vertical_keys ? size_t(index) * cols : index]);
        if (vector_lookup && cell && (blank || !cell->Operand())) {
          ++low;
          continue;
        }
        if (!cell || !cell->Operand()) return cell;
        const auto value = *cell->Operand();
        const int order = regex ? 0 : CompareOperands(value, needle);
        const auto* text = std::get_if<std::u16string>(&value);
        bool equal = order == 0;
        if (regex) {
          equal = false;
          if (text && !blank) {
            auto match_result = regex->Matches(*text);
            if (!match_result) return FormulaResult{"#VALUE!"};
            equal = *match_result;
          }
        } else if (wildcard) equal = text && RE2::FullMatch(base::UTF16ToUTF8(*text), *wildcard);
        if (cmd.omitted_lookup_value ? blank : equal) {
          found = index;
          if ((!match && !vector_lookup) || xmatch || match_mode == 2) break;
          closest = value;
        } else if (!cmd.omitted_lookup_value && value.index() == needle.index() && ((match_mode == -1 && order < 0) || (match_mode == 1 && order > 0)) &&
            (!closest || CompareOperands(value, *closest) * match_mode < 0 || ((vector_lookup || (match && !xmatch)) && CompareOperands(value, *closest) == 0))) {
          closest = value;
          found = index;
        }
        if (binary ? (order < 0) == (search_mode > 0) : search_mode > 0) low = position + 1;
        else high = position - 1;
      }
      if (found >= 0) {
        if (match) return FormulaResult{double(found + 1)};
        const bool vertical_result = array_lookup ? vertical_keys : vector_lookup ? values.Columns() == 1 : column_keys;
        const int row = vertical_result ? found : array_lookup ? rows - 1 : 0;
        const int column = vertical_result ? (array_lookup ? cols - 1 : 0) : found;
        auto at = [&](int offset) -> Calculation {
          const int r = row + (column_keys ? 0 : offset), c = column + (column_keys ? offset : 0);
          if (!values.range) return values.data.values[size_t(r) * values.Columns() + c];
          const auto first = values.range->cells.first;
          return read_cell(values.range->sheet, {first.row + r, first.column + c});
        };
        if (reference_result && values.range) {
          // A nested lookup can pass its selected row or column by reference,
          // including blank cells, without materializing an entire worksheet row.
          const auto first = values.range->cells.first;
          CellAddress start{first.row + row, first.column + column};
          *reference_result = SheetCommand::RangeArgument{values.range->sheet,
              {start, start.OffsetAlong(!column_keys, result_size - 1)}};
          return {};
        }
        if (result_size == 1) return at(0);
        if (!array || size_t(result_size) > kMaxDocumentBlocks) return {};
        DocumentEdits::LookupArray slice{column_keys ? result_size : 1, {}};
        for (int i = 0; i < result_size; ++i) {
          if (++visits > 4 * kMaxDocumentBlocks) return {};
          auto value = at(i);
          if (!value) return {};
          slice.values.push_back(std::move(*value));
        }
        *array = std::move(slice);
        return array->values.front();
      }
      if (!match && cmd.arguments.size() > 3 && !cmd.omitted_lookup_fallback) {
        const auto* fallback = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[3]);
        if (!fallback) return {};
        return self(self, current_sheet, **fallback, depth + 1, blank_as_text, was_blank, array, reference_result);
      }
      return FormulaResult{"#N/A"};
    }
    if (cmd.operation == Aggregate::kVLookup || cmd.operation == Aggregate::kHLookup) {
      if (cmd.arguments.size() < 3 || cmd.arguments.size() > 4) return {};
      DocumentEdits::LookupArray generated_keys;
      const auto* key_values = &generated_keys.values;
      int key_width = 1;
      std::optional<SheetCommand::RangeArgument> key_range;
      Calculation scalar_key;
      if (const auto* literal = std::get_if<SheetCommand::ArrayArgument>(&cmd.arguments.front())) {
        key_values = &(*literal)->cells;
        key_width = (*literal)->columns;
      } else if (const auto* expression = std::get_if<SheetCommand::Subexpression>(&cmd.arguments.front());
                 expression && (*expression)->MaySpill()) {
        scalar_key = self(self, current_sheet, **expression, depth + 1, false, nullptr, &generated_keys, &key_range);
        key_width = key_range ? key_range->cells.Width() : generated_keys.columns;
        if (!key_range && generated_keys.values.empty() && (!scalar_key || !scalar_key->Operand())) return scalar_key;
      } else {
        scalar_key = scalar_argument(0);
        if (!scalar_key || !scalar_key->Operand()) return scalar_key;
      }
      const auto* table = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments[1]);
      const auto* literal = std::get_if<SheetCommand::ArrayArgument>(&cmd.arguments[1]);
      DocumentEdits::LookupArray computed;
      const std::vector<FormulaResult>* values = literal ? &(*literal)->cells : nullptr;
      int width = literal ? (*literal)->columns : 0;
      std::optional<SheetCommand::RangeArgument> reference;
      if (!literal && !table) {
        auto* expression = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[1]);
        if (!expression) return {};
        auto first = self(self, current_sheet, **expression, depth + 1, false, nullptr, &computed, &reference);
        if (reference) table = &*reference;
        else {
          if (!first) return {};
          if (computed.values.empty()) {
            if (!first->Operand()) return first;
            computed.values.push_back(std::move(*first));
          }
          values = &computed.values;
          width = computed.columns;
        }
      }
      if (values) {
        if (width < 1 || values->empty()) return FormulaResult{"#VALUE!"};
        reference.emplace().cells = {{1, 0}, {static_cast<int>(values->size() / width), width - 1}};
        table = &*reference;
      }
      const bool horizontal = cmd.operation == Aggregate::kHLookup;
      auto ordinal = scalar_argument(2);
      if (!ordinal || !ordinal->Operand()) return ordinal;
      auto index = OperandNumber(*ordinal->Operand());
      if (!index || !std::isfinite(*index) || *index < 1) return FormulaResult{"#VALUE!"};
      auto along = horizontal ? &CellAddress::column : &CellAddress::row;
      auto across = horizontal ? &CellAddress::row : &CellAddress::column;
      if (std::trunc(*index) > table->cells.last.*across - table->cells.first.*across + 1) return FormulaResult{"#REF!"};
      bool approximate = true;
      if (cmd.arguments.size() == 4) {
        auto mode = scalar_argument(3);
        if (!mode || !mode->Operand()) return mode;
        auto flag = LookupMode(*mode->Operand());
        if (!flag) return FormulaResult{"#VALUE!"};
        approximate = *flag;
      }
      std::optional<FormulaResults::LookupIndex> array_index;
      if (values && (key_range ? key_range->cells.CellCount() > 1 : key_values->size() > 1))
        array_index.emplace();
      auto lookup_one = [&](const SheetOperand& needle) -> Calculation {
        std::unique_ptr<RE2> pattern;
        if (auto* text = std::get_if<std::u16string>(&needle); !approximate && text && text->find_first_of(u"*?~") != text->npos)
          pattern = ExcelWildcard(*text, true);
        CellRange keys = table->cells;
        keys.last.*across = keys.first.*across;
        // Reuse the prefix of a shared row or column during this calculation.
        // Wildcards still compare each text value in worksheet order.
        auto fold = [](SheetOperand value) {
          if (auto* text = std::get_if<std::u16string>(&value)) *text = base::i18n::FoldCase(*text);
          return value;
        };
        FormulaResults::LookupIndex* cache = nullptr;
        const bool text_key = std::holds_alternative<std::u16string>(needle);
        const bool ordered_key = approximate && (text_key || std::holds_alternative<double>(needle));
        if ((!approximate && !pattern) || (ordered_key && !pending && (values || table->sheet < worksheet_styles.size()) &&
            results.lookup_entries < kMaxDocumentBlocks)) {
          if (array_index) cache = &*array_index;
          else if (!values) cache = &results.lookups[{table->sheet, keys.first, keys.last, horizontal}];
        }
        if (cache && cache->scanning) cache = nullptr;
        const auto wanted = fold(needle);
        auto lookup_cell = [&](CellAddress address, bool* blank = nullptr) -> Calculation {
          if (!values) return read_cell(table->sheet, address, false, blank);
          return (*values)[(address.row - 1) * width + address.column];
        };
        auto result_at = [&](int position) {
          CellAddress address = table->cells.first;
          address.*along = position;
          address.*across += static_cast<int>(*index) - 1;
          return lookup_cell(address);
        };
        int match = -1;
        auto* ordered = cache && ordered_key ? &cache->ordered[text_key] : nullptr;
        if (ordered) {
          const auto& maxima = ordered->maxima;
          auto found = std::ranges::upper_bound(maxima, wanted, {}, &std::pair<SheetOperand, int>::first);
          if (found != maxima.end()) return found->second < 0 ? Calculation(FormulaResult{"#N/A"}) : result_at(found->second);
          match = ordered->previous;
          if (ordered->scanned >= keys.last.*along) return match < 0 ? Calculation(FormulaResult{"#N/A"}) : result_at(match);
          keys.first.*along = std::max(keys.first.*along, ordered->scanned + 1);
          cache->scanning = true;
        } else if (cache) {
          auto found = cache->first_match.find(wanted);
          if (found != cache->first_match.end()) return result_at(found->second);
          if (cache->last_scanned >= keys.last.*along) return FormulaResult{"#N/A"};
          keys.first.*along = std::max(keys.first.*along, cache->last_scanned + 1);
          cache->scanning = true;
        }
        bool extend_index = ordered != nullptr;
        Calculation failure;
        bool past_key = false;
        auto compare = [&](CellAddress address) {
          bool blank = false;
          auto value = lookup_cell(address, &blank);
          if (!value || !value->Operand()) { failure = value; return false; }
          const auto item = *value->Operand();
          if (approximate) {
            if (extend_index && !values && results.lookup_entries >= kMaxDocumentBlocks) extend_index = false;
            if (extend_index) ordered->scanned = address.*along;
            if (blank || item.index() != needle.index()) return true;
            if (extend_index) {
              auto key = fold(item);
              auto& maxima = ordered->maxima;
              if (maxima.empty() || key > maxima.back().first) {
                maxima.emplace_back(std::move(key), ordered->previous);
                if (!values) ++results.lookup_entries;
              }
              ordered->previous = address.*along;
            }
            past_key = CompareOperands(item, needle) > 0;
            if (!past_key) match = address.*along;
            return !past_key;
          }
          const auto* text = std::get_if<std::u16string>(&item);
          if (cache) {
            auto [found, inserted] = cache->first_match.try_emplace(fold(item), address.*along);
            if (inserted && !values) ++results.lookup_entries;
            cache->last_scanned = address.*along;
            if (found->first == wanted) match = found->second;
          } else if (pattern ? text && RE2::FullMatch(base::UTF16ToUTF8(*text), *pattern) : CompareOperands(needle, item) == 0) {
            match = address.*along;
          }
          return match < 0;
        };
        bool check_pending = !values && pending && pending->sheet == table->sheet && keys.Contains(pending->address);
        bool complete = true;
        if (values) {
          for (auto address = keys.first; address.*along <= keys.last.*along; ++(address.*along)) {
            if (++visits > 4 * kMaxDocumentBlocks) return {};
            if (!compare(address)) { complete = false; break; }
          }
        } else complete = VisitSheetCells(table->sheet, keys, [&](const Block& cell) {
          if (check_pending && pending->address <= CellAddress{cell.row, cell.column}) {
            check_pending = false;
            if (!compare(pending->address)) return false;
            if (pending->address == CellAddress{cell.row, cell.column}) return true;
          }
          return compare({cell.row, cell.column});
        }, &visits);
        if (complete && check_pending) complete = compare(pending->address);
        if (cache) {
          cache->scanning = false;
          if (complete && extend_index) ordered->scanned = keys.last.*along;
          if (complete && !approximate) cache->last_scanned = keys.last.*along;
        }
        if (approximate && !complete && !past_key) return failure;
        if (match < 0) return complete || past_key ? Calculation(FormulaResult{"#N/A"}) : failure;
        return result_at(match);
      };
      if (!key_range && key_values->empty()) return lookup_one(*scalar_key->Operand());
      const int64_t count = key_range ? key_range->cells.CellCount() : static_cast<int64_t>(key_values->size());
      if (!count || count > static_cast<int64_t>(kMaxDocumentBlocks)) return FormulaResult{"#SPILL!"};
      if (!array && count > 1) return FormulaResult{"#VALUE!"};
      DocumentEdits::LookupArray output{key_width, {}};
      output.values.reserve(count);
      for (int i = 0; i < count; ++i) {
        if (++visits > 4 * kMaxDocumentBlocks) return {};
        auto key = key_range ? read_cell(key_range->sheet, output.AddressAt(key_range->cells.first, i)) :
                               Calculation((*key_values)[i]);
        if (!key) return {};
        auto operand = key->Operand();
        auto value = operand ? lookup_one(*operand) : key;
        if (!value) return {};
        output.values.push_back(std::move(*value));
      }
      if (!array) return output.values.front();
      *array = std::move(output);
      return array->values.front();
    }
    const bool edge = cmd.operation == Aggregate::kLeft || cmd.operation == Aggregate::kRight;
    if (cmd.operation == Aggregate::kSubstitute) {
      if (cmd.arguments.size() < 3 || cmd.arguments.size() > 4) return {};
      std::array<std::u16string, 3> text;
      double instance = 0;
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        const auto* arg = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[i]);
        if (!arg) return {};
        auto value = self(self, current_sheet, **arg, depth + 1, i < text.size());
        if (!value || !value->Operand()) return value;
        if (i < text.size()) text[i] = OperandText(*value->Operand());
        else {
          auto n = OperandNumber(*value->Operand());
          if (!n || !std::isfinite(*n) || *n < 1) return FormulaResult{"#VALUE!"};
          instance = std::trunc(*n);
        }
      }
      const auto& [input, needle, replacement] = text;
      if (needle.empty()) return FormulaResult{input};
      std::u16string result;
      size_t copied = 0, match = 0;
      for (size_t at = input.find(needle); at != input.npos; at = input.find(needle, at + needle.size())) {
        ++match;
        if (instance && instance != match) continue;
        if (result.size() + at - copied + replacement.size() > 32767) return FormulaResult{"#VALUE!"};
        result.append(input, copied, at - copied).append(replacement);
        copied = at + needle.size();
        if (instance) break;
      }
      if (result.size() + input.size() - copied > 32767) return FormulaResult{"#VALUE!"};
      result.append(input, copied);
      return FormulaResult{std::move(result)};
    }
    if (edge || cmd.operation == Aggregate::kMid || cmd.operation == Aggregate::kReplace) {
      const bool replace = cmd.operation == Aggregate::kReplace;
      if (edge ? (cmd.arguments.empty() || cmd.arguments.size() > 2) : cmd.arguments.size() != (replace ? 4u : 3u)) return {};
      std::u16string text, replacement;
      size_t start = 0, count = edge ? 1 : 0;
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        const auto* arg = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[i]);
        if (!arg) return {};
        const bool string_arg = i == 0 || i == 3;
        auto value = self(self, current_sheet, **arg, depth + 1, string_arg);
        if (!value || !value->Operand()) return value;
        if (string_arg) (i ? replacement : text) = OperandText(*value->Operand());
        else {
          auto number = OperandNumber(*value->Operand());
          const bool position = !edge && i == 1;
          if (!number || !std::isfinite(*number) || *number < (position ? 1 : 0)) return FormulaResult{"#VALUE!"};
          (position ? start : count) = static_cast<size_t>(std::min(std::trunc(*number) - position, static_cast<double>(text.size())));
        }
      }
      auto advance = [&](size_t pos, size_t length) {
        while (pos < text.size() && length--) {
          const auto ch = text[pos++];
          if (unicode_length && U16_IS_LEAD(ch) && pos < text.size() && U16_IS_TRAIL(text[pos])) ++pos;
        }
        return pos;
      };
      if (cmd.operation == Aggregate::kRight) {
        size_t pos = text.size();
        while (pos && count--) {
          const auto ch = text[--pos];
          if (unicode_length && U16_IS_TRAIL(ch) && pos && U16_IS_LEAD(text[pos - 1])) --pos;
        }
        return FormulaResult{text.substr(pos)};
      }
      const size_t begin = advance(0, start), length = advance(begin, count) - begin;
      if (!replace) return FormulaResult{text.substr(begin, length)};
      if (text.size() - length + replacement.size() > 32767) return FormulaResult{"#VALUE!"};
      text.replace(begin, length, replacement);
      return FormulaResult{std::move(text)};
    }
    if (cmd.operation == Aggregate::kSearch || cmd.operation == Aggregate::kFind || cmd.operation == Aggregate::kRegexTest ||
        cmd.operation == Aggregate::kRegexExtract || cmd.operation == Aggregate::kRegexReplace) {
      const bool extract = cmd.operation == Aggregate::kRegexExtract;
      const bool replace = cmd.operation == Aggregate::kRegexReplace;
      const size_t text_count = replace ? 3 : 2;
      if (cmd.arguments.size() < text_count || cmd.arguments.size() > (replace ? 5u : extract ? 4u : 3u)) return {};
      std::array<std::u16string, 3> text;
      double start = extract || replace ? 0 : 1, case_mode = 0;
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        const auto* arg = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[i]);
        if (!arg) return {};
        auto value = self(self, current_sheet, **arg, depth + 1, i < text_count);
        if (!value || !value->Operand()) return value;
        if (i < text_count) text[i] = OperandText(*value->Operand());
        else {
          auto number = OperandNumber(*value->Operand());
          if (!number) return FormulaResult{"#VALUE!"};
          if (i == text_count) start = *number;
          else case_mode = *number;
        }
      }
      if (replace || extract || cmd.operation == Aggregate::kRegexTest) {
        if (cmd.operation == Aggregate::kRegexTest && cmd.arguments.size() == 3) case_mode = start;
        if (extract && start != 0 && start != 1 && start != 2) return FormulaResult{"#VALUE!"};
        ExcelRegex regex;
        if ((case_mode != 0 && case_mode != 1) || !regex.Compile(text[1], case_mode == 1, replace || (extract && start == 2)))
          return FormulaResult{"#VALUE!"};
        if (replace) {
          if (!std::isfinite(start)) return FormulaResult{"#VALUE!"};
          return regex.Replace(text[0], text[2], std::trunc(start));
        }
        if (extract) return regex.Extract(text[0], static_cast<int>(start), array);
        auto matched = regex.Matches(text[0]);
        if (!matched) return FormulaResult{"#VALUE!"};
        return FormulaResult{*matched};
      }
      return FindText(text[0], text[1], start, cmd.operation == Aggregate::kSearch, unicode_length);
    }
    if (cmd.operation == Aggregate::kHyperlink) {
      auto target = scalar_argument(0);
      if (!target || !target->Operand()) return target;
      auto display = cmd.arguments.size() == 2 ? scalar_argument(1) : target;
      if (link && display && display->Operand()) *link = base::UTF16ToUTF8(OperandText(*target->Operand()));
      return display;
    }
    if (cmd.operation == Aggregate::kUpper || cmd.operation == Aggregate::kLower) {
      auto value = scalar_argument(0, true);
      if (!value || !value->Operand()) return value;
      auto text = OperandText(*value->Operand());
      return FormulaResult{cmd.operation == Aggregate::kUpper ? base::i18n::ToUpper(text) : base::i18n::ToLower(text)};
    }
    const bool date_value = cmd.operation == Aggregate::kDateValue;
    const bool time_value = cmd.operation == Aggregate::kTimeValue;
    if (cmd.operation == Aggregate::kExact || cmd.operation == Aggregate::kTextValue || date_value || time_value) {
      auto first = scalar_argument(0, cmd.operation == Aggregate::kExact);
      if (!first || !first->Operand()) return first;
      if (cmd.operation == Aggregate::kExact) {
        auto second = scalar_argument(1, true);
        if (!second || !second->Operand()) return second;
        return FormulaResult{OperandText(*first->Operand()) == OperandText(*second->Operand())};
      }
      if (std::holds_alternative<double>(first->value)) {
        if (date_value || time_value) return FormulaResult{"#VALUE!"};
        return first;
      }
      const auto source = OperandText(*first->Operand());
      return ParseValueText(source, cmd.operation, date1904);
    }
    if (cmd.operation == Aggregate::kNumberValue) {
      auto input = scalar_argument(0);
      if (!input || !input->Operand()) return input;
      auto text = OperandText(*input->Operand());
      UErrorCode status = U_ZERO_ERROR;
      icu::DecimalFormatSymbols symbols(status);
      if (U_FAILURE(status)) return {};
      auto decimal = symbols.getSymbol(icu::DecimalFormatSymbols::kDecimalSeparatorSymbol).charAt(0);
      auto grouping = symbols.getSymbol(icu::DecimalFormatSymbols::kGroupingSeparatorSymbol).charAt(0);
      for (size_t i = 1; i < cmd.arguments.size(); ++i) {
        if (std::holds_alternative<std::string>(cmd.arguments[i])) continue;
        auto option = scalar_argument(i);
        if (!option || !option->Operand()) return option;
        auto symbol = OperandText(*option->Operand());
        (i == 1 ? decimal : grouping) = symbol.empty() ? 0 : symbol.front();
      }
      std::erase(text, u' ');
      if (text.empty()) return FormulaResult{0.0};
      size_t percents = 0;
      while (!text.empty() && text.back() == u'%') { text.pop_back(); ++percents; }
      std::string digits;
      bool fraction = false;
      for (char16_t ch : text) {
        if (ch == decimal) {
          if (fraction) return FormulaResult{"#VALUE!"};
          fraction = true;
          digits += '.';
        } else if (ch == grouping) {
          if (fraction) return FormulaResult{"#VALUE!"};
        } else if (ch >= u'0' && ch <= u'9') digits += static_cast<char>(ch);
        else if (ch == u'+' || ch == u'-' || ch == u'E' || ch == u'e') digits += static_cast<char>(ch);
        else return FormulaResult{"#VALUE!"};
      }
      auto value = ParseSheetNumber(digits);
      if (!value) return FormulaResult{"#VALUE!"};
      return FormulaResult{*value * std::pow(.01, static_cast<double>(percents))};
    }
    if (cmd.operation == Aggregate::kDatabaseGet || cmd.operation == Aggregate::kDatabaseSum || cmd.operation == Aggregate::kDatabaseCount ||
        cmd.operation == Aggregate::kDatabaseCountA || cmd.operation == Aggregate::kDatabaseAverage) {
      using Range = SheetCommand::RangeArgument;
      if (cmd.arguments.size() != 3) return {};
      auto* data = std::get_if<Range>(&cmd.arguments[0]);
      auto* criteria = std::get_if<Range>(&cmd.arguments[2]);
      if (!data || !criteria || criteria->cells.Height() < 2) return FormulaResult{"#VALUE!"};
      auto read = [&](const Range& source, int row, int column, bool* blank = nullptr) {
        return read_cell(source.sheet, {source.cells.first.row + row, source.cells.first.column + column}, true, blank);
      };
      std::map<std::u16string, int> headers;
      for (int column = 0; column < data->cells.Width(); ++column) {
        auto header = read(*data, 0, column);
        if (!header || !header->Operand()) return header;
        headers.try_emplace(base::i18n::FoldCase(OperandText(*header->Operand())), column);
      }
      int field = -1;
      if (!std::holds_alternative<std::string>(cmd.arguments[1])) {
        auto value = scalar_argument(1);
        if (!value || !value->Operand()) return value;
        if (auto number = std::get_if<double>(&value->value)) {
          if (*number < 1 || *number > data->cells.Width() || std::trunc(*number) != *number) return FormulaResult{"#VALUE!"};
          field = static_cast<int>(*number) - 1;
        } else {
          auto it = headers.find(base::i18n::FoldCase(OperandText(*value->Operand())));
          if (it == headers.end()) return FormulaResult{"#VALUE!"};
          field = it->second;
        }
      }
      std::vector<int> columns;
      for (int col = 0; col < criteria->cells.Width(); ++col) {
        auto header = read(*criteria, 0, col);
        if (!header || !header->Operand()) return header;
        auto it = headers.find(base::i18n::FoldCase(OperandText(*header->Operand())));
        columns.push_back(it == headers.end() ? -1 : it->second);
      }
      struct FormulaCriterion { CellAddress origin; SheetCommand formula; };
      struct Clause {
        std::vector<std::pair<int, ExcelCriterion>> fields;
        std::vector<FormulaCriterion> formulas;
      };
      std::vector<Clause> alternatives;
      for (int row = 1; row < criteria->cells.Height(); ++row) {
        auto& clause = alternatives.emplace_back();
        for (int col = 0; col < criteria->cells.Width(); ++col) {
          bool blank = false;
          auto value = read(*criteria, row, col, &blank);
          if (!value || !value->Operand()) return value;
          if (blank) continue;
          if (columns[col] < 0) {
            CellAddress origin{criteria->cells.first.row + row, criteria->cells.first.column + col};
            const size_t position = CellPosition(criteria->sheet, origin);
            if (position >= blocks.size()) return {};
            const auto& cell = blocks[position];
            if (cell.section != criteria->sheet || cell.row != origin.row || cell.column != origin.column) return {};
            auto formula = base::UTF16ToUTF8(FormulaTooltip(cell));
            if (!formula.starts_with('=')) return {};
            auto syntax = ParseExpression(std::string_view(formula).substr(1), *this, criteria->sheet, true, depth + 1,
                                          origin, false, false, nullptr, true);
            if (!syntax) return {};
            clause.formulas.push_back({origin, std::move(*syntax)});
            continue;
          }
          if (auto* text = std::get_if<std::u16string>(&value->value); text && !text->empty() &&
              text->find_first_of(u"<=>*?~") == text->npos && !ParseSheetNumber(base::UTF16ToUTF8(*text)))
            *text += u'*';
          clause.fields.emplace_back(columns[col], ExcelCriterion(*value));
        }
        if (clause.fields.empty() && clause.formulas.empty()) { alternatives.clear(); break; }
      }
      Calculation unique;
      size_t numeric_count = 0;
      double total = 0;
      for (int row = 1; row < data->cells.Height(); ++row) {
        if (++visits > 4 * kMaxDocumentBlocks) return {};
        bool matches = alternatives.empty();
        for (const auto& clause : alternatives) {
          bool pass = true;
          for (const auto& [col, criterion] : clause.fields) {
            bool blank = false;
            auto value = read(*data, row, col, &blank);
            if (!value) return {};
            if (!criterion.Matches(blank ? Calculation{} : value)) { pass = false; break; }
          }
          if (!pass) continue;
          for (const auto& predicate : clause.formulas) {
            bool valid = true;
            auto expression = BindFormula(predicate.formula, {predicate.origin.row + row - 1, predicate.origin.column},
                                          predicate.origin, valid);
            // Shifted references must be covered by the database dependency.
            // Absolute references are already tracked through the criterion cell.
            if (!valid || AnyReference(expression, [&](const Range& ref) {
                  return (ref.relative_axes & (Range::kFirstRow | Range::kLastRow)) &&
                      (ref.sheet != data->sheet || !data->cells.Contains(ref.cells.first) || !data->cells.Contains(ref.cells.last));
                })) return {};
            auto condition = self(self, criteria->sheet, expression, depth + 1);
            if (!condition) return {};
            if (!FormulaIsTrue(condition)) { pass = false; break; }
          }
          if (pass) { matches = true; break; }
        }
        if (!matches) continue;
        if (cmd.operation == Aggregate::kDatabaseGet && unique) return FormulaResult{"#NUM!"};
        if (field < 0) { ++total; continue; }
        bool blank = false;
        auto value = read(*data, row, field, &blank);
        if (!value) return {};
        if (cmd.operation == Aggregate::kDatabaseGet) { unique = blank ? FormulaResult{0.} : *value; continue; }
        if (blank) continue;
        if (cmd.operation == Aggregate::kDatabaseCountA) ++total;
        else if (auto number = std::get_if<double>(&value->value)) {
          ++numeric_count;
          total += cmd.operation == Aggregate::kDatabaseCount ? 1 : *number;
        } else if (cmd.operation != Aggregate::kDatabaseCount && !value->Operand()) return value;
      }
      if (cmd.operation == Aggregate::kDatabaseAverage) {
        if (!numeric_count) return FormulaResult{"#DIV/0!"};
        total /= numeric_count;
      }
      if (cmd.operation == Aggregate::kDatabaseGet) return unique.value_or(FormulaResult{"#VALUE!"});
      return std::isfinite(total) ? FormulaResult{total} : FormulaResult{"#NUM!"};
    }
    if (cmd.operation == Aggregate::kLen || cmd.operation == Aggregate::kTrim) {
      if (cmd.arguments.size() != 1) return {};
      const auto* arg = std::get_if<SheetCommand::Subexpression>(&cmd.arguments.front());
      if (!arg) return {};
      const auto result = self(self, current_sheet, **arg, depth + 1, true);
      if (!result || !result->Operand()) return result;
      const auto text = OperandText(*result->Operand());
      if (cmd.operation == Aggregate::kTrim) {
        std::u16string trimmed;
        bool space = false;
        for (char16_t c : text) {
          if (c == u' ') { space = !trimmed.empty(); continue; }
          if (space) trimmed.push_back(u' ');
          space = false;
          trimmed.push_back(c);
        }
        return FormulaResult{std::move(trimmed)};
      }
      size_t length = text.size();
      if (unicode_length) {
        for (size_t i = 1; i < text.size(); ++i)
          if (text[i] >= 0xdc00 && text[i] <= 0xdfff && text[i - 1] >= 0xd800 && text[i - 1] <= 0xdbff) --length;
      }
      return FormulaResult{static_cast<double>(length)};
    }
    if (IsTypePredicate(cmd.operation)) {
      if (cmd.arguments.size() != 1) return {};
      const auto* arg = std::get_if<SheetCommand::Subexpression>(&cmd.arguments.front());
      SheetCommand input{Aggregate::kArithmetic, {}, {}, {}};
      input.reference_origin = cmd.reference_origin;
      if (const auto* literal = std::get_if<SheetCommand::ArrayArgument>(&cmd.arguments.front()))
        input.arguments.push_back(FormulaLiteral((*literal)->cells.front()));
      else if (!arg) input.arguments.push_back(cmd.arguments.front());
      bool blank = false;
      auto result = self(self, current_sheet, arg ? **arg : input, depth + 1, false, &blank);
      if (!result) return {};
      if (cmd.operation == Aggregate::kIsBlank) return FormulaResult{blank};
      if (cmd.operation == Aggregate::kIsNumber) return FormulaResult{!blank && result->Number().has_value()};
      if (cmd.operation == Aggregate::kIsLogical) return FormulaResult{std::holds_alternative<bool>(result->value)};
      if (cmd.operation == Aggregate::kIsNonText) return FormulaResult{blank || !std::holds_alternative<std::u16string>(result->value)};
      if (cmd.operation == Aggregate::kIsText) return FormulaResult{std::holds_alternative<std::u16string>(result->value)};
      const auto* code = std::get_if<std::string>(&result->value);
      if (cmd.operation == Aggregate::kErrorType) {
        static constexpr std::string_view errors[] = {"#NULL!", "#DIV/0!", "#VALUE!", "#REF!", "#NAME?", "#NUM!", "#N/A", "#GETTING_DATA"};
        if (code) {
          auto found = std::ranges::find(errors, *code);
          if (found != std::end(errors)) return FormulaResult{double(found - errors + 1)};
        }
        return FormulaResult{"#N/A"};
      }
      if (cmd.operation == Aggregate::kIsErr) return FormulaResult{code && *code != "#N/A"};
      return FormulaResult{code && (cmd.operation == Aggregate::kIsError || *code == "#N/A")};
    }
    if (cmd.operation == Aggregate::kTextBefore || cmd.operation == Aggregate::kTextAfter) {
      const bool before = cmd.operation == Aggregate::kTextBefore;
      auto text = scalar_argument(0), delimiter = scalar_argument(1);
      if (!text || !text->Operand()) return text;
      if (!delimiter || !delimiter->Operand()) return delimiter;
      const auto input = OperandText(*text->Operand());
      const auto separator = OperandText(*delimiter->Operand());
      int instance = 1;
      bool ignore_case = false, match_end = false;
      for (size_t i = 2; i < std::min<size_t>(5, cmd.arguments.size()); ++i) {
        if (std::holds_alternative<std::string>(cmd.arguments[i])) continue;
        auto value = scalar_argument(i);
        if (!value || !value->Operand()) return value;
        auto n = OperandNumber(*value->Operand());
        if (!n || !std::isfinite(*n)) return FormulaResult{"#VALUE!"};
        if (i == 2) {
          if (std::trunc(*n) == 0 || std::abs(*n) > INT_MAX) return FormulaResult{"#VALUE!"};
          instance = static_cast<int>(*n);
        } else {
          if (*n != 0 && *n != 1) return FormulaResult{"#VALUE!"};
          (i == 3 ? ignore_case : match_end) = *n != 0;
        }
      }
      const bool reverse = instance < 0;
      if (input.empty() || separator.empty()) return FormulaResult{before == reverse ? input : std::u16string()};
      std::vector<size_t> offsets;
      const auto chars = TextCodePoints(input, ignore_case, &offsets);
      const auto key = TextCodePoints(separator, ignore_case, nullptr);
      if (instance > static_cast<int>(chars.size())) return FormulaResult{"#VALUE!"};
      size_t cursor = reverse ? chars.size() : 0;
      for (int left = std::abs(instance); left; --left) {
        const size_t pos = reverse ? (cursor < key.size() ? chars.npos : chars.rfind(key, cursor-key.size())) :
                                     chars.find(key, cursor);
        if (pos == chars.npos) {
          if (match_end && left == 1) return FormulaResult{before != reverse ? input : std::u16string()};
          if (cmd.arguments.size() == 6 && !std::holds_alternative<std::string>(cmd.arguments[5])) return scalar_argument(5);
          return FormulaResult{"#N/A"};
        }
        if (left == 1) return FormulaResult{before ? input.substr(0, offsets[pos]) : input.substr(offsets[pos + key.size()])};
        cursor = reverse ? pos : pos + key.size();
      }
      return FormulaResult{"#N/A"};
    }
    if (cmd.operation == Aggregate::kTextJoin || cmd.operation == Aggregate::kConcat) {
      const bool join = cmd.operation == Aggregate::kTextJoin;
      bool ignore_empty = true;
      if (join) {
        auto flag = scalar_argument(1);
        if (!flag || !flag->Operand()) return flag;
        auto mode = LookupMode(*flag->Operand());
        if (!mode) return FormulaResult{"#VALUE!"};
        ignore_empty = *mode;
      }
      std::vector<std::u16string> delimiters;
      std::u16string output;
      uint64_t items = 0;
      std::vector<size_t> nonempty_delimiters;
      Calculation failure;
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        if (join && i == 1) continue;
        auto append = [&](std::u16string_view text) {
          if (join && i == 0) {
            if (delimiters.size() >= kMaxDocumentBlocks) return false;
            if (!text.empty()) nonempty_delimiters.push_back(delimiters.size());
            delimiters.emplace_back(text);
            return true;
          }
          if (ignore_empty && text.empty()) return true;
          if (join && delimiters.empty()) return false;
          const std::u16string_view separator = join && items ? std::u16string_view(delimiters[(items - 1) % delimiters.size()]) : std::u16string_view();
          if (separator.size() + text.size() > 32767 - output.size()) {
            failure = FormulaResult{"#VALUE!"};
            return false;
          }
          output.append(separator).append(text);
          ++items;
          return true;
        };
        auto consume = [&](const FormulaResult& value) {
          auto operand = value.Operand();
          if (operand) return append(OperandText(*operand));
          failure = value;
          return false;
        };
        const auto& arg = cmd.arguments[i];
        if (auto* range = std::get_if<SheetCommand::RangeArgument>(&arg)) {
          const auto& area = range->cells;
          int64_t cursor = 0;
          auto blanks = [&](int64_t end) {
            if ((!join || i) && ignore_empty) {
              cursor = end;
              return true;
            }
            while (cursor < end) {
              // Jump over empty separators in sparse full-column references.
              if (i && items) {
                int64_t skip = end - cursor;
                if (!nonempty_delimiters.empty()) {
                  const size_t phase = (items - 1) % delimiters.size();
                  const auto next = std::ranges::lower_bound(nonempty_delimiters, phase);
                  const size_t stop = next == nonempty_delimiters.end() ? delimiters.size() + nonempty_delimiters.front() : *next;
                  skip = std::min<int64_t>(skip, stop - phase);
                }
                cursor += skip;
                items += skip;
                if (cursor == end) break;
              }
              ++cursor;
              if (!append(u"")) return false;
            }
            return true;
          };
          auto cell = [&](CellAddress address) {
            const int64_t offset = int64_t(address.row - area.first.row) * area.Width() + address.column - area.first.column;
            if (!blanks(offset)) return false;
            ++cursor;
            auto value = read_cell(range->sheet, address, true);
            return value && consume(*value);
          };
          bool insert = pending && pending->sheet == range->sheet && area.Contains(pending->address);
          if (!VisitSheetCells(range->sheet, area, [&](const Block& block) {
              const CellAddress address{block.row, block.column};
              if (insert && pending->address <= address) {
                insert = false;
                if (!cell(pending->address)) return false;
                if (pending->address == address) return true;
              }
              return cell(address);
            }, &visits) || (insert && !cell(pending->address)) || !blanks(area.CellCount())) return failure;
        } else if (auto* array_argument = std::get_if<SheetCommand::ArrayArgument>(&arg)) {
          for (const auto& value : (*array_argument)->cells) if (!consume(value)) return failure;
        } else {
          const auto* expression = std::get_if<SheetCommand::Subexpression>(&arg);
          if (!expression) return {};
          DocumentEdits::LookupArray values;
          auto value = self(self, current_sheet, **expression, depth + 1, true, nullptr, &values);
          if (!value) return {};
          if (values.values.empty()) {
            if (!consume(*value)) return failure;
          } else for (const auto& entry : values.values) if (!consume(entry)) return failure;
        }
      }
      return FormulaResult{std::move(output)};
    }
    if (cmd.operation == Aggregate::kText) {
      auto value = scalar_argument(0);
      if (!value || !value->Operand()) return value;
      auto format_code = scalar_argument(1);
      if (!format_code || !format_code->Operand()) return format_code;
      const auto number = OperandNumber(*value->Operand());
      if (!number) return value;
      const auto code = base::UTF16ToUTF8(OperandText(*format_code->Operand()));
      if (code.empty()) return FormulaResult{std::u16string()};
      auto text = FormatNumberCode(*number, code, date1904);
      return text ? FormulaResult{std::move(*text)} : FormulaResult{"#VALUE!"};
    }
    if (cmd.operation == Aggregate::kAbs || cmd.operation == Aggregate::kSign) {
      if (cmd.arguments.size() != 1) return {};
      auto value = scalar_argument(0);
      if (!value || !value->Operand()) return value;
      const auto number = OperandNumber(*value->Operand());
      if (!number) return FormulaResult{"#VALUE!"};
      return FormulaResult{cmd.operation == Aggregate::kAbs ? std::abs(*number) : double((*number > 0) - (*number < 0))};
    }
    if (cmd.operation == Aggregate::kRand) return FormulaResult{next_random(current_sheet)};
    if (cmd.operation == Aggregate::kRandBetween) {
      std::array<double, 2> bounds;
      for (size_t i = 0; i < bounds.size(); ++i) {
        auto value = scalar_argument(i);
        if (!value || !value->Operand()) return value;
        auto number = OperandNumber(*value->Operand());
        if (!number) return FormulaResult{"#VALUE!"};
        bounds[i] = i ? std::floor(*number) : std::ceil(*number);
      }
      if (bounds[0] > bounds[1]) return FormulaResult{"#NUM!"};
      const long double width = static_cast<long double>(bounds[1]) - bounds[0] + 1;
      return FormulaResult{std::min(bounds[1], static_cast<double>(bounds[0] + std::floor(next_random(current_sheet) * width)))};
    }
    if (cmd.operation == Aggregate::kRate || cmd.operation == Aggregate::kNper) {
      const bool rate = cmd.operation == Aggregate::kRate;
      std::array<double, 6> args{0, 0, 0, 0, 0, .1};
      if (cmd.arguments.size() < 3 || cmd.arguments.size() > (rate ? 6u : 5u)) return {};
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        auto value = scalar_argument(i);
        if (!value || !value->Operand()) return value;
        auto n = OperandNumber(*value->Operand());
        if (!n) return FormulaResult{"#VALUE!"};
        args[i] = *n;
      }
      const auto [first, payment, pv, fv, type, guess] = args;
      if (!rate) {
        if (first <= -1.) return FormulaResult{"#NUM!"};
        if (!first && !payment) return FormulaResult{"#DIV/0!"};
        const double annuity = payment * (type != 0 ? 1. + first : 1.);
        const double periods = first ? std::log1p(-first * (pv + fv) / (annuity + first * pv)) /
            std::log1p(first) : -(pv + fv) / payment;
        return std::isfinite(periods) ? FormulaResult{periods} : FormulaResult{"#NUM!"};
      }
      if (first <= 0 || guess <= -1. || std::min({pv, fv, payment}) >= 0 ||
          std::max({pv, fv, payment}) <= 0) return FormulaResult{"#NUM!"};
      double r = guess;
      for (int i = 0; i < 20; ++i) {
        const double accrual = first * std::log1p(r);
        const bool discounted = accrual > 300.;
        const double periods = discounted ? -first : first;
        const double exponent = discounted ? -accrual : accrual;
        const double change = std::expm1(exponent), growth = std::exp(exponent);
        const double derivative = periods * growth / (1. + r);
        const double annuity = r ? (discounted ? -change : change) / r : first;
        const double slope = std::abs(r) * std::max(1., first) < 1e-7 ?
            (discounted ? -first * (first + 1.) : first * (first - 1.)) / 2. :
            ((discounted ? -derivative : derivative) - annuity) / r;
        const double due = type != 0 ? 1. + r : 1.;
        const double balance = discounted ? fv : pv;
        const double residual = balance * growth + payment * due * annuity + (discounted ? pv : fv);
        const double gradient = balance * derivative + payment * (due * slope + (type != 0 ? annuity : 0.));
        if (!std::isfinite(residual)) break;
        if (!residual) return FormulaResult{r};
        if (!gradient || !std::isfinite(gradient)) break;
        const double step = residual / gradient;
        const double next = r - step;
        if (!std::isfinite(next)) break;
        if (next > -1. && std::abs(step) <= 1e-7) return FormulaResult{next};
        r = next > -1. ? next : (r - 1.) / 2.;
      }
      return FormulaResult{"#NUM!"};
    }
    const bool balance = cmd.operation == Aggregate::kPv || cmd.operation == Aggregate::kFv;
    if (balance || cmd.operation == Aggregate::kPmt || cmd.operation == Aggregate::kIpmt || cmd.operation == Aggregate::kPpmt) {
      const bool breakdown = !balance && cmd.operation != Aggregate::kPmt;
      const size_t required = breakdown ? 4 : 3;
      if (cmd.arguments.size() < required || cmd.arguments.size() > required + 2) return {};
      std::array<double, 6> args{};
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        auto value = scalar_argument(i);
        if (!value || !value->Operand()) return value;
        auto number = OperandNumber(*value->Operand());
        if (!number) return FormulaResult{"#VALUE!"};
        args[i] = *number;
      }
      const double rate = args[0], periods = args[required - 2], present = args[required - 1], future = args[required];
      const double period = breakdown ? args[1] : 1.;
      const bool due = args[required + 1] != 0.;
      if (balance) {
        const bool discount = cmd.operation == Aggregate::kPv;
        if (discount && rate == -1. && periods > 0.) return FormulaResult{"#DIV/0!"};
        const double exponent = discount ? -periods : periods;
        const double change = rate > -1. ? std::expm1(exponent * std::log1p(rate)) : std::pow(1. + rate, exponent) - 1.;
        const double growth = rate > -1. ? std::exp(exponent * std::log1p(rate)) : std::pow(1. + rate, exponent);
        const double annuity = rate ? (discount ? -change : change) / rate : periods;
        const double result = -(args[3] == 0. ? 0. : args[3] * growth) -
            (args[2] == 0. ? 0. : args[2] * annuity * (due ? 1. + rate : 1.));
        return std::isfinite(result) ? FormulaResult{result} : FormulaResult{"#NUM!"};
      }
      if (breakdown && (period < 1. || period > periods)) return FormulaResult{"#NUM!"};
      if (!periods) return FormulaResult{"#DIV/0!"};
      double payment = -(present + future) / periods, interest = 0.;
      if (rate) {
        // expm1 retains precision for small rates. Discount for growing balances
        // to avoid overflowing (1 + rate)^periods on long amortization schedules.
        auto growth = [&](double n) {
          return rate > -1. ? std::expm1(n * std::log1p(rate)) : std::pow(1. + rate, n) - 1.;
        };
        const double factor = due ? 1. + rate : 1.;
        const bool discount = rate > -1. && periods * std::log1p(rate) > 0.;
        const double change = growth(discount ? -periods : periods);
        if (!change || !factor) return FormulaResult{"#DIV/0!"};
        payment = discount ? rate * (present + future * (1. + change)) / (change * factor) :
                             -rate * (present * (1. + change) + future) / (change * factor);
        if (breakdown && !(due && period == 1.)) {
          // Evaluate from the nearer end so the accumulated interest stays
          // accurate in the final periods of a long loan.
          if (rate > 0 && period > periods / 2.) {
            const double remaining = growth(-(periods - period + 1.));
            interest = (future * (1. + remaining) * rate - payment * factor * remaining) / factor;
          } else {
            const double elapsed = growth(period - 1.);
            interest = -(present * rate * (1. + elapsed) + payment * factor * elapsed) / factor;
          }
        }
      }
      const double result = !breakdown ? payment : cmd.operation == Aggregate::kIpmt ? interest : payment - interest;
      return std::isfinite(result) ? FormulaResult{result} : FormulaResult{"#NUM!"};
    }
    if (IsElementwiseMath(cmd.operation)) {
      if (cmd.arguments.empty() || cmd.arguments.size() > 3) return {};
      std::array<double, 3> args{0, 1, 0};
      SheetCommand operand{Aggregate::kArithmetic, {}, {}, {}};
      operand.reference_origin = cmd.reference_origin;
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        const auto& arg = cmd.arguments[i];
        const auto* nested = std::get_if<SheetCommand::Subexpression>(&arg);
        if (const auto* literal = std::get_if<SheetCommand::ArrayArgument>(&arg))
          operand.arguments = {FormulaLiteral((*literal)->cells.front())};
        else if (!nested) operand.arguments = {arg};
        auto value = self(self, current_sheet, nested ? **nested : operand, depth + 1);
        if (!value || !value->Operand()) return value;
        if ((cmd.operation == Aggregate::kIsEven || cmd.operation == Aggregate::kIsOdd) && std::holds_alternative<bool>(value->value))
          return FormulaResult{"#VALUE!"};
        auto number = OperandNumber(*value->Operand());
        if (!number) return FormulaResult{"#VALUE!"};
        args[i] = *number;
      }
      if (cmd.operation == Aggregate::kIsEven || cmd.operation == Aggregate::kIsOdd) {
        const bool odd = std::fmod(std::trunc(args[0]), 2.) != 0.;
        return FormulaResult{cmd.operation == Aggregate::kIsOdd ? odd : !odd};
      }
      if (cmd.operation == Aggregate::kSqrt) return args[0] < 0 ? FormulaResult{"#NUM!"} : FormulaResult{std::sqrt(args[0])};
      if (cmd.operation == Aggregate::kPower) {
        std::vector<SheetOperand> operands{args[0], args[1]};
        auto error = ApplySheetOperator(SheetCommand::Operator::kPower, operands);
        return error.empty() ? FormulaResult{std::get<double>(operands.front())} : FormulaResult{std::string(error)};
      }
      const double step = std::abs(args[1]);
      if (step == 0 || args[0] == 0) return FormulaResult{0.0};
      if (cmd.operation == Aggregate::kMRound) {
        if (std::signbit(args[0]) != std::signbit(args[1])) return FormulaResult{"#NUM!"};
        const double product = std::round(args[0] / step) * step;
        return std::isfinite(product) ? FormulaResult{product} : FormulaResult{"#NUM!"};
      }
      double quotient = args[0] / step;
      // Suppress division noise at integer multiples of a decimal step.
      const double nearest = std::round(quotient);
      if (nearest != 0 && std::abs(nearest - quotient) <=
          std::numeric_limits<double>::epsilon() * std::abs(quotient)) quotient = nearest;
      const bool down = (cmd.operation == Aggregate::kFloorMath) != (args[0] < 0 && args[2] != 0);
      const double multiple = down ? std::floor(quotient) : std::ceil(quotient);
      const double result = multiple * step;
      return std::isfinite(result) ? FormulaResult{result} : FormulaResult{"#NUM!"};
    }
    if (IsRounding(cmd.operation) || cmd.operation == Aggregate::kMod) {
      if (cmd.arguments.empty() || cmd.arguments.size() > 2) return {};
      std::array<double, 2> numbers{};
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        auto* arg = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[i]);
        if (!arg) return {};
        auto result = self(self, current_sheet, **arg, depth + 1);
        if (!result || !result->Operand()) return result;
        auto number = OperandNumber(*result->Operand());
        if (!number) return FormulaResult{"#VALUE!"};
        numbers[i] = *number;
      }
      if (cmd.operation == Aggregate::kMod) {
        if (numbers[1] == 0) return FormulaResult{"#DIV/0!"};
        double remainder = std::fmod(numbers[0], numbers[1]);
        if (remainder != 0 && std::signbit(remainder) != std::signbit(numbers[1])) remainder += numbers[1];
        return FormulaResult{remainder};
      }
      return RoundDecimal(numbers[0], numbers[1], cmd.operation);
    }
    if (array && (cmd.operation == Aggregate::kIfError || cmd.operation == Aggregate::kIfNa) && cmd.arguments.size() == 2 && cmd.MaySpill()) {
      DocumentEdits::LookupArray values, replacements;
      auto branch = [&](size_t index, DocumentEdits::LookupArray& output) -> Calculation {
        if (auto* literal = std::get_if<SheetCommand::ArrayArgument>(&cmd.arguments[index])) {
          output = {(*literal)->columns, (*literal)->cells};
          return output.values.front();
        }
        auto* expr = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[index]);
        return expr ? self(self, current_sheet, **expr, depth + 1, true, nullptr, &output) : Calculation{};
      };
      auto first = branch(0, values);
      if (!first) return {};
      auto is_error = [&](const FormulaResult& value) {
        const auto* error = std::get_if<std::string>(&value.value);
        return error && (cmd.operation == Aggregate::kIfError || *error == "#N/A");
      };
      if (values.values.empty() && !is_error(*first)) return first;
      if (values.values.empty()) return branch(1, *array);
      if (std::ranges::any_of(values.values, is_error)) {
        auto fallback = branch(1, replacements);
        if (!fallback) return {};
        const int rows = replacements.values.empty() ? 0 : int(replacements.values.size()) / replacements.columns;
        for (size_t i = 0; i < values.values.size(); ++i) {
          if (!is_error(values.values[i])) continue;
          if (!rows) values.values[i] = *fallback;
          else {
            const size_t row = rows == 1 ? 0 : i / values.columns;
            const size_t col = replacements.columns == 1 ? 0 : i % values.columns;
            values.values[i] = row < size_t(rows) && col < size_t(replacements.columns) ?
                replacements.values[row * replacements.columns + col] : FormulaResult{"#N/A"};
          }
        }
      }
      *array = std::move(values);
      return array->values.front();
    }
    if (cmd.operation == Aggregate::kIf || cmd.operation == Aggregate::kIfs || cmd.operation == Aggregate::kChoose || cmd.operation == Aggregate::kSwitch) {
      using Array = DocumentEdits::LookupArray;
      auto read = [&](size_t i, Array* output) -> Calculation {
        if (i == cmd.arguments.size()) return FormulaResult{false};
        if (auto* literal = std::get_if<SheetCommand::ArrayArgument>(&cmd.arguments[i])) {
          if (output) *output = {(*literal)->columns, (*literal)->cells};
          return (*literal)->cells.front();
        }
        auto* expr = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[i]);
        return expr ? self(self, current_sheet, **expr, depth + 1, false, nullptr, output,
                           nullptr, i ? link : nullptr) : Calculation{};
      };
      auto choice_index = [&](const FormulaResult& value) -> size_t {
        auto operand = value.Operand();
        const auto n = operand ? OperandNumber(*operand) : std::nullopt;
        return n && *n >= 1 && *n < cmd.arguments.size() ? static_cast<size_t>(*n) : 0;
      };
      Array indices;
      if (cmd.operation == Aggregate::kChoose) {
        auto index = read(0, array ? &indices : nullptr);
        if (!index) return {};
        if (indices.values.size() <= 1) {
          if (!index->Operand()) return index;
          size_t selected = choice_index(*index);
          if (!selected) return FormulaResult{"#VALUE!"};
          if (auto* expr = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[selected]))
            return self(self, current_sheet, **expr, depth + 1, blank_as_text, was_blank, array, reference_result, link);
          return read(selected, array);
        }
      }
      auto logical = [](FormulaResult value) -> FormulaResult {
        if (auto* text = std::get_if<std::u16string>(&value.value)) {
          if (base::EqualsCaseInsensitiveASCII(*text, u"TRUE")) return {true};
          if (base::EqualsCaseInsensitiveASCII(*text, u"FALSE")) return {false};
          return {"#VALUE!"};
        }
        if (auto* number = std::get_if<double>(&value.value)) return {*number != 0};
        return value;
      };
      if (cmd.operation != Aggregate::kIf) {
        const bool choose = cmd.operation == Aggregate::kSwitch;
        const size_t count = cmd.arguments.size();
        auto select = [&](auto get) -> Calculation {
          if (cmd.operation == Aggregate::kChoose) {
            auto key = get(0);
            if (!key || !key->Operand()) return key;
            size_t selected = choice_index(*key);
            return selected ? get(selected) : Calculation(FormulaResult{"#VALUE!"});
          }
          Calculation key;
          if (choose) {
            key = get(0);
            if (!key || !key->Operand()) return key;
          }
          size_t i = choose ? 1 : 0;
          for (; i + 1 < count; i += 2) {
            auto test = get(i);
            if (!test || !test->Operand()) return test;
            if (choose) {
              if (!CompareOperands(*key->Operand(), *test->Operand())) return get(i + 1);
            } else {
              auto flag = logical(*test);
              auto* yes = std::get_if<bool>(&flag.value);
              if (!yes) return flag;
              if (*yes) return get(i + 1);
            }
          }
          return choose && i < count ? get(i) : Calculation(FormulaResult{"#N/A"});
        };
        if (!array || !cmd.MaySpill()) return select([&](size_t i) { return read(i, nullptr); });
        std::vector<Array> inputs(count);
        int rows = 1, cols = 1;
        size_t elements = 0;
        for (size_t i = 0; i < count; ++i) {
          auto& input = inputs[i];
          if (!i && !indices.values.empty()) input = std::move(indices);
          else {
            auto value = read(i, &input);
            if (!value) return {};
            if (input.values.empty()) input.values.push_back(*value);
          }
          elements += input.values.size();
          if (elements > 4 * kMaxDocumentBlocks) return {};
          rows = std::max(rows, int(input.values.size()) / input.columns);
          cols = std::max(cols, input.columns);
        }
        if (int64_t(rows) * cols > int64_t(kMaxDocumentBlocks)) return {};
        Array output{cols, {}};
        for (int r = 0; r < rows; ++r) for (int c = 0; c < cols; ++c) {
          auto value = select([&](size_t i) -> Calculation {
            if (++visits > 4 * kMaxDocumentBlocks) return {};
            const auto& input = inputs[i];
            const int h = int(input.values.size()) / input.columns;
            const int y = h == 1 ? 0 : r, x = input.columns == 1 ? 0 : c;
            return x < input.columns && y < h ? input.values[y * input.columns + x] : FormulaResult{"#N/A"};
          });
          if (!value) return {};
          output.values.push_back(std::move(*value));
        }
        *array = std::move(output);
        return array->values.front();
      }
      Array conditions;
      auto first = read(0, array ? &conditions : nullptr);
      if (!first) return {};
      if (conditions.values.size() <= 1) {
        auto flag = logical(*first);
        auto* selected = std::get_if<bool>(&flag.value);
        return selected ? read(*selected ? 1 : 2, array) : Calculation(flag);
      }
      std::array<bool, 2> needed{};
      for (auto& condition : conditions.values) {
        condition = logical(std::move(condition));
        if (auto* flag = std::get_if<bool>(&condition.value)) needed[*flag] = true;
      }
      int width = conditions.columns, height = int(conditions.values.size()) / width;
      std::array<Array, 2> branches;
      for (bool flag : {false, true}) {
        if (!needed[flag]) continue;
        auto& branch = branches[flag];
        auto value = read(flag ? 1 : 2, &branch);
        if (!value) return {};
        if (branch.values.empty()) branch.values.push_back(std::move(*value));
        width = std::max(width, branch.columns);
        height = std::max(height, int(branch.values.size()) / branch.columns);
      }
      if (int64_t(width) * height > int64_t(kMaxDocumentBlocks)) return {};
      auto at = [](const Array& input, int r, int c) -> FormulaResult {
        int rows = int(input.values.size()) / input.columns;
        if (rows == 1) r = 0;
        if (input.columns == 1) c = 0;
        return r < rows && c < input.columns ? input.values[r * input.columns + c] : FormulaResult{"#N/A"};
      };
      Array output{width, {}};
      output.values.reserve(size_t(width) * height);
      for (int r = 0; r < height; ++r) for (int c = 0; c < width; ++c) {
        if (++visits > 4 * kMaxDocumentBlocks) return {};
        auto condition = at(conditions, r, c);
        auto* flag = std::get_if<bool>(&condition.value);
        output.values.push_back(flag ? at(branches[*flag], r, c) : std::move(condition));
      }
      *array = std::move(output);
      return array->values.front();
    }
    if (cmd.operation == Aggregate::kIfError || cmd.operation == Aggregate::kIfNa) {
      auto argument = [&](size_t i) -> Calculation {
        if (auto* literal = std::get_if<SheetCommand::ArrayArgument>(&cmd.arguments[i])) return (*literal)->cells.front();
        const auto* branch = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[i]);
        return branch ? self(self, current_sheet, **branch, depth + 1, true, nullptr, nullptr, nullptr, link) : Calculation{};
      };
      if (cmd.arguments.size() != 2) return {};
      auto first = argument(0);
      if (!first) return {};
      if (cmd.operation == Aggregate::kIfNa) {
        const auto* error = std::get_if<std::string>(&first->value);
        return error && *error == "#N/A" ? argument(1) : first;
      }
      return std::holds_alternative<std::string>(first->value) ? argument(1) : first;
    }
    const bool average_if = cmd.operation == Aggregate::kAverageIf;
    const bool average = average_if || cmd.operation == Aggregate::kAverageIfs;
    const bool count_blank = cmd.operation == Aggregate::kCountBlank;
    const bool extrema = cmd.operation == Aggregate::kMaxIfs || cmd.operation == Aggregate::kMinIfs;
    const bool multiple = extrema || cmd.operation == Aggregate::kAverageIfs || cmd.operation == Aggregate::kCountIfs || cmd.operation == Aggregate::kSumIfs;
    if (count_blank || average_if || multiple || cmd.operation == Aggregate::kCountIf || cmd.operation == Aggregate::kSumIf) {
      using Range = SheetCommand::RangeArgument;
      const bool count_only = count_blank || cmd.operation == Aggregate::kCountIf || cmd.operation == Aggregate::kCountIfs;
      const size_t first_pair = multiple && !count_only ? 1 : 0;
      const size_t end = count_blank ? 0 : multiple ? cmd.arguments.size() : 2;
      if (count_blank) {
        if (cmd.arguments.size() != 1) return {};
      } else if (cmd.arguments.size() < first_pair + 2 || (end - first_pair) % 2 ||
                 (!multiple && cmd.arguments.size() > (count_only ? 2u : 3u))) return {};
      auto* source = std::get_if<Range>(&cmd.arguments[first_pair]);
      auto* sums = first_pair ? std::get_if<Range>(&cmd.arguments.front()) :
                   !multiple && cmd.arguments.size() == 3 ? std::get_if<Range>(&cmd.arguments.back()) : source;
      auto supported = [&](const Range& ref) {
        if (!ref.cells.IsValid()) return false;
        if (ref.sheet >= worksheet_styles.size()) return external_sheets.contains(ref.sheet);
        for (const auto& a : worksheet_styles[ref.sheet].array_results)
          if (a.first.row <= ref.cells.last.row && ref.cells.first.row <= a.last.row &&
              a.first.column <= ref.cells.last.column && ref.cells.first.column <= a.last.column) return false;
        return true;
      };
      if (!source || !sums || !supported(*sums)) return {};
      int rows = sums->cells.last.row - sums->cells.first.row + 1;
      int columns = sums->cells.last.column - sums->cells.first.column + 1;
      std::vector<std::pair<Range, ExcelCriterion>> predicates;
      if (count_blank) predicates.emplace_back(*source, ExcelCriterion(FormulaResult{std::u16string()}));
      for (size_t i = first_pair; i < end; i += 2) {
        auto* ref = std::get_if<Range>(&cmd.arguments[i]);
        auto* expression = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[i + 1]);
        if (!ref || !expression || !supported(*ref)) return {};
        if (ref->cells.last.row - ref->cells.first.row + 1 != rows ||
            ref->cells.last.column - ref->cells.first.column + 1 != columns) return FormulaResult{"#VALUE!"};
        auto criterion = self(self, current_sheet, **expression, depth + 1);
        if (!criterion || std::holds_alternative<std::string>(criterion->value)) return criterion;
        predicates.emplace_back(*ref, ExcelCriterion(*criterion));
      }
      bool resolved = true;
      auto read = [&](size_t sheet, CellAddress address, const Block* cell) -> Calculation {
        if (pending && pending->sheet == sheet && pending->address == address) {
          if (pending->error) return FormulaResult{*pending->error};
          if (!pending->value) { resolved = false; return {}; }
          return std::visit([](const auto& item) -> Calculation {
            if constexpr (std::is_same_v<std::decay_t<decltype(item)>, std::monostate>) return {};
            else return FormulaResult{item};
          }, *pending->value);
        }
        if (!cell) return {};
        if (!cell->HasStoredFormula() && !EnteredFormula(*cell)) return ScalarValue(*cell, {});
        SheetCommand ref{Aggregate::kArithmetic, {}, {}, {}};
        ref.arguments.emplace_back(SheetCommand::RangeArgument{sheet, {address, address}});
        auto result = self(self, sheet, ref, depth + 1);
        if (!result) resolved = false;
        return result;
      };
      // For sums, an absent amount contributes zero. Counts can use any
      // condition that excludes blanks as their sparse iteration range.
      // If all conditions accept blanks, start with the whole rectangle and
      // subtract failures at the union of occupied offsets.
      const Range* driver = count_only ? nullptr : sums;
      if (count_only) {
        for (const auto& [ref, predicate] : predicates)
          if (!predicate.Matches({})) { driver = &ref; break; }
      }
      size_t amount_count = 0;
      double total = driver ? 0 : int64_t{rows} * columns;
      std::set<CellAddress> seen_offsets;
      Calculation error;
      auto scan = [&](const Range& range) {
        auto visit = [&](CellAddress pos, const Block* cell) {
          const CellAddress offset{pos.row - range.cells.first.row, pos.column - range.cells.first.column};
          if (!driver && predicates.size() > 1 && !seen_offsets.insert(offset).second) return true;
          auto at = [&](const Range& ref) -> Calculation {
            CellAddress address{ref.cells.first.row + offset.row, ref.cells.first.column + offset.column};
            if (ref.sheet == range.sheet && address == pos) return read(ref.sheet, pos, cell);
            if (pending && pending->sheet == ref.sheet && pending->address == address) return read(ref.sheet, address, nullptr);
            Calculation input;
            if (!VisitSheetCells(ref.sheet, {address, address}, [&](const Block& item) {
                  input = read(ref.sheet, address, &item);
                  return resolved;
                }, &visits)) resolved = false;
            return input;
          };
          for (const auto& [ref, predicate] : predicates) {
            auto input = at(ref);
            if (!resolved) return false;
            if (average_if && input && std::holds_alternative<bool>(input->value)) return true;
            if (multiple && average && !input && predicate.numeric()) input = FormulaResult{0.0};
            if (!predicate.Matches(input)) {
              if (!driver) --total;
              return true;
            }
          }
          if (count_only) {
            if (driver) ++total;
          } else {
            auto amount = at(*sums);
            if (amount && std::holds_alternative<std::string>(amount->value)) { error = amount; return false; }
            if (amount) {
              if (auto number = amount->Number()) {
                if (!extrema) total += *number;
                else if (!amount_count) total = *number;
                else if (cmd.operation == Aggregate::kMaxIfs) total = std::max(total, *number);
                else total = std::min(total, *number);
                ++amount_count;
              } else if (!extrema && multiple && std::holds_alternative<bool>(amount->value)) {
                total += std::get<bool>(amount->value);
                ++amount_count;
              }
            }
          }
          return resolved;
        };
        bool saw_pending = false;
        if (!VisitSheetCells(range.sheet, range.cells, [&](const Block& cell) {
              CellAddress pos{cell.row, cell.column};
              saw_pending |= pending && pending->sheet == range.sheet && pending->address == pos;
              return visit(pos, &cell);
            }, &visits)) return false;
        return saw_pending || !pending || pending->sheet != range.sheet || !range.cells.Contains(pending->address) ||
               visit(pending->address, nullptr);
      };
      if (driver) {
        if (!scan(*driver)) return error;
      } else {
        for (const auto& condition : predicates)
          if (!scan(condition.first)) return error;
      }
      if (average) {
        if (!amount_count) return FormulaResult{"#DIV/0!"};
        total /= amount_count;
      }
      return std::isfinite(total) ? FormulaResult{total} : FormulaResult{"#NUM!"};
    }
    Aggregate operation = cmd.operation;
    int subtotal = 0;
    const bool aggregate = operation == Aggregate::kAggregate;
    bool omit_hidden = false, omit_errors = false, omit_nested = false;
    size_t rank = 0;
    double probability = 0;
    bool has_parameter = false;
    std::vector<double> ordered;
    if (aggregate || operation == Aggregate::kSubtotal) {
      if (cmd.arguments.size() < (aggregate ? 3u : 2u)) return {};
      auto result = scalar_argument(0);
      if (!result || std::holds_alternative<std::string>(result->value)) return result;
      auto operand = result->Operand();
      auto number = operand ? OperandNumber(*operand) : std::nullopt;
      if (!number || !std::isfinite(*number) || *number < 1 || *number >= 112) return FormulaResult{"#VALUE!"};
      subtotal = static_cast<int>(*number);
      if (aggregate) {
        // Reference-form aggregates 1..11 share the SUBTOTAL accumulators.
        if (subtotal > 19) return FormulaResult{"#VALUE!"};
        has_parameter = subtotal >= 14;
        if (has_parameter) {
          if (cmd.arguments.size() != 4) return FormulaResult{"#VALUE!"};
          const auto& argument = cmd.arguments.back();
          if (const auto* e = std::get_if<SheetCommand::ErrorLiteral>(&argument)) return FormulaResult{e->code};
          auto position = std::holds_alternative<SheetCommand::RangeArgument>(argument) ?
              intersect(std::get<SheetCommand::RangeArgument>(argument)) : scalar_argument(3);
          if (!position || !position->Operand()) return position;
          auto k = OperandNumber(*position->Operand());
          if (!k) return FormulaResult{"#VALUE!"};
          if (!std::isfinite(*k)) return FormulaResult{"#NUM!"};
          if (subtotal <= 15) {
            if (*k < 1 || *k > kMaxDocumentBlocks + 1.) return FormulaResult{"#NUM!"};
            rank = static_cast<size_t>(*k);
          } else {
            probability = subtotal == 17 || subtotal == 19 ? std::trunc(*k) / 4 : *k;
            if (probability < 0 || probability > 1) return FormulaResult{"#NUM!"};
          }
        }
        if (subtotal < 13 && !std::ranges::all_of(base::span(cmd.arguments).subspan(2u), [](const auto& arg) {
              return std::holds_alternative<SheetCommand::RangeArgument>(arg);
            })) return {};
        auto option = scalar_argument(1);
        if (!option || !option->Operand()) return option;
        auto n = OperandNumber(*option->Operand());
        if (!n || !std::isfinite(*n) || *n < 0 || *n >= 8) return FormulaResult{"#VALUE!"};
        const int flags = static_cast<int>(*n);
        omit_hidden = flags & 1;
        omit_errors = flags & 2;
        omit_nested = flags < 4;
      } else {
        omit_nested = true;
        omit_hidden = subtotal > 100;
        if (omit_hidden) subtotal -= 100;
      }
      if (subtotal < 1 || (!aggregate && subtotal > 11)) return FormulaResult{"#VALUE!"};
      constexpr std::array functions = {Aggregate::kAverage, Aggregate::kCount, Aggregate::kCountA,
          Aggregate::kMax, Aggregate::kMin, Aggregate::kSubtotal, Aggregate::kSubtotal,
          Aggregate::kSubtotal, Aggregate::kSum, Aggregate::kSubtotal, Aggregate::kSubtotal};
      operation = subtotal > 11 ? Aggregate::kAggregate : functions[subtotal - 1];
    }
    const bool quartile = operation == Aggregate::kQuartileInc || operation == Aggregate::kQuartileExc;
    const bool percentile = quartile || operation == Aggregate::kPercentileInc || operation == Aggregate::kPercentileExc;
    if (percentile || operation == Aggregate::kLarge || operation == Aggregate::kSmall) {
      if (cmd.arguments.size() != 2) return FormulaResult{"#VALUE!"};
      const auto* ref = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments.back());
      auto position = ref ? intersect(*ref) : scalar_argument(1);
      if (!position || !position->Operand()) return position;
      auto k = OperandNumber(*position->Operand());
      if (!k) return FormulaResult{"#VALUE!"};
      if (percentile) {
        probability = quartile ? std::trunc(*k) / 4 : *k;
        if (!std::isfinite(probability) || probability < 0 || probability > 1) return FormulaResult{"#NUM!"};
      } else {
        if (!std::isfinite(*k) || *k < 1 || *k >= kMaxDocumentBlocks + 1.) return FormulaResult{"#NUM!"};
        rank = static_cast<size_t>(*k);
      }
      has_parameter = true;
    }
    double mean = 0, squared_deviations = 0;
    double value = 0;
    size_t count = 0;
    std::vector<SheetOperand> operands;
    const bool logical = operation == Aggregate::kAnd || operation == Aggregate::kOr || operation == Aggregate::kNot;
    auto add = [&](double n) {
      switch (operation) {
        case Aggregate::kAnd: value = (!count || value != 0) && n != 0; break;
        case Aggregate::kOr: value = value != 0 || n != 0; break;
        case Aggregate::kNot: value = n == 0; break;
        case Aggregate::kMin: if (!count || n < value) value = n; break;
        case Aggregate::kMax: if (!count || n > value) value = n; break;
        case Aggregate::kProduct: value = count ? value * n : n; break;
        case Aggregate::kSum:
        case Aggregate::kAverage: value += n; break;
        case Aggregate::kArithmetic: operands.push_back(n); break;
        case Aggregate::kQuartileInc:
        case Aggregate::kQuartileExc:
        case Aggregate::kPercentileInc:
        case Aggregate::kPercentileExc:
        case Aggregate::kLarge:
        case Aggregate::kSmall:
        case Aggregate::kMedian:
        case Aggregate::kAggregate: ordered.push_back(n); break;
        case Aggregate::kStdevS:
        case Aggregate::kStdevP:
        case Aggregate::kVarS:
        case Aggregate::kVarP:
        case Aggregate::kSubtotal:
          if (subtotal == 6) value = count ? value * n : n;
          else {
            const double delta = n - mean;
            mean += delta / (count + 1);
            squared_deviations += delta * (n - mean);
          }
          break;
        case Aggregate::kMmult:
        case Aggregate::kSumProduct:
        case Aggregate::kDatabaseSum:
        case Aggregate::kDatabaseGet:
        case Aggregate::kDatabaseCountA:
        case Aggregate::kDatabaseAverage:
        case Aggregate::kDatabaseCount:
        case Aggregate::kExact:
        case Aggregate::kUpper:
        case Aggregate::kLower:
        case Aggregate::kDateValue:
        case Aggregate::kTimeValue:
        case Aggregate::kTextValue:
        case Aggregate::kNumberValue:
        case Aggregate::kLen:
        case Aggregate::kLookup:
        case Aggregate::kXLookup:
        case Aggregate::kIndex:
        case Aggregate::kXMatch:
        case Aggregate::kMatch:
        case Aggregate::kToRow:
        case Aggregate::kToCol:
        case Aggregate::kExpand:
        case Aggregate::kWrapRows:
        case Aggregate::kWrapCols:
        case Aggregate::kTextBefore:
        case Aggregate::kTextAfter:
        case Aggregate::kChooseRows:
        case Aggregate::kChooseCols:
        case Aggregate::kTranspose:
        case Aggregate::kGetPivotData:
        case Aggregate::kTake:
        case Aggregate::kDrop:
        case Aggregate::kRows:
        case Aggregate::kColumns:
        case Aggregate::kHStack:
        case Aggregate::kVStack:
        case Aggregate::kTextSplit:
        case Aggregate::kRandArray:
        case Aggregate::kSequence:
        case Aggregate::kSortBy:
        case Aggregate::kSort:
        case Aggregate::kUnique:
        case Aggregate::kFilter:
        case Aggregate::kHLookup:
        case Aggregate::kVLookup:
        case Aggregate::kColumn:
        case Aggregate::kRow:
        case Aggregate::kIndexAreas:
        case Aggregate::kRange:
        case Aggregate::kOffset:
        case Aggregate::kIndirect:
        case Aggregate::kNow:
        case Aggregate::kToday:
        case Aggregate::kWeekday:
        case Aggregate::kWeekNum:
        case Aggregate::kIsoWeekNum:
        case Aggregate::kSubstitute:
        case Aggregate::kDay:
        case Aggregate::kWorkday:
        case Aggregate::kNetworkdays:
        case Aggregate::kWorkdayIntl:
        case Aggregate::kNetworkdaysIntl:
        case Aggregate::kEDate:
        case Aggregate::kDateDif:
        case Aggregate::kSheet:
        case Aggregate::kSheets:
        case Aggregate::kCorrel:
        case Aggregate::kDays:
        case Aggregate::kCeilingMath:
        case Aggregate::kMRound:
        case Aggregate::kPower:
        case Aggregate::kIsOdd:
        case Aggregate::kIsEven:
        case Aggregate::kSqrt:
        case Aggregate::kFloorMath:
        case Aggregate::kDays360:
        case Aggregate::kYearFrac:
        case Aggregate::kEoMonth:
        case Aggregate::kTime:
        case Aggregate::kHour:
        case Aggregate::kMinute:
        case Aggregate::kSecond:
        case Aggregate::kDate:
        case Aggregate::kMonth:
        case Aggregate::kYear:
        case Aggregate::kLeft:
        case Aggregate::kRight:
        case Aggregate::kMid:
        case Aggregate::kReplace:
        case Aggregate::kRegexReplace:
        case Aggregate::kRegexExtract:
        case Aggregate::kSingle:
        case Aggregate::kRegexTest:
        case Aggregate::kSearch:
        case Aggregate::kFind:
        case Aggregate::kHyperlink:
        case Aggregate::kTrim:
        case Aggregate::kPhonetic:
        case Aggregate::kFrequency:
        case Aggregate::kIsFormula:
        case Aggregate::kRankEq:
        case Aggregate::kRankAvg:
        case Aggregate::kPercentRankInc:
        case Aggregate::kPercentRankExc:
        case Aggregate::kFormulaText:
        case Aggregate::kIsBlank:
        case Aggregate::kIsNumber:
        case Aggregate::kIsRef:
        case Aggregate::kIsLogical:
        case Aggregate::kIsNonText:
        case Aggregate::kIsText:
        case Aggregate::kIsErr:
        case Aggregate::kErrorType:
        case Aggregate::kIsError:
        case Aggregate::kIsNa:
        case Aggregate::kCountA:
        case Aggregate::kCount:
        case Aggregate::kIfs:
        case Aggregate::kChoose:
        case Aggregate::kSwitch:
        case Aggregate::kIf:
        case Aggregate::kCountIf:
        case Aggregate::kCountBlank:
        case Aggregate::kAverageIf:
        case Aggregate::kMaxIfs:
        case Aggregate::kMinIfs:
        case Aggregate::kAverageIfs:
        case Aggregate::kCountIfs:
        case Aggregate::kSumIfs:
        case Aggregate::kSumIf:
        case Aggregate::kPv:
        case Aggregate::kFv:
        case Aggregate::kRand:
        case Aggregate::kRandBetween:
        case Aggregate::kRate:
        case Aggregate::kNper:
        case Aggregate::kPmt:
        case Aggregate::kIpmt:
        case Aggregate::kPpmt:
        case Aggregate::kMod:
        case Aggregate::kText:
        case Aggregate::kConcat:
        case Aggregate::kTextJoin:
        case Aggregate::kLet:
        case Aggregate::kScan:
        case Aggregate::kReduce:
        case Aggregate::kMirr:
        case Aggregate::kMap:
        case Aggregate::kByCol:
        case Aggregate::kNpv:
        case Aggregate::kIrr:
        case Aggregate::kXnpv:
        case Aggregate::kXirr:
        case Aggregate::kByRow:
        case Aggregate::kLetVariable:
        case Aggregate::kAbs:
        case Aggregate::kSign:
        case Aggregate::kRoundUp:
        case Aggregate::kRoundDown:
        case Aggregate::kInt:
        case Aggregate::kTrunc:
        case Aggregate::kRound:
        case Aggregate::kIfNa:
        case Aggregate::kIfError:
        case Aggregate::kUnevaluated: break;
      }
      ++count;
    };
    auto add_logical_text = [&](std::u16string_view text) {
      if (base::EqualsCaseInsensitiveASCII(text, u"TRUE")) add(1);
      else if (base::EqualsCaseInsensitiveASCII(text, u"FALSE")) add(0);
      else return false;
      return true;
    };
    // A range feeds the same accumulator as scalar arguments. In particular
    // AVERAGE counts the numeric cells across all ranges, including repeats.
    Calculation error;
    auto consume_range = [&](size_t source, const CellRange& range) {
      const auto* styles = source < worksheet_styles.size() ? &worksheet_styles[source] : nullptr;
      if (!styles && !external_sheets.contains(source)) return false;
      if (styles) for (const auto& array : styles->array_results)
        if (array.first.row <= range.last.row && range.first.row <= array.last.row &&
            array.first.column <= range.last.column && range.first.column <= array.last.column) {
          if (!styles->cached_dynamic_ranges.contains(array.first) ||
              (!manual_calculation && (WorkbookRequestsCalculation() || styles->recalc_on_load || CellValueRevision()))) return false;
        }
      const bool includes_pending = pending && pending->sheet == source && range.Contains(pending->address);
      auto skip_row = [&](int row) {
        return subtotal && styles && ((!aggregate && styles->filtered_rows.contains(row)) ||
                                     (omit_hidden && (styles->filtered_rows.contains(row) || styles->RowHidden(row))));
      };
      if (includes_pending && !skip_row(pending->address.row)) {
        if (subtotal && (!aggregate || omit_hidden) && styles && styles->uncertain_filter_rows.contains(pending->address.row)) return false;
        if (pending->error) {
          if (!omit_errors && operation == Aggregate::kCountA) ++count;
          else if (!omit_errors && operation != Aggregate::kCount) { error = FormulaResult{*pending->error}; return false; }
        } else if (!pending->value) return false;
        else if (operation == Aggregate::kArithmetic) operands.push_back(*pending->value);
        else if (auto* number = std::get_if<double>(&*pending->value)) add(*number);
        else if (logical && std::holds_alternative<bool>(*pending->value)) add(std::get<bool>(*pending->value));
        else if (operation == Aggregate::kCountA && !std::holds_alternative<std::monostate>(*pending->value)) ++count;
      }
      return VisitSheetCells(source, range, [&](const Block& cell) {
        CellAddress address{cell.row, cell.column};
        if ((includes_pending && address == pending->address) || skip_row(cell.row)) return true;
        if (subtotal && (!aggregate || omit_hidden) && styles && styles->uncertain_filter_rows.contains(cell.row)) return false;
        auto scalar = [&] {
          if (logical && cell.IsBooleanValue()) {
            auto text = cell.CellValueText();
            add(text == u"1" || base::EqualsCaseInsensitiveASCII(text, u"true"));
          }
          if (operation != Aggregate::kArithmetic) return;
          auto text = cell.CellValueText();
          if (cell.IsBooleanValue()) operands.emplace_back(text == u"1" || base::EqualsCaseInsensitiveASCII(text, u"true"));
          else if (text.empty() && (cell.sheet_value == SheetValue::kBlank || cell.runs.front().cleared_cell ||
                   cell.runs.front().input_type == CellInputType::kBlank) &&
                   cell.runs.front().input_type != CellInputType::kText) operands.emplace_back();
          else operands.emplace_back(std::move(text));
        };
        Calculation operand;
        // Inspect the formula even when its value is cached if nested summaries are excluded.
        auto cached = results.cells.find({source, address});
        if (!omit_nested && operation != Aggregate::kCountA && cached != results.cells.end() && cached->second) {
          operand = cached->second;
        } else {
          auto nested = CellCommand(cell);
          if (omit_nested && nested && (ContainsFunction(*nested, Aggregate::kSubtotal) ||
              (aggregate && ContainsFunction(*nested, Aggregate::kAggregate)))) return true;
          if (operation == Aggregate::kCountA && !omit_errors) {
            if (nested || cell.HasStoredFormula() || ScalarValue(cell, {})) ++count;
            return true;
          }
          const bool other_sheet = results.only_sheet && *results.only_sheet != source;
          const auto* held = nested && (!force || other_sheet) ? HeldResult(cell, *nested) : nullptr;
          if (held) operand = *held;
          else if (other_sheet && (nested || cell.HasStoredFormula())) operand = OriginalResult(cell);
          else if (results.use_clean_caches && cell.HasStoredFormula() && !FormulaNeedsCalculation(cell)) {
            auto baseline = opened_formula_results_.find(cell.source_index);
            operand = baseline == opened_formula_results_.end() ? OriginalResult(cell) : baseline->second;
          }
          else if (nested && nested->operation != Aggregate::kUnevaluated && (force || !CurrentFormulaCache(cell))) {
            auto [it, inserted] = results.cells.try_emplace({source, address});
            if (!inserted && !it->second && iterative_calculation) circular = it->first;
            if (inserted && depth >= 32) {
              // Resume this dependency with a fresh expression stack. Retrying
              // its caller reuses the cells already computed in this pass.
              deferred.emplace(Frame{{source, address}, std::move(*nested)});
            } else if (inserted) {
              base::AutoReset<CellAddress> origin(&random_origin, address);
              base::AutoReset<uint64_t> draw(&random_draw, 0);
              it->second = self(self, source, *nested, depth + 1);
            }
            operand = it->second;
            if (!operand) {
              // A depth or visit limit in this call must not poison later reads.
              if (inserted) results.cells.erase(it);
              return false;
            }
          } else if (cell.HasStoredFormula()) {
            // A saved value for an unevaluable formula was calculated with the
            // original input. It cannot stand in for a simulated result.
            if (results.simulating_table) return false;
            if ((!CurrentFormulaCache(cell) || (force && CellValueRevision() != 0)) &&
                (!styles || std::ranges::none_of(styles->data_tables, [&](const auto& entry) {
                  return entry.second.results.Contains(address);
                }))) return false;
            operand = OriginalResult(cell);
            if (!operand) return false;
            if (cell.sheet_formula && !full_precision) {
              if (auto number = operand->Number()) operand = FormulaResult{DisplayPrecision(cell.cell_style, *number)};
            }
          } else if (nested) {
            return false;
          } else if (!cell.runs.front().input_type && cell.sheet_value == SheetValue::kError) {
            operand = FormulaResult{base::UTF16ToUTF8(cell.CellValueText())};
          } else {
            if (!cell.runs.front().input_type && cell.sheet_value == SheetValue::kOther && !cell.IsBooleanValue()) return false;
            if (auto n = CellNumber(cell)) add(*n);
            else if (operation == Aggregate::kCountA && ScalarValue(cell, {})) ++count;
            else scalar();
            return !error;
          }
        }
        if (!operand) return false;
        if (auto n = operand->Number()) add(*n);
        else if (auto scalar_value = operand->Operand()) {
          if (operation == Aggregate::kCountA) ++count;
          else if (operation == Aggregate::kArithmetic) operands.push_back(std::move(*scalar_value));
          else if (logical && std::holds_alternative<bool>(*scalar_value)) add(std::get<bool>(*scalar_value));
        } else if (!omit_errors && operation != Aggregate::kCount) { error = operand; return false; }
        return true;
      }, &visits);
    };
    if (cmd.arguments.empty()) {
      if (!consume_range(current_sheet, cmd.range)) return error;
    } else {
      for (const auto& arg : base::span(cmd.arguments).first(cmd.arguments.size() - size_t(has_parameter)).subspan(aggregate ? 2u : subtotal ? 1u : 0u)) {
        if (const auto* range = std::get_if<SheetCommand::RangeArgument>(&arg)) {
          auto area = range->cells;
          if (operation == Aggregate::kArithmetic && area.first != area.last) {
            auto selected = intersection_cell(area);
            if (!selected) return FormulaResult{"#VALUE!"};
            area = {*selected, *selected};
          }
          auto previous = operands.size();
          if (!consume_range(range->sheet, area)) return error;
          if (operation == Aggregate::kArithmetic && operands.size() == previous) operands.emplace_back();
        } else if (const auto* constant = std::get_if<SheetCommand::ArrayArgument>(&arg)) {
          for (const auto& entry : (*constant)->cells) {
            if (++visits > 4 * kMaxDocumentBlocks) return {};
            if (auto n = entry.Number()) add(*n);
            else if (!omit_errors && !entry.Operand()) return entry;
          }
        } else if (const auto* nested = std::get_if<SheetCommand::Subexpression>(&arg)) {
          if (depth >= 128) return {};
          if (((*nested)->operation == Aggregate::kIndirect || (*nested)->operation == Aggregate::kOffset || (*nested)->operation == Aggregate::kRange) && operation != Aggregate::kArithmetic) {
            auto ref = dynamic_reference(**nested, depth + 1);
            if (auto* failure = std::get_if<Calculation>(&ref)) {
              if (!*failure) return {};
              if (operation == Aggregate::kCountA) ++count;
              else if (operation != Aggregate::kCount) return *failure;
            } else {
              const auto& resolved = std::get<SheetCommand::RangeArgument>(ref);
              if (!consume_range(resolved.sheet, resolved.cells)) return error;
            }
            continue;
          }
          DocumentEdits::LookupArray nested_array;
          const bool scalar_reference = operation == Aggregate::kArithmetic && !array &&
              (IntersectsAtOrigin((*nested)->operation) || (*nested)->operation == Aggregate::kRegexExtract);
          std::optional<SheetCommand::RangeArgument> selected;
          auto result = self(self, current_sheet, **nested, depth + 1, false, nullptr,
                             scalar_reference ? nullptr : &nested_array,
                             operation != Aggregate::kArithmetic && (*nested)->operation == Aggregate::kChoose ? &selected : nullptr);
          if (selected) {
            if (!consume_range(selected->sheet, selected->cells)) return error;
            continue;
          }
          if (!result) return {};
          if (!nested_array.values.empty()) {
            if (operation == Aggregate::kArithmetic) {
              if (cmd.arguments.size() == 1 && array) {
                *array = std::move(nested_array);
                return result;
              }
              if (nested_array.values.size() > 1) return FormulaResult{"#VALUE!"};
            } else {
              for (const auto& entry : nested_array.values) {
                if (operation == Aggregate::kCountA) ++count;
                else if (auto number = entry.Number()) add(*number);
                else if (logical && std::holds_alternative<bool>(entry.value)) add(std::get<bool>(entry.value));
                else if (!omit_errors && !entry.Operand() && operation != Aggregate::kCount) return entry;
              }
              continue;
            }
          }
          if (operation == Aggregate::kCountA) ++count;
          else if (auto n = result->Number()) add(*n);
          else if (auto item = result->Operand()) {
            if (operation == Aggregate::kArithmetic) operands.push_back(std::move(*item));
            else if (logical && std::holds_alternative<std::u16string>(*item)) {
              if (!add_logical_text(std::get<std::u16string>(*item))) return FormulaResult{"#VALUE!"};
            } else if (auto coerced = OperandNumber(*item)) add(*coerced);
            else if (operation != Aggregate::kCount) return FormulaResult{"#VALUE!"};
          } else if (!omit_errors && operation != Aggregate::kCount) return result;
        } else if (const auto* number = std::get_if<double>(&arg)) {
          add(*number);
        } else if (const auto* op = std::get_if<SheetCommand::Operator>(&arg)) {
          auto code = ApplySheetOperator(*op, operands);
          if (!code.empty()) return FormulaResult{std::string(code)};
        } else if (const auto* flag = std::get_if<bool>(&arg)) {
          if (operation == Aggregate::kArithmetic) operands.emplace_back(*flag);
          else add(*flag ? 1 : 0);
        } else if (const auto* literal = std::get_if<SheetCommand::ErrorLiteral>(&arg)) {
          if (operation == Aggregate::kCountA) ++count;
          else if (!omit_errors && operation != Aggregate::kCount) return FormulaResult{literal->code};
        } else if (operation == Aggregate::kArithmetic) {
          operands.emplace_back(base::UTF8ToUTF16(std::get<std::string>(arg)));
        } else if (operation == Aggregate::kCountA) {
          ++count;
        } else if (logical) {
          if (!add_logical_text(base::UTF8ToUTF16(std::get<std::string>(arg)))) return FormulaResult{"#VALUE!"};
        } else {
          auto number_text = ParseSheetNumber(base::TrimWhitespaceASCII(std::get<std::string>(arg), base::TRIM_ALL));
          if (number_text) add(*number_text);
          else if (operation != Aggregate::kCount) return FormulaResult{"#VALUE!"};
        }
      }
    }
    if (operation == Aggregate::kArithmetic) {
      if (operands.size() != 1) return {};
      if (was_blank) *was_blank = std::holds_alternative<std::monostate>(operands.back());
      if (blank_as_text && std::holds_alternative<std::monostate>(operands.back())) return FormulaResult{std::u16string()};
      if (auto* text = std::get_if<std::u16string>(&operands.back())) return FormulaResult{std::move(*text)};
      if (auto* flag = std::get_if<bool>(&operands.back())) return FormulaResult{*flag};
      auto result = OperandNumber(operands.back());
      if (!result) return FormulaResult{"#VALUE!"};
      value = *result;
    }
    if (logical) return count ? FormulaResult{value != 0} : FormulaResult{"#VALUE!"};
    if (operation == Aggregate::kAggregate || operation == Aggregate::kMedian || rank || percentile) {
      if (subtotal == 13) {
        std::map<double, size_t> frequency;
        size_t highest = 0;
        for (double n : ordered) highest = std::max(highest, ++frequency[n]);
        if (highest < 2) return FormulaResult{"#N/A"};
        value = *std::ranges::find_if(ordered, [&](double n) { return frequency.at(n) == highest; });
      } else if (subtotal >= 16 || percentile) {
        if (ordered.empty()) return FormulaResult{"#NUM!"};
        const double last = ordered.size() - 1;
        const double index = subtotal >= 18 || operation == Aggregate::kPercentileExc || operation == Aggregate::kQuartileExc ? probability * (ordered.size() + 1) - 1 : probability * last;
        if (index < 0 || index > last) return FormulaResult{"#NUM!"};
        std::ranges::sort(ordered);
        const size_t low = static_cast<size_t>(index);
        value = std::lerp(ordered[low], ordered[static_cast<size_t>(std::ceil(index))], index - low);
      } else {
        if (ordered.empty() || rank > ordered.size()) return FormulaResult{"#NUM!"};
        const size_t index = rank ? (subtotal == 14 || operation == Aggregate::kLarge ? ordered.size() - rank : rank - 1) : ordered.size() / 2;
        auto middle = ordered.begin() + index;
        std::nth_element(ordered.begin(), middle, ordered.end());
        value = *middle;
        if (!rank && ordered.size() % 2 == 0)
          value = std::midpoint(value, *std::max_element(ordered.begin(), middle));
      }
    }
    const int variance = subtotal ? subtotal : VarianceFunction(operation);
    if (variance == 7 || variance == 8 || variance == 10 || variance == 11) {
      const bool sample = variance == 7 || variance == 10;
      if (count <= static_cast<size_t>(sample)) return FormulaResult{"#DIV/0!"};
      value = squared_deviations / (count - sample);
      if (variance == 7 || variance == 8) value = std::sqrt(value);
    }
    if (operation == Aggregate::kCount || operation == Aggregate::kCountA) value = static_cast<double>(count);
    if (!std::isfinite(value)) return FormulaResult{"#NUM!"};
    if (operation == Aggregate::kAverage && !count) return FormulaResult{"#DIV/0!"};
    if (operation == Aggregate::kAverage) value /= count;
    if (!full_precision && cmd.target) {
      const auto address = *cmd.target;
      const auto& styles = worksheet_styles[current_sheet];
      size_t style = styles.At(address);
      const auto index = CellPosition(current_sheet, address);
      if (index < blocks.size() && blocks[index].section == current_sheet && blocks[index].row == address.row &&
          blocks[index].column == address.column) style = blocks[index].cell_style;
      else if (auto it = styles.scalars->find(address); it != styles.scalars->end()) style = it->second.style;
      value = DisplayPrecision(style, value);
    }
    return FormulaResult{value};
  };
  std::vector<Frame> stack;
  std::set<Dependency> active;
  for (;;) {
    random_origin = stack.empty() ? command.target.value_or(command.reference_origin) : stack.back().cell.second;
    random_draw = 0;
    auto value = stack.empty() ? evaluate(evaluate, section, command, 0, false, nullptr, spill, reference, hyperlink) :
        evaluate(evaluate, stack.back().cell.first, stack.back().formula, 0);
    if (circular) {
      const auto pivot = *circular;
      circular.reset();
      if (!CalculateCircularGroup(pivot, results, visits, force, pending)) return {};
      if (command.target) {
        auto found = results.cells.find({section, *command.target});
        if (found != results.cells.end() && found->second) return found->second;
      }
      while (!stack.empty()) {
        auto done = results.cells.find(stack.back().cell);
        if (done == results.cells.end() || !done->second) break;
        active.erase(stack.back().cell);
        stack.pop_back();
      }
      continue;
    }
    if (deferred) {
      if (!active.insert(deferred->cell).second || active.size() > kMaxDocumentBlocks) return {};
      stack.push_back(std::move(*deferred));
      deferred.reset();
    } else {
      if (!value || stack.empty()) return value;
      results.cells.insert_or_assign(stack.back().cell, std::move(value));
      active.erase(stack.back().cell);
      stack.pop_back();
    }
  }
}

// Only build the reachable dependency graph after evaluation encounters a circular read.
bool OfficeDocument::CalculateCircularGroup(FormulaCell pivot, FormulaResults& results, size_t& visits,
                                           bool force, const PendingCell* pending) const {
  if (results.iteration_depth >= 32 || results.required_spill) return false;
  std::map<FormulaCell, std::set<FormulaCell>> users;
  std::map<FormulaCell, SheetCommand> formulas;
  std::vector<FormulaCell> queue{pivot};
  users.try_emplace(pivot);
  for (size_t i = 0; i < queue.size(); ++i) {
    const auto key = queue[i];
    const size_t pos = CellPosition(key.first, key.second);
    if (pos >= blocks.size()) return false;
    const auto& cell = blocks[pos];
    if (cell.section != key.first || cell.row != key.second.row || cell.column != key.second.column) return false;
    auto command = CellCommand(cell);
    if (!command || command->operation == Aggregate::kUnevaluated) continue;
    auto follow = [&](size_t sheet, CellRange range) {
      return VisitStoredSheetCells(sheet, range, [&](const Block& input) {
        if (!input.HasStoredFormula() && !EnteredFormula(input)) return true;
        const FormulaCell dep{sheet, {input.row, input.column}};
        auto [node, added] = users.try_emplace(dep);
        node->second.insert(key);
        if (added) queue.push_back(dep);
        return true;
      }, &visits);
    };
    if (command->arguments.empty() && !follow(key.first, command->range)) return false;
    if (AnyReference(*command, [&](const SheetCommand::RangeArgument& ref) {
          return !follow(ref.sheet, ref.cells);
        }, ReferenceUse::kValue)) return false;
    formulas.emplace(key, std::move(*command));
  }

  // Among the reachable formulas, those which can also reach the pivot form its cycle.
  if (users.at(pivot).empty()) return false;
  std::map<FormulaCell, FormulaResult> values;
  queue.assign(1, pivot);
  std::set<FormulaCell> group{pivot};
  for (size_t i = 0; i < queue.size(); ++i) {
    const auto key = queue[i];
    if (!formulas.contains(key)) return false;
    const auto& cell = blocks[CellPosition(key.first, key.second)];
    auto seed = OriginalResult(cell);
    auto held = held_calculations_.find({cell.source_index, formulas.at(key).Formula()});
    if (held != held_calculations_.end() && held->second.revision <= CellValueRevision()) seed = held->second.result;
    values.emplace(key, seed.value_or(FormulaResult{0.}));
    for (const auto& user : users.at(key))
      if (group.insert(user).second) queue.push_back(user);
  }

  FormulaResults pass;
  pass.iteration_depth = results.iteration_depth + 1;
  pass.pending_spills = results.pending_spills;
  for (unsigned n = 0; n < iteration_limit; ++n) {
    pass.cells.clear();
    pass.lookups.clear();
    pass.lookup_entries = 0;
    pass.cells.insert(values.begin(), values.end());
    bool stable = true;
    for (auto& [key, previous] : values) {
      if (++visits > 4 * kMaxDocumentBlocks) return false;
      auto next = EvaluateSheetFormula(key.first, formulas.at(key), pass, visits, force, pending);
      if (!next) {
        if (pass.required_spill) results.required_spill = pass.required_spill;
        return false;
      }
      auto before = previous.Number(), after = next->Number();
      stable &= previous == *next || (before && after && std::abs(*after - *before) < iteration_delta);
      pass.cells[key] = *next;
      previous = std::move(*next);
    }
    if (stable) break;
  }
  for (auto& [key, value] : values) results.cells.insert_or_assign(key, std::move(value));
  return true;
}

std::optional<double> CellValidation::TemporalValue(std::string_view text, bool date1904) const {
  if (type != Type::kDate && type != Type::kTime) return {};
  if (auto number = ParseSheetNumber(text)) return number;
  if (type == Type::kDate) return ExcelDateSerial(text, date1904);
  return ParseTimeOfDay(text);
}

bool OfficeDocument::AcceptsCellInput(const CellValidation& rule, const Block& cell, std::u16string_view text,
                                     std::optional<CellInputType> type) const {
  if (!rule.show_error) return true;
  if (!type && text.starts_with(u'\'')) {
    text.remove_prefix(1);
    type = CellInputType::kText;
  }
  std::u16string normalized;
  if (!type && BooleanCellInput(cell, text)) type = CellInputType::kBoolean;
  if (auto percent = !type ? EnteredPercentage(cell, text) : std::nullopt) {
    normalized = base::NumberToString16(DisplayPrecision(cell.cell_style, *percent));
    text = normalized;
    type = CellInputType::kNumber;
  }
  if (!type && text.contains(u'/') && ParseCellNumber(cell.cell_style, base::UTF16ToUTF8(text)))
    type = CellInputType::kNumber;
  double first = rule.first, second = rule.second;
  if (rule.type == CellValidation::Type::kCustom || !rule.lower_expression.empty() || !rule.upper_expression.empty()) {
    if (text.empty() && rule.allow_blank) return true;
    const CellAddress address{cell.row, cell.column};
    PendingCell pending{cell.section, address, SheetOperand{}};
    auto raw = base::UTF16ToUTF8(text);
    if (type == CellInputType::kBoolean) pending.value = raw == "1" || base::EqualsCaseInsensitiveASCII(raw, "true");
    else if (type == CellInputType::kText) pending.value = std::u16string(text);
    else if (!text.empty()) {
      auto input = cell.runs.front();
      input.input_type = type;
      if ((!type || type == CellInputType::kFormula) && text.starts_with(u'=') &&
          (type || NumericCellInput(cell, input) || cell.original_formula_value)) {
        pending.value.reset();
        if (auto formula = ParseSheetFormula(text, cell.section, address)) {
          auto result = Evaluate(cell.section, *formula);
          if (result) {
            pending.value = result->Operand();
            if (const auto* error = std::get_if<std::string>(&result->value)) pending.error = *error;
          }
        }
      } else if (auto n = ParseCellNumber(cell.cell_style, raw); n && NumericCellInput(cell, input)) {
        pending.value = DisplayPrecision(cell.cell_style, *n);
      } else pending.value = std::u16string(text);
    }
    FormulaResults results;
    size_t visits = 0;
    auto evaluate = [&](const std::string& expression) -> Calculation {
      auto shifted = RewriteFormula(expression, rule.ranges.front().first, address, FormulaUse::kDisplay);
      auto command = ParseCellArithmetic(std::string_view(shifted).substr(1), *this, cell.section, true, address);
      return command ? EvaluateSheetFormula(cell.section, *command, results, visits, true, &pending) : Calculation{};
    };
    if (rule.type == CellValidation::Type::kCustom) return FormulaIsTrue(evaluate(rule.custom_expression));
    if (auto serial = rule.TemporalValue(raw, date1904); serial && !type) pending.value = *serial;
    auto bound = [&](const std::string& expression, double& value) {
      if (expression.empty()) return true;
      auto result = evaluate(expression);
      if (!result || !result->Number()) return false;
      value = *result->Number();
      return true;
    };
    if (!bound(rule.lower_expression, first) || !bound(rule.upper_expression, second)) return false;
  }
  if (rule.first_ref || rule.second_ref) {
    if (text.empty()) return rule.allow_blank;
    const auto origin = rule.ranges.front().first;
    bool blank_bound = false;
    auto resolve = [&](const CellBoundReference& ref, double& value) {
      auto addr = ref.Resolve(origin, {cell.row, cell.column});
      if (!CellRange{addr, addr}.IsValid()) return false;
      if (addr == CellAddress{cell.row, cell.column}) {
        auto raw = base::UTF16ToUTF8(text);
        auto number = rule.TemporalValue(raw, date1904);
        if (!number && type != CellInputType::kText) number = ParseCellNumber(cell.cell_style, raw);
        if (!number && (!type || type == CellInputType::kFormula) && text.starts_with(u'='))
          if (auto cmd = ParseSheetFormula(text, cell.section, addr)) number = Summarize(cell.section, *cmd);
        if (!number) return false;
        value = *number;
        return true;
      }
      std::optional<double> n;
      bool empty = true;
      VisitSheetCells(cell.section, {addr, addr}, [&](const Block& input) {
        if (!input.HasStoredFormula() && input.Text().empty()) return true;
        empty = false;
        if (auto result = CalculatedValue(input)) n = result->Number();
        else if (!EnteredFormula(input) && (!input.HasStoredFormula() || CurrentFormulaCache(input)))
          n = CellNumber(input);
        return true;
      });
      if (empty) { blank_bound = true; value = 0; return true; }
      if (!n) return false;
      value = *n;
      return true;
    };
    if ((rule.first_ref && !resolve(*rule.first_ref, first)) ||
        (rule.second_ref && !resolve(*rule.second_ref, second))) return false;
    if (blank_bound && rule.allow_blank) return true;
  }
  if ((!type || type == CellInputType::kFormula) && text.starts_with(u'=')) {
    const int id = cell_styles[cell.cell_style].number_format;
    const auto fmt = number_formats.find(id);
    if (type == CellInputType::kFormula || cell.original_formula_value || (id != 49 && (fmt == number_formats.end() || fmt->second != "@")))
      if (auto command = ParseSheetFormula(text, cell.section, {cell.row, cell.column}))
        if (auto number = Summarize(cell.section, *command))
          return rule.Accepts(base::NumberToString16(*number), *this, {cell.row, cell.column}, number, first, second);
  }
  const auto input = base::UTF16ToUTF8(text);
  auto date = rule.TemporalValue(input, date1904);
  if (!date && cell.sheet_value == SheetValue::kDate && rule.type != CellValidation::Type::kTime)
    date = ExcelDateSerial(input, date1904);
  auto run = cell.runs.front();
  run.input_type = type;
  if (!date && NumericCellInput(cell, run)) date = ParseCellNumber(cell.cell_style, input);
  return rule.Accepts(text, *this, {cell.row, cell.column}, date, first, second);
}

bool CompareCellNumber(std::string_view comparison, long double n, double first, double second, bool fallback) {
  if (comparison == "between") return n >= first && n <= second;
  if (comparison == "notBetween") return n < first || n > second;
  if (comparison == "equal") return n == first;
  if (comparison == "notEqual") return n != first;
  if (comparison == "greaterThan") return n > first;
  if (comparison == "lessThan") return n < first;
  if (comparison == "greaterThanOrEqual") return n >= first;
  if (comparison == "lessThanOrEqual") return n <= first;
  return fallback;
}

void ConditionalCellRule::SetMatchText(std::u16string text) {
  match_text = base::i18n::FoldCase(text);
  if ((comparison == "containsText" || comparison == "notContainsText") &&
      match_text->find_first_of(u"*?~") != std::u16string::npos)
    search_pattern = ExcelWildcard(*match_text);
}

Calculation OfficeDocument::ScalarValue(const Block& cell, const Calculation& calculated) const {
  if (calculated) return calculated;
  if (cell.HasStoredFormula()) return CurrentFormulaCache(cell) ? OriginalResult(cell) : Calculation{};
  if (cell.runs.empty() || EnteredFormula(cell)) return {};
  if (auto n = CellNumber(cell)) return FormulaResult{*n};
  auto text = cell.CellValueText();
  if (cell.IsBooleanValue()) return FormulaResult{text == u"1" || base::EqualsCaseInsensitiveASCII(text, u"true")};
  if (!cell.runs.front().input_type && cell.sheet_value == SheetValue::kError)
    return FormulaResult{base::UTF16ToUTF8(text)};
  if (text.empty() && (cell.sheet_value == SheetValue::kBlank || cell.runs.front().cleared_cell ||
                       cell.runs.front().input_type == CellInputType::kBlank)) return {};
  return FormulaResult{std::move(text)};
}

DifferentialStyle WorksheetStyles::TableStyleAt(CellAddress cell, CellEdges* edges) const {
  DifferentialStyle result;
  using T = SheetTableStyle;
  for (const auto& table : tables) {
    const auto& range = table.range;
    if (!range.Contains(cell)) continue;
    auto overlay_edges = [&](const std::array<CellBorder, 6>& border, CellRange region) {
      if (!edges) return;
      const std::array<size_t, 4> side{
          cell.column == region.first.column ? 0u : 5u, cell.column == region.last.column ? 1u : 5u,
          cell.row == region.first.row ? 2u : 4u, cell.row == region.last.row ? 3u : 4u};
      for (size_t i = 0; i < side.size(); ++i)
        if (border[side[i]].kind != CellBorder::kAbsent) (*edges)[i] = border[side[i]];
    };
    auto overlay = [&](const T::Element& element, CellRange region) {
      const auto& style = element.style;
      if (style.number_format) result.number_format = style.number_format;
      if (!style.horizontal.empty()) result.horizontal = style.horizontal;
      if (!style.vertical.empty()) result.vertical = style.vertical;
      if (style.justify_last_line) result.justify_last_line = style.justify_last_line;
      if (style.wrap) result.wrap = style.wrap;
      if (style.strike) result.strike = style.strike;
      if (style.underline) result.underline = style.underline;
      if (style.font_size) result.font_size = style.font_size;
      if (!style.font_family.empty()) result.font_family = style.font_family;
      if (style.fill) { result.fill = style.fill; result.brush = style.brush; }
      if (style.foreground) result.foreground = style.foreground;
      if (style.bold) result.bold = style.bold;
      if (style.italic) result.italic = style.italic;
      if (style.diagonal) result.diagonal = style.diagonal;
      overlay_edges(element.edges, region);
    };
    auto apply = [&](T::Area area, CellRange region) { overlay(table.elements[area], region); };
    apply(T::kWhole, range);
    CellRange body = range;
    body.first.row += table.pivot ? table.pivot->header_rows : table.header;
    body.last.row -= table.pivot ? table.pivot->total_rows : table.total;
    if (table.pivot) {
      body.first.column += table.pivot->label_columns;
      body.last.column -= table.pivot->total_columns;
    }
    auto stripe = [&](bool row, T::Area first, T::Area second) {
      int start = row ? body.first.row : body.first.column;
      int pos = row ? cell.row : cell.column;
      int first_size = table.elements[first].size, period = first_size + table.elements[second].size;
      int offset = (pos - start) % period;
      bool leading = offset < first_size;
      int begin = pos - offset + (leading ? 0 : first_size);
      int end = begin + table.elements[leading ? first : second].size - 1;
      CellRange band = body;
      if (row) { band.first.row = begin; band.last.row = std::min(body.last.row, end); }
      else { band.first.column = begin; band.last.column = std::min(body.last.column, end); }
      apply(leading ? first : second, band);
    };
    if (body.Contains(cell)) {
      if (table.columns) stripe(false, T::kColumn1, T::kColumn2);
      if (table.rows) stripe(true, T::kRow1, T::kRow2);
    }
    if (table.pivot) {
      CellRange region = range;
      if (table.first && cell.column < body.first.column) {
        region.last.column = body.first.column - 1;
        apply(T::kFirstColumn, region);
      }
      if (table.last && cell.column > body.last.column) {
        region = range;
        region.first.column = body.last.column + 1;
        apply(T::kLastColumn, region);
      }
      if (table.header && cell.row < body.first.row) {
        region = range;
        region.last.row = body.first.row - 1;
        apply(T::kHeader, region);
        if (table.first && cell.column < body.first.column) {
          region.last.column = body.first.column - 1;
          apply(T::kFirstHeader, region);
        }
      }
      if (cell.row > body.last.row) {
        region = range;
        region.first.row = body.last.row + 1;
        apply(T::kTotal, region);
      }
      break;
    }
    bool first = cell.column == range.first.column, last = cell.column == range.last.column;
    if ((table.last && last) || (table.first && first)) {
      CellRange column{{range.first.row, cell.column}, {range.last.row, cell.column}};
      if (table.last && last) apply(T::kLastColumn, column);
      if (table.first && first) apply(T::kFirstColumn, column);
    }
    bool header = table.header && cell.row == range.first.row;
    if (header || (table.total && cell.row == range.last.row)) {
      apply(header ? T::kHeader : T::kTotal, {{cell.row, range.first.column}, {cell.row, range.last.column}});
      if (first) apply(header ? T::kFirstHeader : T::kFirstTotal, {cell, cell});
      if (last) apply(header ? T::kLastHeader : T::kLastTotal, {cell, cell});
    }
    auto region = header ? T::kHeaderRegion : table.total && cell.row == range.last.row ? T::kTotalRegion : T::kDataRegion;
    auto bounds = region == T::kDataRegion ? body : CellRange{{cell.row, range.first.column}, {cell.row, range.last.column}};
    if (region == T::kDataRegion) {
      auto named = table.data_styles.find(cell.column);
      if (named == table.data_styles.end()) named = table.data_styles.find(-1);
      // Each data cell gets all four sides of its named XF. Leave the table's
      // banding and border intact where the XF provides no fill or edge.
      if (named != table.data_styles.end()) overlay(named->second, {cell, cell});
    }
    if (table.table_border) overlay_edges(*table.table_border, range);
    for (int column : {-1, cell.column}) {
      if (column >= 0) bounds.first.column = bounds.last.column = column;
      auto override = table.overrides.find({column, region});
      if (override != table.overrides.end()) overlay(override->second, bounds);
    }
    break;
  }
  return result;
}

DifferentialStyle OfficeDocument::ConditionalStyle(const Block& cell, const Calculation& calculated) const {
  DifferentialStyle style;
  const auto& sheet = worksheet_styles[cell.section];
  const auto& rules = sheet.conditions;
  if (rules.empty()) return style;
  CellAddress target{cell.row, cell.column};
  auto numeric = [&](const Block& input, const Calculation& result) -> std::optional<double> {
    if (result) return result->Number();
    if (input.runs.empty() || (input.HasStoredFormula() && !CurrentFormulaCache(input)) || EnteredFormula(input)) return {};
    return CellNumber(input);
  };
  auto matches = [&](size_t index, CellAddress origin) {
    const auto& rule = rules[index];
    auto evaluate = [&](const std::string& expression, int operand) -> Calculation {
      if (operand && rule.literal_thresholds[operand - 1]) return rule.literal_thresholds[operand - 1];
      // Relative references, ROW() and structured references depend on the target.
      ConditionalKey key{cell.section, index, target, operand};
      auto cached = conditional_expressions_.Get(key);
      if (cached != conditional_expressions_.end() && cached->second.revision == CellValueRevision() &&
          cached->second.generation == calculation_generation_) return cached->second.value;
      auto [entry, inserted] = conditional_syntax_.try_emplace({cell.section, index, operand});
      if (inserted) {
        CellRange origins{{1, 0}, {1048576, 16383}};
        auto display = RewriteFormula(expression, origin, origin, FormulaUse::kDisplay);
        ++conditional_parses;
        auto parsed = ParseExpression(std::string_view(display).substr(1), *this, cell.section, true, 0, origin,
                                      false, false, &origins, true);
        if (parsed && origins.Contains(origin)) entry->second.emplace(std::move(*parsed), origins);
      }
      std::optional<SheetCommand> command;
      if (entry->second && entry->second->origins.Contains(target)) {
        bool valid = true;
        command = BindFormula(entry->second->command, target, origin, valid);
        if (!valid) command.reset();
      }
      if (!command) {
        // A copied address can cross the worksheet boundary or change table scope.
        auto shifted = RewriteFormula(expression, origin, target, FormulaUse::kDisplay);
        ++conditional_parses;
        command = ParseCellArithmetic(std::string_view(shifted).substr(1), *this, cell.section, true, target);
      }
      if (command) ++conditional_evaluations;
      auto value = command ? EvaluateForDisplay(cell.section, *command) : Calculation{};
      conditional_expressions_.Put(key, ConditionalExpression{CellValueRevision(), calculation_generation_, value});
      return value;
    };
    if (rule.match_text) {
      const auto value = ScalarValue(cell, calculated);
      if (!value && (cell.HasStoredFormula() || EnteredFormula(cell))) return false;
      const auto operand = value ? value->Operand() : std::optional<SheetOperand>(std::monostate{});
      if (!operand) return rule.comparison == "notContainsText";
      const auto text = base::i18n::FoldCase(OperandText(*operand));
      if (rule.comparison == "beginsWith") return text.starts_with(*rule.match_text);
      if (rule.comparison == "endsWith") return text.ends_with(*rule.match_text);
      const bool contains = rule.search_pattern ? RE2::PartialMatch(base::UTF16ToUTF8(text), *rule.search_pattern) :
                                                  text.contains(*rule.match_text);
      return rule.comparison == "containsText" ? contains : !contains;
    }
    if (rule.contains_errors || rule.contains_blanks) {
      const auto value = ScalarValue(cell, calculated);
      if (!value && (cell.HasStoredFormula() || EnteredFormula(cell))) return false;
      const bool error = value && std::holds_alternative<std::string>(value->value);
      if (rule.contains_errors) return error == *rule.contains_errors;
      if (error) return false;
      const auto* text = value ? std::get_if<std::u16string>(&value->value) : nullptr;
      // Excel's blank formatting rule uses LEN(TRIM(cell)) = 0.
      return (!value || (text && text->find_first_not_of(u' ') == text->npos)) == *rule.contains_blanks;
    }
    if (!rule.time_period.empty()) {
      const auto value = numeric(cell, calculated);
      if (!value) return false;
      const auto [first, end] = DateInterval(rule.time_period, date1904);
      return *value >= first && *value < end;
    }
    if (!rule.expression.empty()) return FormulaIsTrue(evaluate(rule.expression, 0));
    auto first = evaluate(rule.first, 1);
    if (!first || !first->Operand()) return false;
    auto operand = calculated ? calculated->Operand() : std::optional<SheetOperand>{};
    if (!calculated) {
      if (cell.runs.empty()) operand = std::monostate{};
      else if (cell.HasStoredFormula()) {
        auto stored = CurrentFormulaCache(cell) ? OriginalResult(cell) : Calculation{};
        if (stored) operand = stored->Operand();
      } else if (!EnteredFormula(cell) && cell.sheet_value != SheetValue::kError) {
        if (auto n = CellNumber(cell)) operand = *n;
        else if (cell.IsBooleanValue()) operand = cell.CellValueText() == u"1" ||
            base::EqualsCaseInsensitiveASCII(cell.CellValueText(), u"true");
        else if (cell.sheet_value == SheetValue::kBlank && cell.CellValueText().empty()) operand = std::monostate{};
        else operand = cell.CellValueText();
      }
    }
    if (!operand) return false;
    int order = CompareOperands(*operand, *first->Operand());
    if (rule.second.empty()) return CompareCellNumber(rule.comparison, order, 0, 0, false);
    auto second = evaluate(rule.second, 2);
    if (!second || !second->Operand()) return false;
    bool between = order >= 0 && CompareOperands(*operand, *second->Operand()) <= 0;
    return rule.comparison == "between" ? between : !between;
  };
  auto apply_scale = [&](const ConditionalCellRule& rule, const std::vector<CellRange>& ranges, double value) {
    using Stop = ConditionalCellRule::ColorStop;
    auto& cache = rule.limits;
    if (!cache || cache->revision != CellValueRevision() || cache->generation != calculation_generation_) {
      cache.emplace(CellValueRevision(), calculation_generation_, std::vector<double>{});
      std::vector<double> samples;
      const bool percentile = std::ranges::any_of(rule.scale, [](const auto& s) { return s.type == Stop::kPercentile; });
      const bool sample_range = std::ranges::any_of(rule.scale, [](const auto& s) { return s.type != Stop::kNumber && s.type != Stop::kFormula; });
      double low = INFINITY, high = -INFINITY;
      for (size_t i = 0; sample_range && i < ranges.size(); ++i) {
        VisitSheetCells(cell.section, ranges[i], [&](const Block& input) {
          if (auto n = numeric(input, CalculatedValue(input))) {
            low = std::min(low, *n);
            high = std::max(high, *n);
            if (percentile && !std::ranges::any_of(base::span(ranges).first(i), [&](const CellRange& r) {
                  return r.Contains({input.row, input.column});
                })) samples.push_back(*n);
          }
          return true;
        });
      }
      if (!sample_range || low <= high) {
        std::ranges::sort(samples);
        for (const auto& stop : rule.scale) {
          double n = stop.value;
          if (stop.formula) {
            auto result = Evaluate(cell.section, *stop.formula);
            if (!result || !result->Number()) { cache->values.clear(); break; }
            n = *result->Number();
          }
          if (stop.type == Stop::kAutoMin) n = std::min(0., low);
          if (stop.type == Stop::kAutoMax) n = std::max(0., high);
          if (stop.type == Stop::kMin) n = low;
          if (stop.type == Stop::kMax) n = high;
          if (stop.type == Stop::kPercent) n = std::lerp(low, high, n / 100);
          if (stop.type == Stop::kPercentile) {
            double index = (samples.size() - 1) * (n / 100);
            n = std::lerp(samples[std::floor(index)], samples[std::ceil(index)], index - std::floor(index));
          }
          cache->values.push_back(n);
        }
      }
    }
    const auto& limits = cache->values;
    if (limits.empty()) return false;
    if (rule.icons) {
      // The lowest bucket is the fallback. Compare from the highest threshold.
      size_t level = limits.size() - 1;
      while (level && !(value > limits[level] || (rule.scale[level].inclusive && value == limits[level]))) --level;
      if (rule.reverse_icons) level = limits.size() - 1 - level;
      if (!style.icon) {
        const auto [family, id] = rule.custom_icons.empty() ? std::pair(*rule.icons, static_cast<int>(level)) : rule.custom_icons[level];
        style.icon = CellIcon{family, id, rule.show_value, sheet.right_to_left};
      }
      return true;
    }
    if (!std::ranges::is_sorted(limits)) return false;
    if (rule.data_bar) {
      const double low = limits.front(), high = limits.back();
      const double clamped = std::clamp(value, low, high);
      const double ratio = high == low ? 1 : std::isfinite(high - low) ? (clamped - low) / (high - low) :
          (clamped / 2 - low / 2) / (high / 2 - low / 2);
      if (style.bar) return true;
      auto& bar = style.bar.emplace(CellDataBar{rule.scale.front().rgb,
          std::lerp(rule.min_length / 100., rule.max_length / 100., ratio), rule.show_value, sheet.right_to_left});
      if (rule.extended_bar) {
        const auto& options = *rule.extended_bar;
        bar.rtl = options.rtl.value_or(bar.rtl);
        bar.gradient = options.gradient;
        bar.border = value < 0 ? options.negative_border : options.border;
        if (value < 0) bar.color = options.negative.value_or(bar.color);
        using Options = ConditionalCellRule::DataBarOptions;
        if (options.axis == Options::kMiddle || (low < 0 && options.axis == Options::kAutomatic)) {
          const double positive = std::max(0., high), negative = std::max(0., -low);
          const double scale = std::max(positive, negative);
          bar.axis = options.axis == Options::kMiddle ? .5 :
                     (negative / scale) / (negative / scale + positive / scale);
          if (options.axis == Options::kMiddle || (positive > 0 && negative > 0)) bar.axis_color = options.axis_color;
          const double side = value < 0 ? -bar.axis : 1 - bar.axis;
          const double limit = options.axis == Options::kMiddle ? scale : value < 0 ? negative : positive;
          const double magnitude = limit ? std::clamp(std::abs(value) / limit, 0., 1.) : 0;
          bar.fraction = value == 0 ? 0 : side * std::lerp(rule.min_length / 100., rule.max_length / 100., magnitude);
        }
      }
      return true;
    }
    if (style.fill) return true;
    if (value <= limits.front()) {
      style.fill = rule.scale.front().rgb;
      return true;
    }
    for (size_t i = 1; i < limits.size(); ++i) {
      if (value > limits[i]) continue;
      const double from = limits[i - 1], to = limits[i];
      const double t = std::isfinite(to - from) ? (value - from) / (to - from) :
                       (value / 2 - from / 2) / (to / 2 - from / 2);
      uint32_t rgb = 0;
      for (unsigned shift : {0u, 8u, 16u}) {
        double a = (rule.scale[i - 1].rgb >> shift) & 255, b = (rule.scale[i].rgb >> shift) & 255;
        rgb |= static_cast<uint32_t>(std::round(std::lerp(a, b, t))) << shift;
      }
      style.fill = rgb;
      return true;
    }
    style.fill = rule.scale.back().rgb;
    return true;
  };
  auto rank_matches = [&](const ConditionalCellRule& rule, const std::vector<CellRange>& ranges, double value) {
    using Statistic = ConditionalCellRule::Statistic;
    const bool ranked = rule.statistic == Statistic::kTop || rule.statistic == Statistic::kBottom;
    if (ranked && !rule.rank) return false;
    const bool descending = rule.statistic == Statistic::kTop || rule.statistic == Statistic::kAbove;
    auto& cache = rule.limits;
    if (!cache || cache->revision != CellValueRevision() || cache->generation != calculation_generation_) {
      cache.emplace(CellValueRevision(), calculation_generation_, std::vector<double>{});
      std::vector<double> samples;
      size_t count = 0;
      long double mean = 0, squared_differences = 0;
      for (size_t i = 0; i < ranges.size(); ++i) {
        VisitSheetCells(cell.section, ranges[i], [&](const Block& input) {
          if (std::ranges::any_of(base::span(ranges).first(i), [&](const CellRange& previous) {
                return previous.Contains({input.row, input.column});
              })) return true;
          if (auto number = numeric(input, CalculatedValue(input))) {
            ++count;
            if (ranked) samples.push_back(*number);
            else {
              const long double delta = *number - mean;
              mean += delta / count;
              squared_differences += delta * (*number - mean);
            }
          }
          return true;
        });
      }
      if (count && ranked) {
        const auto rank = rule.percent ? std::max<size_t>(1, count * rule.rank / 100) :
                                         std::min<size_t>(count, rule.rank);
        const size_t pos = descending ? count - rank : rank - 1;
        std::ranges::nth_element(samples, samples.begin() + pos);
        cache->values.push_back(samples[pos]);
      } else if (count) {
        const auto offset = rule.deviations ? rule.deviations * std::sqrt(squared_differences / count) : 0;
        cache->values.push_back(mean + (descending ? offset : -offset));
      }
    }
    if (cache->values.empty()) return false;
    const auto threshold = cache->values.front();
    if (value == threshold) return ranked || rule.include_equal;
    return descending ? value > threshold : value < threshold;
  };
  auto frequency_matches = [&](const ConditionalCellRule& rule, const std::vector<CellRange>& ranges) {
    const auto language = base::i18n::GetConfiguredLocale();
    const auto primary = std::string_view(language).substr(0, language.find_first_of("-_"));
    const bool fold_width = primary == "ja" || primary == "zh" || primary == "ko";
    auto key = [&](const Block& input, const Calculation& result) {
      auto value = ScalarValue(input, result);
      if (value) {
        if (auto* str = std::get_if<std::u16string>(&value->value)) *str = DuplicateKey(*str, fold_width);
      }
      return value;
    };
    auto value = key(cell, calculated);
    if (!value) return false;
    auto& cache = rule.frequencies;
    if (!cache || cache->fold_width != fold_width || cache->revision != CellValueRevision() || cache->generation != calculation_generation_) {
      cache.emplace();
      cache->revision = CellValueRevision();
      cache->generation = calculation_generation_;
      cache->fold_width = fold_width;
      for (size_t i = 0; i < ranges.size(); ++i) {
        VisitSheetCells(cell.section, ranges[i], [&](const Block& input) {
          if (!std::ranges::any_of(base::span(ranges).first(i), [&](const CellRange& r) {
                return r.Contains({input.row, input.column});
              })) {
            if (auto item = key(input, CalculatedValue(input))) ++cache->counts[item->value];
          }
          return true;
        });
      }
    }
    auto found = cache->counts.find(value->value);
    size_t count = found == cache->counts.end() ? 0 : found->second;
    if (const auto* str = std::get_if<std::u16string>(&value->value); str && str->find_first_of(u"*?~") != str->npos) {
      auto [entry, fresh] = cache->wildcard_counts.try_emplace(*str, 0);
      if (fresh) {
        auto pattern = ExcelWildcard(*str);
        for (const auto& [item, occurrences] : cache->counts) {
          const auto* candidate = std::get_if<std::u16string>(&item);
          if (candidate && RE2::FullMatch(base::UTF16ToUTF8(*candidate), *pattern)) entry->second += occurrences;
          if (entry->second > 1) break;
        }
      }
      count = entry->second;
    }
    return rule.frequency == ConditionalCellRule::Frequency::kUnique ? count == 1 : count > 1;
  };
  size_t last_group = SIZE_MAX;
  bool in_group = false;
  for (size_t i = 0; i < rules.size(); ++i) {
    const auto& rule = rules[i];
    const auto& group = sheet.conditional_ranges[rule.range_group];
    if (rule.range_group != last_group) {
      last_group = rule.range_group;
      in_group = group.Contains(target);
    }
    if (!in_group) continue;
    const auto& ranges = group.areas;
    if (!rule.scale.empty()) {
      if (!rule.expression.empty() && !matches(i, ranges.front().first)) continue;
      auto n = numeric(cell, calculated);
      if (!n || !apply_scale(rule, ranges, *n)) continue;
    } else if (rule.statistic != ConditionalCellRule::Statistic::kNone) {
      auto value = numeric(cell, calculated);
      if (!value || !rank_matches(rule, ranges, *value)) continue;
    } else if (rule.frequency != ConditionalCellRule::Frequency::kNone) {
      if (!frequency_matches(rule, ranges)) continue;
    } else if (!matches(i, ranges.front().first)) continue;
    if (rule.inline_style || rule.style) {
      const auto& dxf = rule.inline_style ? *rule.inline_style : differential_styles[*rule.style];
      if (style.horizontal.empty()) style.horizontal = dxf.horizontal;
      if (style.vertical.empty()) style.vertical = dxf.vertical;
      if (!style.justify_last_line) style.justify_last_line = dxf.justify_last_line;
      if (!style.diagonal) style.diagonal = dxf.diagonal;
      if (!style.number_format) style.number_format = dxf.number_format;
      if (!style.fill) { style.fill = dxf.fill; style.brush = dxf.brush; }
      if (!style.foreground) style.foreground = dxf.foreground;
      if (!style.bold) style.bold = dxf.bold;
      if (!style.italic) style.italic = dxf.italic;
      if (!style.strike) style.strike = dxf.strike;
      if (!style.underline) style.underline = dxf.underline;
      for (size_t side = 0; side < style.edges.size(); ++side)
        if (style.edges[side].kind == CellBorder::kAbsent) style.edges[side] = dxf.edges[side];
    }
    if (rule.stop) break;
  }
  return style;
}

bool CellValidation::VisitChoices(const OfficeDocument& document, CellAddress target,
                                 base::FunctionRef<bool(const std::u16string&)> visit, bool* resolved) const {
  if (resolved) *resolved = !broken_list_source;
  auto unavailable = [&] {
    if (resolved) *resolved = false;
    return true;
  };
  std::optional<CellRange> range;
  size_t sheet;
  if (list_formula_sheet) {
    sheet = *list_formula_sheet;
    auto expression = base::TrimWhitespaceASCII(std::string_view(list_formula), base::TRIM_ALL);
    if (expression.starts_with('=')) expression.remove_prefix(1);
    auto shifted = CopyColumnFormula(expression, ranges.front().first, target);
    auto command = ParseCellArithmetic(shifted, document, sheet, true, target);
    auto ref = command ? document.EvaluateReference(sheet, *command) : std::nullopt;
    if (!ref) return unavailable();
    sheet = ref->sheet;
    range = ref->cells;
  } else if (list_source) {
    sheet = list_source->sheet;
    range = list_source->Resolve(ranges.front().first, target);
  } else return std::ranges::all_of(choices, visit);
  if (!range || (range->first.row != range->last.row && range->first.column != range->last.column)) return unavailable();
  return document.VisitSheetCells(sheet, *range, [&](const Block& cell) {
    if (cell.HasStoredFormula() || document.EnteredFormula(cell)) {
      if (auto result = document.CalculatedValue(cell)) return visit(base::UTF8ToUTF16(result->Serialize()));
      if (!document.CurrentFormulaCache(cell)) return unavailable();
    }
    return visit(cell.CellValueText());
  });
}

bool CellValidation::Accepts(std::u16string_view text, const OfficeDocument& document,
                             CellAddress target, std::optional<double> date, double lower, double upper) const {
  if (type == Type::kAny || broken_list_source) return true;
  if (text.empty()) return allow_blank;
  if (type == Type::kList) {
    const auto folded = base::i18n::FoldCase(text);
    return !VisitChoices(document, target, [&](const std::u16string& choice) { return base::i18n::FoldCase(choice) != folded; });
  }
  const auto n = type == Type::kTextLength ? std::optional<double>(text.size()) :
                 date ? date : ParseSheetNumber(base::UTF16ToUTF8(text));
  if (!n || (type == Type::kWhole && std::trunc(*n) != *n) || (type == Type::kTime && (*n < 0 || *n >= 1))) return false;
  return CompareCellNumber(comparison, *n, lower, upper, true);
}

const CellValidation* WorksheetStyles::Validation(CellAddress cell, bool include_inactive) const {
  for (const auto& rule : validations)
    if ((include_inactive || rule.HasValidationUI()) &&
        std::ranges::any_of(rule.ranges, [&](const auto& range) { return range.Contains(cell); })) return &rule;
  return nullptr;
}

WorksheetStyles::ConditionalRanges::ConditionalRanges(std::vector<CellRange> ranges) : areas(std::move(ranges)) {
  if (areas.size() < 8) return;
  constexpr int leaves = SheetRowGeometry::kLastRow;
  for (const auto& range : areas) {
    int first = leaves + range.first.row - 1, end = leaves + range.last.row;
    while (first < end) {
      if (first & 1) bands[first++].emplace_back(range.first.column, range.last.column);
      if (end & 1) bands[--end].emplace_back(range.first.column, range.last.column);
      first /= 2;
      end /= 2;
    }
  }
  for (auto& [node, intervals] : bands) {
    std::ranges::sort(intervals);
    size_t count = 0;
    for (auto interval : intervals) {
      if (count && interval.first <= intervals[count - 1].second + 1)
        intervals[count - 1].second = std::max(intervals[count - 1].second, interval.second);
      else intervals[count++] = interval;
    }
    intervals.resize(count);
  }
}

WorksheetStyles::ConditionalRanges::ConditionalRanges(const ConditionalRanges&) = default;
WorksheetStyles::ConditionalRanges& WorksheetStyles::ConditionalRanges::operator=(const ConditionalRanges&) = default;
WorksheetStyles::ConditionalRanges::ConditionalRanges(ConditionalRanges&&) noexcept = default;
WorksheetStyles::ConditionalRanges& WorksheetStyles::ConditionalRanges::operator=(ConditionalRanges&&) noexcept = default;
WorksheetStyles::ConditionalRanges::~ConditionalRanges() = default;

bool WorksheetStyles::ConditionalRanges::Contains(CellAddress cell) const {
  if (bands.empty()) return std::ranges::any_of(areas, [&](const auto& r) { return r.Contains(cell); });
  for (int node = SheetRowGeometry::kLastRow + cell.row - 1; node >= bands.begin()->first; node /= 2) {
    auto it = bands.find(node);
    if (it == bands.end()) continue;
    auto interval = std::ranges::lower_bound(it->second, cell.column, {}, &std::pair<int, int>::second);
    if (interval != it->second.end() && interval->first <= cell.column) return true;
  }
  return false;
}

void WorksheetStyles::IndexMerges() {
  merge_columns.clear();
  constexpr int leaves = SheetRowGeometry::kLastRow;
  for (size_t i = 0; i < merges.size(); ++i) {
    int first = leaves + merges[i].first.row - 1, end = leaves + merges[i].last.row;
    while (first < end) {
      if (first & 1) merge_columns[first++].push_back(i);
      if (end & 1) merge_columns[--end].push_back(i);
      first /= 2;
      end /= 2;
    }
  }
  for (auto& [node, ranges] : merge_columns)
    std::ranges::sort(ranges, {}, [&](size_t i) { return merges[i].first.column; });
}

const CellRange* WorksheetStyles::MergeAt(CellAddress address) const {
  if (merge_columns.empty() || address.row < 1 || address.row > SheetRowGeometry::kLastRow) return nullptr;
  for (int node = SheetRowGeometry::kLastRow + address.row - 1; node; node /= 2) {
    auto band = merge_columns.find(node);
    if (band == merge_columns.end()) continue;
    auto end = std::ranges::upper_bound(band->second, address.column, {},
                                        [&](size_t i) { return merges[i].first.column; });
    if (end != band->second.begin()) {
      const auto& range = merges[*std::prev(end)];
      if (range.Contains(address)) return &range;
    }
  }
  return nullptr;
}

CellAddress WorksheetStyles::Anchor(CellAddress address) const {
  const auto* range = MergeAt(address);
  return range ? range->first : address;
}

bool WorksheetStyles::Hidden(CellAddress address) const {
  const auto column = hidden_columns.lower_bound(address.column);
  return RowHidden(address.row) ||
         (column != hidden_columns.end() && column->second <= address.column);
}

CellAddress WorksheetStyles::SelectionAnchor(CellAddress address) const {
  const auto anchor = Anchor(address);
  if (anchor != address && !selected_ranges.empty() &&
      !std::ranges::any_of(selected_ranges, [&](const CellRange& range) { return range.Contains(anchor); }))
    return address;
  return anchor;
}

size_t WorksheetStyles::At(CellAddress address) const {
  if (auto row = rows.find(address.row); row != rows.end()) return row->second;
  auto column = columns.lower_bound(address.column);
  if (column != columns.end() && column->second.first <= address.column) return column->second.second;
  return 0;
}

std::optional<double> OfficeDocument::CellNumber(const Block& cell) const {
  auto numeric = [&](std::string_view input) -> std::optional<double> {
    auto value = input.contains('/') && cell.runs != cell.original ?
        ParseCellNumber(cell.cell_style, input) : ParseSheetNumber(input);
    if (value) *value = DisplayPrecision(cell.cell_style, *value);
    return value;
  };
  const bool formula = cell.HasStoredFormula();
  const auto raw = base::UTF16ToUTF8(cell.CellValueText());
  if (formula) return cell.date_cache ? ExcelDateSerial(raw, date1904) :
                      cell.numeric_cache ? numeric(raw) : std::nullopt;
  if (!cell.runs.front().input_type && cell.sheet_value == SheetValue::kDate)
    if (auto date = ExcelDateSerial(raw, date1904)) return date;
  if (!cell.runs.front().input_type && cell.runs != cell.original) {
    if (const auto* rule = worksheet_styles[cell.section].Validation({cell.row, cell.column}))
      if (auto value = rule->TemporalValue(raw, date1904)) return value;
  }
  return NumericCellInput(cell, cell.runs.front()) ? numeric(raw) : std::nullopt;
}

bool OfficeDocument::BooleanCellInput(const Block& cell, std::u16string_view text) const {
  if (cell.IsBooleanValue() && (text == u"0" || text == u"1")) return true;
  if (!base::EqualsCaseInsensitiveASCII(text, u"true") && !base::EqualsCaseInsensitiveASCII(text, u"false")) return false;
  const int id = cell_styles[cell.cell_style].number_format;
  auto custom = number_formats.find(id);
  return id != 49 && (custom == number_formats.end() || custom->second != "@");
}

bool OfficeDocument::NumericCellInput(const Block& cell, const Run& first_run) const {
  if (first_run.input_type) return first_run.input_type == CellInputType::kNumber;
  if (!cell.original_formula_value && !first_run.cleared_cell && cell.sheet_value != SheetValue::kBlank)
    return cell.sheet_value == SheetValue::kNumber || cell.sheet_value == SheetValue::kDate;
  const int format_id = cell_styles[cell.cell_style].number_format;
  auto custom = number_formats.find(format_id);
  return format_id != 49 && (custom == number_formats.end() || custom->second != "@");
}

Block OfficeDocument::ExpandScalar(size_t sheet, CellAddress address, const WorksheetStyles::Scalar& scalar) const {
  Block cell;
  cell.section = sheet;
  cell.row = address.row;
  cell.column = address.column;
  cell.caption = base::ASCIIToUTF16(address.Name());
  cell.cell_style = scalar.style;
  cell.sheet_value = scalar.type;
  cell.string_cache = scalar.type == SheetValue::kText;
  cell.numeric_cache = !cell.string_cache;
  cell.formula_cache = scalar.has_value;
  cell.merge_covered = worksheet_styles[sheet].Anchor(address) != address;
  if (std::ranges::any_of(reserved_cells[sheet], [&](const auto& range) { return range.Contains(address); }))
    cell.sheet_value = SheetValue::kFormula;
  cell.editable = !worksheet_styles[sheet].InPivot(address) && !cell.merge_covered && cell.sheet_value != SheetValue::kFormula && CanEditCell(sheet, address, scalar.style);
  cell.runs.emplace_back().text = worksheet_styles[sheet].ScalarText(scalar);
  cell.original = cell.runs;
  return cell;
}

namespace {
Block LookupCell(size_t sheet, CellAddress address, size_t style, const FormulaResult& value) {
  Block cell;
  cell.section = sheet;
  cell.row = address.row;
  cell.column = address.column;
  cell.cell_style = style;
  cell.editable = false;
  cell.boolean_cell = std::holds_alternative<bool>(value.value);
  cell.sheet_value = value.Number() ? SheetValue::kNumber : std::holds_alternative<std::string>(value.value) ?
      SheetValue::kError : cell.boolean_cell ? SheetValue::kOther : SheetValue::kText;
  auto& text = cell.runs.emplace_back().text;
  text = cell.boolean_cell ? (std::get<bool>(value.value) ? u"TRUE" : u"FALSE") :
                             base::UTF8ToUTF16(value.Serialize());
  cell.original = cell.runs;
  return cell;
}


}  // namespace

bool OfficeDocument::CalculateDataTable(size_t sheet, const WorksheetStyles::DataTable& table,
                                        FormulaResults& results, size_t& visits, DocumentEdits::LookupArray& output,
                                        TableCalculation& tables) const {
  const auto& area = table.results;
  output.columns = area.Width();
  output.values.resize(size_t(area.CellCount()));
  const auto corner = CellAddress{area.first.row - 1, area.first.column - 1};
  const bool across = table.second_input || table.row_oriented;
  const int samples = across ? area.Width() : area.Height();
  const int formulas = across ? area.Height() : area.Width();
  auto read = [&](const OfficeDocument& model, CellAddress address, FormulaResults& cache) {
    SheetCommand ref{Aggregate::kArithmetic, {}, {}, {}};
    ref.arguments.emplace_back(SheetCommand::RangeArgument{sheet, {address, address}});
    return model.EvaluateSheetFormula(sheet, ref, cache, visits, true);
  };

  // Reuse the private workbook across samples. All references, including
  // range lookups and spill children, see substitutions through VisitSheetCells.
  if (!tables.workbook) {
    tables.workbook = SheetScriptSnapshot();
    tables.workbook->manual_calculation = results.only_sheet && manual_calculation;
    tables.workbook->automatic_except_tables = false;
  }
  auto& trial = *tables.workbook;
  TableScenario scenario{tables, {}, visits};
  if (tables.producers.empty()) {
    if (visits + tables.published.size() > 4 * kMaxDocumentBlocks) return false;
    visits += tables.published.size();
    if (results.only_sheet) {
      auto arrays = EntriesOnSheet(trial.lookup_arrays_, sheet);
      trial.lookup_arrays_.erase(arrays.begin(), arrays.end());
      auto sequences = EntriesOnSheet(trial.sequence_ranges_, sheet);
      trial.sequence_ranges_.erase(sequences.begin(), sequences.end());
      auto cells = EntriesOnSheet(trial.lookup_cells_, sheet);
      trial.lookup_cells_.erase(cells.begin(), cells.end());
      trial.lookup_cells_.insert(tables.published.begin(), tables.published.end());
    } else {
      trial.lookup_arrays_.clear();
      trial.sequence_ranges_.clear();
      trial.lookup_cells_ = tables.published;
    }
    trial.lookup_revision_ = trial.CellValueRevision();
  }
  auto simulate = [&](FormulaResults& cache) {
    if (tables.producers.empty()) {
      for (const auto& [key, value] : scenario.inputs) trial.lookup_cells_[key] = value;
    } else {
      if (visits + tables.published.size() > 4 * kMaxDocumentBlocks) return false;
      visits += tables.published.size();
      trial.RefreshLookupArrays(true, false, &scenario, results.only_sheet);
    }
    cache = {};
    cache.simulating_table = true;
    cache.only_sheet = results.only_sheet;
    cache.pending_tables = &tables.pending;
    return ++visits < 4 * kMaxDocumentBlocks;
  };
  // Evaluate headers on the outer scheduler first so other tables and spills
  // they read are published before any of their values are copied into a trial.
  for (int j = 0; j < (table.second_input ? 1 : formulas); ++j) {
    read(*this, table.second_input ? corner : corner.OffsetAlong(across, j + 1), results);
    if (results.required_spill) return false;
  }
  std::vector<Calculation> column_inputs;
  if (table.second_input) {
    for (int j = 0; j < formulas; ++j) {
      auto value = read(*this, corner.OffsetAlong(true, j + 1), results);
      if (!value) return false;
      column_inputs.push_back(std::move(value));
    }
  }
  for (int i = 0; i < samples; ++i) {
    auto value = read(*this, corner.OffsetAlong(!across, i + 1), results);
    if (!value) return false;
    scenario.inputs[{sheet, table.input}] = std::move(value);
    FormulaResults cache;
    for (int j = 0; j < formulas; ++j) {
      if (table.second_input) scenario.inputs[{sheet, *table.second_input}] = column_inputs[j];
      if ((!j || table.second_input) && !simulate(cache)) return false;
      auto result = read(trial, table.second_input ? corner : corner.OffsetAlong(across, j + 1), cache);
      if (!result) {
        results.required_spill = cache.required_spill;
        return false;
      }
      output.values[across ? j * output.columns + i : i * output.columns + j] = std::move(*result);
    }
  }
  return true;
}

void OfficeDocument::RefreshLookupArrays(bool force, bool explicit_recalculation, const TableScenario* scenario, std::optional<size_t> only_sheet) const {
  if (format != "xlsx" || opening_viewport || (!snapshot && !script_revision_) ||
      (!force && lookup_revision_ == CellValueRevision())) return;
  auto profile = ProfileSheetFormulas("lookup-array-scan");
  ++lookup_scans;

  decltype(lookup_arrays_) held;
  decltype(lookup_expressions_) expressions;
  if (!scenario && ((manual_calculation && !force) || (automatic_except_tables && !explicit_recalculation))) {
    held.swap(lookup_arrays_);
    expressions.swap(lookup_expressions_);
  }
  auto clear_results = [&](auto& map) {
    if (!only_sheet) { map.clear(); return; }
    auto range = EntriesOnSheet(map, *only_sheet);
    map.erase(range.begin(), range.end());
  };
  lookup_revision_ = CellValueRevision();
  clear_results(lookup_expressions_);
  clear_results(lookup_arrays_);
  clear_results(sequence_ranges_);
  clear_results(lookup_owners_);
  clear_results(lookup_cells_);
  auto restore_inputs = [&] {
    if (!scenario) return;
    lookup_cells_.insert(scenario->tables.published.begin(), scenario->tables.published.end());
    for (const auto& [key, value] : scenario->inputs) lookup_cells_[key] = value;
  };
  restore_inputs();
  size_t local_visits = 0;
  size_t& visits = scenario ? scenario->visits : local_visits;
  FormulaResults results;
  struct Producer {
    size_t block;
    std::optional<SheetCommand> command;
    enum State { kWaiting, kEvaluating, kCircular, kDone } state = kWaiting;
  };
  std::vector<Producer> producers;
  size_t table_cells = 0;
  TableCalculation table_calculation;
  std::vector<size_t> indexed;
  const bool full_scan = !scenario && !lookup_candidates_;
  if (!scenario) {
    if (lookup_candidates_) {
      if (!only_sheet) indexed.reserve(lookup_candidates_->size());
      const auto candidates = only_sheet ? EntriesOnSheet(*lookup_candidates_, *only_sheet) :
          std::ranges::subrange(lookup_candidates_->begin(), lookup_candidates_->end());
      for (const auto& [sheet, address] : candidates) {
        const size_t i = CellPosition(sheet, address);
        if (i < blocks.size() && blocks[i].section == sheet && blocks[i].row == address.row &&
            blocks[i].column == address.column) indexed.push_back(i);
      }
    }
    if (only_sheet && lookup_candidates_) clear_results(*lookup_candidates_);
    else lookup_candidates_.emplace();
  }
  const auto& positions = scenario ? scenario->tables.producers : indexed;
  const size_t candidates = full_scan ? blocks.size() : positions.size();
  lookup_blocks_scanned += candidates;
  for (size_t n = 0; n < candidates; ++n) {
    const size_t i = full_scan ? n : positions[n];
    if (scenario && ++visits > 4 * kMaxDocumentBlocks) return;
    const auto& cell = blocks[i];
    const CellAddress origin{cell.row, cell.column};
    if (scenario && scenario->inputs.contains({cell.section, origin})) continue;
    const auto& styles = worksheet_styles[cell.section];
    if (auto table = styles.data_tables.find(origin); table != styles.data_tables.end()) {
      if (!scenario) lookup_candidates_->emplace(cell.section, origin);
      const bool recalc = explicit_recalculation || (!manual_calculation && !automatic_except_tables &&
          (force || CellValueRevision() || WorkbookRequestsCalculation() || styles.recalc_on_load ||
           !cell.formula_cache || cell.calculate_always));
      size_t count = size_t(table->second.results.CellCount());
      if ((recalc || held.contains({cell.section, origin})) && count <= kMaxDocumentBlocks - table_cells) {
        table_cells += count;
        producers.push_back({i, {}});
      }
      continue;
    }
    auto stored = styles.lookup_arrays.find(origin);
    const bool imported = stored != styles.lookup_arrays.end();
    const bool stored_formula = cell.HasStoredFormula();
    const bool typed = !stored_formula && !cell.runs.empty() && cell.runs.front().text.starts_with(u'=') &&
                       (!cell.runs.front().input_type || cell.runs.front().input_type == CellInputType::kFormula);
    if (stored_formula && !imported && !cell.editable && !cell.sheet_formula) continue;
    // Reference-returning functions in ordinary legacy formulas can use
    // implicit intersection. Claim spill cells for edits and marked arrays.
    if (!imported && !LookupExpression(cell.formula_text, !stored_formula) &&
        !typed && !cell.sheet_formula) continue;
    auto command = CellCommand(cell);
    if (!imported && (!command || !command->MaySpill())) continue;
    if (!scenario) {
      lookup_candidates_->emplace(cell.section, origin);
      table_calculation.producers.push_back(i);
    }
    producers.push_back({i, std::move(command)});
  }
  auto calculate = [&](const Producer& producer) {
    const auto& cell = blocks[producer.block];
    const CellAddress origin{cell.row, cell.column};
    const auto key = std::pair(cell.section, origin);
    const auto& styles = worksheet_styles[cell.section];
    auto stored = styles.lookup_arrays.find(origin);
    const bool imported = stored != styles.lookup_arrays.end();
    if (auto table = styles.data_tables.find(origin); table != styles.data_tables.end()) {
      const auto count = size_t(table->second.results.CellCount());
      if (lookup_cells_.size() + count > kMaxDocumentBlocks) return;
      DocumentEdits::LookupArray output;
      if (auto old = held.find(key); old != held.end() && !explicit_recalculation)
        output = old->second;
      else if (producer.state == Producer::kCircular) {
        output.columns = table->second.results.Width();
        output.values.assign(count, FormulaResult{"#REF!"});
      } else if (!CalculateDataTable(cell.section, table->second, results, visits, output, table_calculation)) return;
      for (size_t i = 0; i < count; ++i) {
        FormulaCell child{cell.section, output.AddressAt(origin, int(i))};
        lookup_cells_[child] = output.values[i];
        table_calculation.published[child] = output.values[i];
        results.cells.erase(child);
      }
      lookup_arrays_[key] = std::move(output);
      return;
    }
    const auto& command = producer.command;
    const SheetCommand* call = command ? &*command : nullptr;
    if (call && call->operation == Aggregate::kArithmetic && call->arguments.size() == 1) {
      auto* nested = std::get_if<SheetCommand::Subexpression>(&call->arguments.front());
      if (nested) call = nested->get();
    }
    // Cache values belonging to an old spill can be released independently
    // of formatting and of edits made after its anchor was replaced.
    auto retire = [&] {
      if (!imported) return;
      if (stored->second.CellCount() > int64_t(kMaxDocumentBlocks)) {
        VisitStoredSheetCells(cell.section, stored->second, [&](const Block& b) {
          CellAddress address{b.row, b.column};
          if (address != origin && !b.sheet_formula && !b.HasStoredFormula() && b.runs == b.original)
            lookup_cells_.try_emplace({cell.section, address}, std::nullopt);
          return true;
        });
        return;
      }
      for (int offset = 1; offset < stored->second.CellCount(); ++offset) {
        CellAddress addr = stored->second.AddressAt(offset);
        const size_t i = CellPosition(cell.section, addr);
        if (i < blocks.size() && blocks[i].section == cell.section && blocks[i].row == addr.row &&
            blocks[i].column == addr.column && (blocks[i].sheet_formula || blocks[i].runs != blocks[i].original)) continue;
        lookup_cells_.try_emplace({cell.section, addr}, std::nullopt);
      }
    };
    const bool changed_anchor = !cell.HasStoredFormula() || cell.sheet_formula.has_value();
    const bool filter = call && (call->operation == Aggregate::kFrequency || call->operation == Aggregate::kMmult || call->operation == Aggregate::kScan || call->operation == Aggregate::kMap || call->operation == Aggregate::kByRow || call->operation == Aggregate::kByCol || call->operation == Aggregate::kToRow || call->operation == Aggregate::kExpand || call->operation == Aggregate::kWrapRows || call->operation == Aggregate::kWrapCols || call->operation == Aggregate::kToCol || call->operation == Aggregate::kChooseRows || call->operation == Aggregate::kChooseCols || call->operation == Aggregate::kTranspose || call->operation == Aggregate::kFilter || call->operation == Aggregate::kSort || call->operation == Aggregate::kSortBy || call->operation == Aggregate::kTake || call->operation == Aggregate::kDrop || call->operation == Aggregate::kHStack || call->operation == Aggregate::kVStack || call->operation == Aggregate::kTextSplit || call->operation == Aggregate::kRandArray || call->operation == Aggregate::kSequence || call->operation == Aggregate::kUnique);
    const bool index_array = call && call->operation == Aggregate::kIndex;
    if (call && (call->operation == Aggregate::kFilter || index_array) && call->arguments.size() < 2) return;
    const bool elementwise = call && (IsElementwiseMath(call->operation) || IsTypePredicate(call->operation) || IsTextConversion(call->operation) || call->operation == Aggregate::kReduce || call->operation == Aggregate::kLet || call->operation == Aggregate::kRegexExtract || call->operation == Aggregate::kVLookup || call->operation == Aggregate::kHLookup ||
        call->operation == Aggregate::kArithmetic || call->operation == Aggregate::kIfs || call->operation == Aggregate::kChoose || call->operation == Aggregate::kSwitch || call->operation == Aggregate::kIf || call->operation == Aggregate::kIfError || call->operation == Aggregate::kIfNa ||
        call->operation == Aggregate::kIsFormula || call->operation == Aggregate::kRow || call->operation == Aggregate::kColumn || call->operation == Aggregate::kIndirect || call->operation == Aggregate::kOffset || call->operation == Aggregate::kRange) && call->MaySpill();
    if (!elementwise && !index_array && !filter && (!call || call->operation != Aggregate::kXLookup || call->arguments.size() < 3)) {
      if (imported && changed_anchor) { retire(); lookup_arrays_[key] = {}; }
      return;
    }
    const bool lookup = call->operation == Aggregate::kXLookup;
    auto* keys = lookup ? std::get_if<SheetCommand::RangeArgument>(&call->arguments[1]) : nullptr;
    auto* source = lookup ? std::get_if<SheetCommand::RangeArgument>(&call->arguments[2]) : nullptr;
    const bool vertical = keys && source && keys->cells.first.row == keys->cells.last.row &&
        source->cells.last.row != source->cells.first.row &&
        keys->cells.last.column - keys->cells.first.column == source->cells.last.column - source->cells.first.column;
    const bool horizontal = keys && source && keys->cells.first.column == keys->cells.last.column &&
        source->cells.last.column != source->cells.first.column &&
        keys->cells.last.row - keys->cells.first.row == source->cells.last.row - source->cells.first.row;
    const bool spill_reference = keys && source && (keys->spill_anchor || source->spill_anchor);
    const bool computed_source = lookup && (!keys || !source);
    if (lookup && !horizontal && !vertical && !spill_reference && !computed_source) {
      if (imported && changed_anchor) { retire(); lookup_arrays_[key] = {}; }
      return;
    }
    auto publish = [&](const DocumentEdits::LookupArray& array) {
      if (array.sequence) sequence_ranges_[key] = array.Range(origin);
      for (size_t i = 0; i < array.values.size(); ++i) {
        const auto address = std::pair(cell.section, array.AddressAt(origin, int(i)));
        lookup_cells_[address] = array.values[i];
        results.cells.erase(address);
        if (i) lookup_owners_[address] = origin;
      }
    };
    if (auto previous = held.find(key); previous != held.end() && expressions.contains(key) &&
        expressions.at(key) == command->Formula()) {
      retire();
      publish(previous->second);
      lookup_arrays_[key] = previous->second;
      lookup_expressions_[key] = expressions.at(key);
      return;
    }
    if (manual_calculation && !force && imported && stored->second.CellCount() <= int64_t(kMaxDocumentBlocks) && cell.HasStoredFormula() && !cell.sheet_formula) return;
    DocumentEdits::LookupArray output;
    if (producer.state == Producer::kCircular) {
      output.values.push_back(FormulaResult{"#REF!"});
    } else {
      auto value = EvaluateSheetFormula(cell.section, *call, results, visits, force, nullptr, &output);
      if (results.required_spill) return;
      if (value && output.values.empty() && (elementwise || filter || horizontal || vertical || (imported && !changed_anchor)))
        output.values.push_back(std::move(*value));
    }
    if (output.values.empty()) {
      if (imported && changed_anchor) { retire(); lookup_arrays_[key] = {}; }
      return;
    }
    const bool fixed = styles.fixed_formula_arrays.contains(origin);
    if (fixed) {
      const auto& area = stored->second;
      const size_t count = static_cast<size_t>(area.CellCount());
      if (lookup_cells_.size() + count > kMaxDocumentBlocks) return;
      if (output.sequence) {
        DocumentEdits::LookupArray fitted{area.Width(), std::vector<FormulaResult>(count, FormulaResult{"#N/A"})};
        for (size_t i = 0; i < count; ++i) {
          auto address = area.AddressAt(static_cast<int>(i));
          if (output.Range(origin).Contains(address)) fitted.values[i] = output.SequenceValue(origin, address);
        }
        output = std::move(fitted);
      } else if (output.columns == area.Width()) {
        output.values.resize(count, FormulaResult{"#N/A"});
      } else {
        DocumentEdits::LookupArray fitted{area.Width(), std::vector<FormulaResult>(count, FormulaResult{"#N/A"})};
        const int rows = std::min(area.Height(), static_cast<int>(output.values.size()) / output.columns);
        const int columns = std::min(area.Width(), output.columns);
        for (int row = 0; row < rows; ++row)
          std::move(output.values.begin() + row * output.columns, output.values.begin() + row * output.columns + columns,
                    fitted.values.begin() + row * fitted.columns);
        output = std::move(fitted);
      }
    }
    if (!output.sequence && lookup_cells_.size() + output.values.size() > kMaxDocumentBlocks) return;
    if (output.sequence && !fixed) {
      const CellRange target = output.Range(origin);
      auto overlaps = [&](CellRange range) { return target.Intersection(range).IsValid(); };
      bool blocked = !target.IsValid() || std::ranges::any_of(styles.merges, overlaps) ||
          std::ranges::any_of(reserved_cells[cell.section], overlaps);
      for (const auto& pivot : styles.pivots) blocked |= overlaps(pivot.result);
      for (const auto& [name, table] : sheet_tables) blocked |= table.sheet == cell.section && overlaps(table.range);
      for (const auto& [other, array] : EntriesOnSheet(lookup_arrays_, cell.section))
        blocked |= !array.values.empty() && overlaps(array.Range(other.second));
      if (!blocked) VisitStoredSheetCells(cell.section, target, [&](const Block& b) {
        CellAddress address{b.row, b.column};
        if (address == origin || (imported && stored->second.Contains(address) && !b.sheet_formula && b.runs == b.original)) return true;
        blocked = b.HasStoredFormula() || b.sheet_formula || !b.CellValueText().empty() ||
            (!b.runs.empty() && b.runs.front().input_type == CellInputType::kText) ||
            (b.sheet_value == SheetValue::kText && b.runs == b.original);
        return !blocked;
      });
      if (blocked) output = {1, {FormulaResult{"#SPILL!"}}};
    } else if (!fixed && output.values.size() > 1) {
      CellRange target{origin, output.AddressAt(origin, static_cast<int>(output.values.size() - 1))};
      bool blocked = !target.IsValid() || styles.MergeAt(origin) || styles.InPivot(origin);
      for (const auto& [other, area] : EntriesOnSheet(sequence_ranges_, cell.section))
        blocked |= target.Intersection(area).IsValid();
      for (const auto& [name, table] : sheet_tables)
        if (table.sheet == cell.section && target.last.row >= table.range.first.row && origin.row <= table.range.last.row &&
            origin.column <= table.range.last.column && target.last.column >= table.range.first.column) blocked = true;
      for (size_t i = 1; !blocked && i < output.values.size(); ++i) {
        const auto addr = output.AddressAt(origin, int(i));
        auto prior = lookup_cells_.find({cell.section, addr});
        blocked = (prior != lookup_cells_.end() && prior->second) || styles.MergeAt(addr) || styles.InPivot(addr) ||
            std::ranges::any_of(reserved_cells[cell.section], [&](const auto& r) { return r.Contains(addr); });
        if (blocked) break;
        if (prior != lookup_cells_.end() && !prior->second) continue;
        VisitStoredSheetCells(cell.section, {addr, addr}, [&](const Block& item) {
          if (imported && stored->second.Contains(addr) && item.runs == item.original && !item.sheet_formula) return true;
          blocked = item.HasStoredFormula() || item.sheet_formula || !item.CellValueText().empty() ||
              (!item.runs.empty() && item.runs.front().input_type == CellInputType::kText) ||
              (item.sheet_value == SheetValue::kText && item.runs == item.original);
          return true;
        });
      }
      if (blocked) output = {1, {FormulaResult{"#SPILL!"}}};
    }
    retire();
    publish(output);
    if (manual_calculation) lookup_expressions_[key] = command->Formula();
    lookup_arrays_[key] = std::move(output);
  };
  // A fresh FILTER may acquire children that have no imported or previously
  // published owner. Discover the footprints, then schedule reads of ordinary
  // A1 references to those children with exactly the same rules as anchor#.
  decltype(lookup_owners_) footprints;
  decltype(sequence_ranges_) previous_sequences;
  std::map<DocumentEdits::CellKey, size_t> anchors;
  for (size_t i = 0; i < producers.size(); ++i) {
    const auto& cell = blocks[producers[i].block];
    anchors.emplace(DocumentEdits::CellKey{cell.section, {cell.row, cell.column}}, i);
  }
  std::set<size_t> circular;
  while (!producers.empty()) {
    results = {};
    results.only_sheet = only_sheet;
    results.simulating_table = scenario != nullptr;
    results.pending_spills = anchors;
    results.sequence_footprints = &previous_sequences;
    std::vector<std::vector<DocumentEdits::CellKey>> children(producers.size());
    for (const auto& [child, origin] : footprints) {
      const size_t owner = anchors.at({child.first, origin});
      if (results.pending_spills.emplace(child, owner).second) children[owner].push_back(child);
    }
    table_calculation.published.clear();
    table_calculation.pending.clear();
    if (table_cells) for (const auto& [key, producer] : anchors) {
      const auto& tables = worksheet_styles[key.first].data_tables;
      auto table = tables.find(key.second);
      if (table == tables.end()) continue;
      const auto& range = table->second.results;
      table_calculation.pending.emplace(key, producer);
      for (int n = 1; n < range.CellCount(); ++n) {
        FormulaCell child{key.first, range.AddressAt(n)};
        table_calculation.pending.emplace(child, producer);
        if (results.pending_spills.emplace(child, producer).second) children[producer].push_back(child);
      }
    }
    std::vector<size_t> stack;
    for (size_t i = 0; i < producers.size() && visits < 4 * kMaxDocumentBlocks; ++i) {
      if (producers[i].state == Producer::kDone) continue;
      stack.push_back(i);
      while (!stack.empty() && visits < 4 * kMaxDocumentBlocks) {
        auto& producer = producers[stack.back()];
        if (producer.state == Producer::kWaiting) producer.state = Producer::kEvaluating;
        calculate(producer);
        if (auto needed = results.required_spill) {
          results.required_spill.reset();
          if (producers[*needed].state == Producer::kEvaluating) {
            // Only the loop is circular. Its callers may handle its error.
            for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
              circular.insert(*it);
              producers[*it].state = Producer::kCircular;
              if (*it == *needed) break;
            }
          } else stack.push_back(*needed);
          continue;
        }
        const auto& cell = blocks[producer.block];
        results.pending_spills.erase({cell.section, {cell.row, cell.column}});
        if (table_cells) table_calculation.pending.erase({cell.section, {cell.row, cell.column}});
        for (const auto& child : children[stack.back()]) {
          results.pending_spills.erase(child);
          if (table_cells) table_calculation.pending.erase(child);
        }
        producer.state = Producer::kDone;
        stack.pop_back();
      }
    }
    // Only a newly assigned child in a range read by a formula can change a
    // completed result. Independent arrays need just one pass.
    const bool new_sequence_input = std::ranges::any_of(sequence_ranges_, [&](const auto& entry) {
      const auto& [key, area] = entry;
      auto read = results.spill_input_bounds.find(key.first);
      auto old = previous_sequences.find(key);
      return read != results.spill_input_bounds.end() && read->second.Intersection(area).IsValid() &&
          (old == previous_sequences.end() || old->second != area);
    });
    if (results.pending_spills.empty() && !new_sequence_input && std::ranges::none_of(lookup_owners_, [&](const auto& entry) {
          const auto& [child, owner] = entry;
          if (only_sheet && child.first != *only_sheet) return false;
          auto bounds = results.spill_input_bounds.find(child.first);
          if (bounds == results.spill_input_bounds.end() || !bounds->second.Contains(child.second)) return false;
          auto earlier = footprints.find(child);
          return earlier == footprints.end() || earlier->second != owner;
        })) break;
    if (only_sheet) {
      auto active = EntriesOnSheet(lookup_owners_, *only_sheet);
      footprints = decltype(footprints)(active.begin(), active.end());
    } else footprints = std::move(lookup_owners_);
    clear_results(lookup_owners_);
    clear_results(lookup_cells_);
    restore_inputs();
    previous_sequences = sequence_ranges_;
    clear_results(lookup_arrays_);
    clear_results(sequence_ranges_);
    clear_results(lookup_expressions_);
    if (visits >= 4 * kMaxDocumentBlocks) break;
    for (size_t i = 0; i < producers.size(); ++i)
      producers[i].state = circular.contains(i) ? Producer::kCircular : Producer::kWaiting;
  }
  if (!lookup_arrays_.empty()) dirty_revision_.reset();
}

std::optional<CellAddress> OfficeDocument::LookupOrigin(size_t sheet, CellAddress address) const {
  RefreshLookupArrays();
  if ((!snapshot && !script_revision_) || sheet >= worksheet_styles.size()) return {};
  for (const auto& [key, area] : EntriesOnSheet(sequence_ranges_, sheet))
    if (address != key.second && area.Contains(address)) return key.second;
  auto entry = lookup_cells_.find({sheet, address});
  if (entry != lookup_cells_.end()) {
    if (!entry->second || lookup_arrays_.contains(entry->first)) return {};
    auto owner = lookup_owners_.find(entry->first);
    if (owner != lookup_owners_.end()) return owner->second;
    return {};
  }
  const auto& styles = worksheet_styles[sheet];
  auto owner = [&](const auto& ranges, const auto& key) -> std::optional<CellAddress> {
    auto it = ranges.upper_bound(key);
    if (it == ranges.begin()) return {};
    const auto& span = std::prev(it)->second;
    if (span.first != address && span.Contains(address) && !lookup_arrays_.contains({sheet, span.first})) return span.first;
    return {};
  };
  if (auto anchor = owner(styles.lookup_arrays, address)) return anchor;
  if (auto anchor = owner(styles.vertical_lookup_ranges, std::pair{address.column, address.row})) return anchor;
  return {};
}

CellAddress OfficeDocument::SpillExtent(size_t sheet) const {
  RefreshLookupArrays();
  CellAddress end;
  for (const auto& [key, array] : EntriesOnSheet(lookup_arrays_, sheet)) {
    const auto last = array.Range(key.second).last;
    end.row = std::max(end.row, last.row);
    end.column = std::max(end.column, last.column);
  }
  return end;
}

void OfficeDocument::VisitLookupCells(size_t sheet, CellRange range, base::FunctionRef<void(const Block&)> visit) const {
  RefreshLookupArrays();
  for (const auto& [key, area] : EntriesOnSheet(sequence_ranges_, sheet)) {
    auto visible = range.Intersection(area);
    if (!visible.IsValid()) continue;
    const auto& array = lookup_arrays_.at(key);
    for (int row = visible.first.row; row <= visible.last.row; ++row)
      for (int col = visible.first.column; col <= visible.last.column; ++col) {
        CellAddress address{row, col};
        if (address != key.second)
          visit(LookupCell(sheet, address, worksheet_styles[sheet].At(address), array.SequenceValue(key.second, address)));
      }
  }
  for (auto it = lookup_cells_.lower_bound({sheet, range.first}); it != lookup_cells_.end() && it->first.first == sheet &&
       it->first.second <= range.last; ++it) {
    auto addr = it->first.second;
    if (it->second && range.Contains(addr) && !lookup_arrays_.contains(it->first))
      visit(LookupCell(sheet, addr, worksheet_styles[sheet].At(addr), *it->second));
  }
}

bool OfficeDocument::VisitSheetCells(size_t sheet, CellRange range, base::FunctionRef<bool(const Block&)> visit,
                                    size_t* formula_visits) const {
  RefreshLookupArrays();
  // Merge clipped sequence rectangles with stored cells in row-major order.
  // Each cursor holds only its next address, even for a whole-sheet spill.
  struct Cursor { CellRange clip; CellAddress origin; const DocumentEdits::LookupArray* array; };
  std::map<CellAddress, Cursor> cursors;
  for (const auto& [key, area] : EntriesOnSheet(sequence_ranges_, sheet)) {
    auto clip = range.Intersection(area);
    if (clip.IsValid()) cursors.emplace(clip.first, Cursor{clip, key.second, &lookup_arrays_.at(key)});
  }
  auto emit_until = [&](CellAddress limit) {
    while (!cursors.empty() && cursors.begin()->first <= limit) {
      auto node = cursors.extract(cursors.begin());
      const auto address = node.key();
      auto& cursor = node.mapped();
      if ((formula_visits && ++*formula_visits > 4 * kMaxDocumentBlocks) ||
          !visit(LookupCell(sheet, address, worksheet_styles[sheet].At(address), cursor.array->SequenceValue(cursor.origin, address)))) return false;
      if (address == cursor.clip.last) continue;
      node.key() = address.column < cursor.clip.last.column ? CellAddress{address.row, address.column + 1} :
          CellAddress{address.row + 1, cursor.clip.first.column};
      cursors.insert(std::move(node));
    }
    return true;
  };
  auto emit_stored = [&](const Block& b) {
    CellAddress address{b.row, b.column};
    if (cursors.empty() || cursors.begin()->first > address) return visit(b);
    if (address.column && !emit_until({address.row, address.column - 1})) return false;
    if (!address.column && !emit_until({address.row - 1, 16383})) return false;
    if (!cursors.empty() && cursors.begin()->first == address) return emit_until(address);
    return visit(b);
  };
  auto it = lookup_cells_.lower_bound({sheet, range.first});
  auto end = lookup_cells_.upper_bound({sheet, range.last});
  if (it == end) return VisitStoredSheetCells(sheet, range, emit_stored, formula_visits) && emit_until(range.last);
  auto emit = [&] {
    const auto& [key, value] = *it++;
    return !value || !range.Contains(key.second) || emit_stored(LookupCell(sheet, key.second, worksheet_styles[sheet].At(key.second), *value));
  };
  if (!VisitStoredSheetCells(sheet, range, [&](const Block& cell) {
    CellAddress address{cell.row, cell.column};
    while (it != end && it->first.second < address) if (!emit()) return false;
    if (it != end && it->first.second == address) return emit();
    return emit_stored(cell);
  }, formula_visits)) return false;
  while (it != end) if (!emit()) return false;
  return emit_until(range.last);
}

bool OfficeDocument::VisitStoredSheetCells(size_t sheet, CellRange range, base::FunctionRef<bool(const Block&)> visit,
                                    size_t* formula_visits) const {
  if (sheet >= worksheet_styles.size()) {
    auto found = external_sheets.find(sheet);
    if (found == external_sheets.end()) return false;
    const auto& cache = *found->second;
    const int64_t required = range.CellCount();
    if (required > static_cast<int64_t>(cache.size())) return false;
    int64_t present = 0;
    for (auto it = cache.lower_bound(range.first); it != cache.end() && it->first <= range.last; ++it) {
      if (!range.Contains(it->first)) continue;
      if (formula_visits && ++*formula_visits > 4 * kMaxDocumentBlocks) return false;
      Block cell;
      cell.section = sheet;
      cell.row = it->first.row;
      cell.column = it->first.column;
      cell.editable = false;
      cell.sheet_value = it->second.type;
      cell.boolean_cell = it->second.boolean;
      cell.runs.emplace_back().text = it->second.text;
      cell.original = cell.runs;
      if (!visit(cell)) return false;
      ++present;
    }
    return present == required;
  }
  const auto& scalars = *worksheet_styles[sheet].scalars;
  auto scalar = scalars.lower_bound(range.first);
  size_t i = CellPosition(sheet, range.first);
  while (true) {
    const bool has_block = i < blocks.size() && blocks[i].section == sheet && blocks[i].row <= range.last.row;
    const bool has_scalar = scalar != scalars.end() && scalar->first.row <= range.last.row;
    if (!has_block && !has_scalar) return true;
    if (has_block) {
      const auto& cell = blocks[i];
      CellAddress address{cell.row, cell.column};
      if (!has_scalar || address <= scalar->first) {
        if (has_scalar && address == scalar->first) ++scalar;
        ++i;
        if (range.Contains(address)) {
          if (formula_visits && ++*formula_visits > 4 * kMaxDocumentBlocks) return false;
          if (!cell.merge_covered && !visit(cell)) return false;
        } else if (i < blocks.size() && blocks[i].section == sheet && blocks[i].row == address.row) {
          const CellAddress next{address.row + (address.column > range.last.column), range.first.column};
          if (CellAddress{blocks[i].row, blocks[i].column} < next) i = CellPosition(sheet, next);
        }
        continue;
      }
    }
    const auto& [address, value] = *scalar++;
    if (range.Contains(address)) {
      if (formula_visits && ++*formula_visits > 4 * kMaxDocumentBlocks) return false;
      auto cell = ExpandScalar(sheet, address, value);
      if (!cell.merge_covered && !visit(cell)) return false;
    } else if (scalar != scalars.end() && scalar->first.row == address.row) {
      const CellAddress next{address.row + (address.column > range.last.column), range.first.column};
      if (scalar->first < next) scalar = scalars.lower_bound(next);
    }
  }
}

std::optional<CellRange> OfficeDocument::SuggestAggregateRange(size_t sheet, CellAddress target) const {
  const auto& scalars = *worksheet_styles.at(sheet).scalars;
  auto numeric = [&](CellAddress address) {
    const size_t index = CellPosition(sheet, address);
    if (index < blocks.size()) {
      const auto& cell = blocks[index];
      if (cell.section == sheet && cell.row == address.row && cell.column == address.column) {
        if (cell.merge_covered || cell.runs.empty() || cell.IsBooleanValue()) return false;
        if (cell.HasStoredFormula()) return !cell.string_cache && !cell.error_cache;
        return CellNumber(cell).has_value() || EnteredFormula(cell).has_value();
      }
    }
    auto it = scalars.find(address);
    return it != scalars.end() && it->second.has_value &&
           (it->second.type == SheetValue::kNumber || it->second.type == SheetValue::kDate);
  };
  // Follow the uninterrupted column above the destination, then try the row
  // to its left. Read compact scalar cells without expanding the worksheet.
  for (const bool vertical : {true, false}) {
    CellAddress cursor = target;
    std::optional<CellRange> range;
    while (vertical ? cursor.row > 1 : cursor.column > 0) {
      if (vertical) --cursor.row;
      else --cursor.column;
      if (!numeric(cursor)) break;
      if (!range) range = CellRange{cursor, cursor};
      else range->first = cursor;
    }
    if (range) return range;
  }
  return {};
}

size_t OfficeDocument::CellPosition(size_t sheet, CellAddress address) const {
  return std::ranges::lower_bound(blocks, std::tuple(sheet, address.row, address.column), {}, [](const Block& b) {
    return std::tuple(b.section, b.row, b.column);
  }) - blocks.begin();
}

std::optional<size_t> OfficeDocument::OpenBlankCell(size_t sheet, CellAddress address, bool for_selection) {
  if (sheet >= worksheet_styles.size()) return {};
  const auto& styles = worksheet_styles[sheet];
  address = styles.Anchor(address);
  auto scalar = styles.scalars->find(address);
  const bool writable = CanWriteFormula(sheet, {Aggregate::kUnevaluated, {}, address, {}});
  if (scalar == styles.scalars->end() && !writable &&
      !(for_selection && (styles.protected_contents || IsLookupChild(sheet, address)) && CellRange{address, address}.IsValid() &&
        CanSelectCell(sheet, address))) return {};
  size_t index = CellPosition(sheet, address);
  if (index < blocks.size() && blocks[index].section == sheet && blocks[index].row == address.row &&
      blocks[index].column == address.column) return index;
  if (blocks.size() >= kMaxDocumentBlocks && !transient_blank_) return {};
  if (transient_blank_) {
    const auto& [old_sheet, old_address] = *transient_blank_;
    size_t old = CellPosition(old_sheet, old_address);
    if (old < blocks.size() && blocks[old].section == old_sheet && blocks[old].row == old_address.row &&
        blocks[old].column == old_address.column && blocks[old].runs == blocks[old].original) {
      blocks.erase(blocks.begin() + old);
      index -= old < index;
    }
  }
  transient_blank_.emplace(sheet, address);
  Block block;
  if (scalar != styles.scalars->end()) {
    block = ExpandScalar(sheet, address, scalar->second);
  } else {
    block.editable = writable || (IsLookupChild(sheet, address) && CanEditCell(sheet, address, styles.At(address)));
    block.section = sheet;
    block.row = address.row;
    block.column = address.column;
    block.cell_style = styles.At(address);
    block.caption = base::ASCIIToUTF16(address.Name());
    block.sheet_value = SheetValue::kBlank;
    block.runs.emplace_back();
    block.original = block.runs;
  }
  block.editable_with_range_password = !block.editable && !sheet_locked[sheet] && styles.HasRangePassword(address) &&
      !styles.InPivot(address) && !IsLookupChild(sheet, address) && !block.merge_covered &&
      !std::ranges::any_of(reserved_cells[sheet], [&](const CellRange& r) { return r.Contains(address); });
  block.source_index = next_cell_id_++;
  blocks.insert(blocks.begin() + index, std::move(block));
  return index;
}

std::unique_ptr<OfficeDocument> OfficeDocument::SheetScriptSnapshot() const {
  auto copy = std::make_unique<OfficeDocument>();
  copy->format = format;
  copy->blocks = blocks;
  copy->sections = sections;
  copy->visible_sheets = visible_sheets;
  copy->hidden_sheets = hidden_sheets;
  copy->added_worksheets_ = added_worksheets_;
  copy->workbook_structure_locked = workbook_structure_locked;
  copy->workbook_tab_numbers = workbook_tab_numbers;
  copy->section_tab_numbers = section_tab_numbers;
  copy->other_tab_names = other_tab_names;
  copy->opening_viewport = opening_viewport;
  copy->sheet_by_name = sheet_by_name;
  copy->defined_ranges = defined_ranges;
  copy->defined_name_spellings = defined_name_spellings;
  copy->defined_expressions = defined_expressions;
  copy->broken_range_names = broken_range_names;
  copy->external_sheets = external_sheets;
  copy->external_sheet_names = external_sheet_names;
  copy->external_book_scopes = external_book_scopes;
  copy->sheet_tables = sheet_tables;
  copy->worksheet_styles = worksheet_styles;
  copy->range_grants = range_grants;
  copy->differential_styles = differential_styles;
  copy->calculation_generation_ = calculation_generation_;
  copy->saved_calculation_generation_ = saved_calculation_generation_;
  copy->can_save_workbook_view = can_save_workbook_view;
  copy->custom_workbook_views = custom_workbook_views;
  copy->fully_calculated_revision_ = fully_calculated_revision_;
  copy->calculation_flags_changed_ = calculation_flags_changed_;
  copy->calculation_date_time_.emplace(CellValueRevision(), CalculationDateTime());
  copy->cell_styles = cell_styles;
  copy->derived_cell_styles_ = derived_cell_styles_;
  copy->reading_fonts = reading_fonts;
  copy->normal_font = normal_font;
  copy->normal_font_points = normal_font_points;
  copy->number_formats = number_formats;
  copy->number_format_colors = number_format_colors;
  copy->sheet_locked = sheet_locked;
  copy->reserved_cells = reserved_cells;
  copy->date1904 = date1904;
  copy->calculation_complete = calculation_complete;
  copy->full_calculation_on_load = full_calculation_on_load;
  copy->force_full_calculation = force_full_calculation;
  copy->full_precision = full_precision;
  copy->manual_calculation = manual_calculation;
  copy->automatic_except_tables = automatic_except_tables;
  copy->iterative_calculation = iterative_calculation;
  copy->iteration_limit = iteration_limit;
  copy->iteration_delta = iteration_delta;
  copy->held_calculations_ = held_calculations_;
  copy->opened_formula_results_ = opened_formula_results_;
  copy->next_cell_id_ = next_cell_id_;
  copy->next_revision_ = next_revision_;
  // Formula caches on the private model use the same starting revision.
  copy->script_revision_ = CellValueRevision();
  copy->lookup_revision_ = lookup_revision_;
  copy->lookup_candidates_ = lookup_candidates_;
  copy->lookup_cells_ = lookup_cells_;
  copy->lookup_arrays_ = lookup_arrays_;
  copy->sequence_ranges_ = sequence_ranges_;
  copy->lookup_owners_ = lookup_owners_;
  copy->lookup_expressions_ = lookup_expressions_;
  return copy;
}

bool OfficeDocument::SetScriptCell(size_t sheet, CellAddress address, std::u16string text, CellInputType type, bool& changed) {
  changed = false;
  if (!script_revision_ || sheet >= worksheet_styles.size() || worksheet_styles[sheet].Anchor(address) != address || !FitsExcelCell(text) ||
      !CanWriteFormula(sheet, {Aggregate::kUnevaluated, {}, address, {}})) return false;
  const auto& styles = worksheet_styles[sheet];
  const auto* validation = styles.Validation(address);
  auto same_type = [type](SheetValue stored) {
    switch (type) {
      case CellInputType::kBlank: return stored == SheetValue::kBlank;
      case CellInputType::kText: return stored == SheetValue::kText;
      case CellInputType::kNumber: return stored == SheetValue::kNumber;
      case CellInputType::kFormula: return stored == SheetValue::kFormula;
      case CellInputType::kBoolean: return false;
    }
  };
  const size_t pos = CellPosition(sheet, address);
  const bool exists = pos < blocks.size() && blocks[pos].section == sheet &&
      blocks[pos].row == address.row && blocks[pos].column == address.column;
  if (!exists && !validation) {
    const auto stored = styles.scalars->find(address);
    if (stored == styles.scalars->end()) {
      if (type == CellInputType::kBlank) return true;
    } else if (styles.ScalarText(stored->second) == text && same_type(stored->second.type)) return true;
  }
  const auto index = exists ? std::optional(pos) : OpenBlankCell(sheet, address);
  if (!index) return false;
  auto& cell = blocks[*index];
  if (validation && !AcceptsCellInput(*validation, cell, text, type)) return false;
  if (!full_precision && type == CellInputType::kNumber) {
    if (auto n = ParseCellNumber(cell.cell_style, base::UTF16ToUTF8(text))) text = base::NumberToString16(DisplayPrecision(cell.cell_style, *n));
  }
  const auto current = cell.Text();
  const bool same_input = cell.runs.front().input_type == type ||
      (cell.runs == cell.original && same_type(cell.sheet_value));
  const bool same_number = same_input && type == CellInputType::kNumber && current != text &&
      ParseSheetNumber(base::UTF16ToUTF8(current)) == ParseSheetNumber(base::UTF16ToUTF8(text));
  const bool same_bool = type == CellInputType::kBoolean && !cell.HasStoredFormula() &&
      cell.IsBooleanValue() && (current == text ||
          (text == u"1" && base::EqualsCaseInsensitiveASCII(current, u"true")) ||
          (text == u"0" && base::EqualsCaseInsensitiveASCII(current, u"false")));
  if ((same_input && current == text) || same_number || same_bool) {
    transient_blank_.reset();
    return true;
  }
  auto runs = cell.RunsWithText(gfx::Range(0, current.size()), gfx::Range(text.size()), text);
  runs.front().input_type = type;
  if (type != CellInputType::kText) runs.front().quote_prefix = cell_styles[cell.cell_style].quote_prefix ? std::optional(false) : std::nullopt;
  cell.runs = std::move(runs);
  if (type == CellInputType::kFormula) {
    const auto command = EnteredFormula(cell);
    if (!command || !CanWriteFormula(sheet, *command)) return false;
  }
  transient_blank_.reset();
  changed = true;
  if (lookup_candidates_) lookup_candidates_->emplace(sheet, address);
  script_revision_ = ++next_revision_;
  return true;
}

void OfficeDocument::SwapSheetCells(ScriptCells& cells) {
  std::vector<Block> updated;
  updated.reserve(blocks.size() + cells.size());
  auto it = blocks.begin();
  for (auto& [key, replacement] : cells) {
    if (lookup_candidates_) lookup_candidates_->insert(key);
    auto key_of = [](const Block& cell) { return std::pair(cell.section, CellAddress{cell.row, cell.column}); };
    while (it != blocks.end() && key_of(*it) < key) updated.push_back(std::move(*it++));
    std::optional<Block> previous;
    if (it != blocks.end() && key_of(*it) == key) previous.emplace(std::move(*it++));
    if (replacement) {
      next_cell_id_ = std::max(next_cell_id_, replacement->source_index + 1);
      updated.push_back(std::move(*replacement));
    }
    replacement = std::move(previous);
    if (transient_blank_ == key) transient_blank_.reset();
  }
  updated.insert(updated.end(), std::make_move_iterator(it), std::make_move_iterator(blocks.end()));
  blocks.swap(updated);
}

bool OfficeDocument::CommitScriptCells(ScriptCells cells, const std::map<size_t, CellStyle>& script_styles,
                                       const std::map<int, std::string>& formats, std::vector<std::u16string> added_sheets,
                                       const std::map<SheetTrack, double>& sizes) {
  if (cells.empty() && added_sheets.empty() && sizes.empty()) return true;
  std::set<std::u16string> names;
  for (const auto& name : added_sheets)
    if (!CanAddNamedWorksheet(name) || !names.insert(base::i18n::FoldCase(name)).second) return false;
  for (const auto& [id, code] : formats) {
    auto it = number_formats.find(id);
    if (it != number_formats.end() && it->second != code) return false;
  }
  for (const auto& [track, size] : sizes) {
    const bool row = track.axis == SheetAxis::kRow;
    if (!std::isfinite(size) || size <= 0 || size > (row ? 409.5 : 255.) ||
        track.sheet >= sections.size() + added_sheets.size() || track.index < (row ? 1 : 0) ||
        track.index > (row ? 1048576 : 16383) || (track.sheet < sections.size() && !CanResizeTrack(track))) return false;
  }
  for (const auto& name : added_sheets) AppendWorksheet(name);
  number_formats.insert(formats.begin(), formats.end());
  for (auto& [key, cell] : cells) {
    if (cell && cell->original_cell_style) {
      auto it = script_styles.find(cell->cell_style);
      if (it != script_styles.end()) cell->cell_style = InternCellStyle(*cell->original_cell_style, it->second);
    }
    if (cell && !cell->copied_cell_style && !cell_styles[cell->cell_style].explicit_number_format && !cell->runs.empty() &&
        cell->runs.front().input_type == CellInputType::kFormula)
      if (auto formula = EnteredFormula(*cell)) ApplyFormulaNumberFormat(*cell, *formula);
  }
  Change change{};
  change.added_worksheets = std::move(added_sheets);
  change.script_cells = std::move(cells);
  if (!change.script_cells.empty()) SwapSheetCells(change.script_cells);
  for (const auto& [key, old] : change.script_cells) {
    size_t pos = CellPosition(key.first, key.second);
    if (pos < blocks.size() && blocks[pos].section == key.first && blocks[pos].row == key.second.row &&
        blocks[pos].column == key.second.column) FitCellTrack(blocks[pos], change);
  }
  for (const auto& [track, size] : sizes) {
    const auto& styles = worksheet_styles[track.sheet];
    const auto& overrides = track.axis == SheetAxis::kRow ? styles.resized_rows : styles.resized_columns;
    auto it = overrides.find(track.index);
    if (it == overrides.end() || it->second != size) change.script_sizes.emplace(track, std::pair(size, true));
  }
  if (change.script_sizes.empty() && change.script_cells.empty() && change.added_worksheets.empty()) return true;
  SwapScriptSizes(change);
  Record(std::move(change));
  return true;
}

bool OfficeDocument::CanSelectCell(size_t sheet, CellAddress address) const {
  const auto& styles = worksheet_styles[sheet];
  if (styles.select_locked == styles.select_unlocked) return styles.select_locked;
  const auto i = CellPosition(sheet, address);
  size_t style = styles.At(address);
  if (i < blocks.size() && blocks[i].section == sheet &&
      blocks[i].row == address.row && blocks[i].column == address.column) style = blocks[i].cell_style;
  else if (auto it = styles.scalars->find(address); it != styles.scalars->end()) style = it->second.style;
  return cell_styles[style].locked ? styles.select_locked : styles.select_unlocked;
}

bool OfficeDocument::CanSelectRange(size_t sheet, const CellRange& range) const {
  if (sheet >= worksheet_styles.size() || !range.IsValid()) return false;
  const auto& styles = worksheet_styles[sheet];
  if (styles.select_locked == styles.select_unlocked) return styles.select_locked;
  // A partial sheet does not yet have all the individual protection overrides.
  if (opening_viewport) return false;
  const auto forbidden = [&](size_t style) -> int {
    return !(cell_styles[style].locked ? styles.select_locked : styles.select_unlocked);
  };
  const int default_blocked = forbidden(0);
  int blocked_per_row = range.Width() * default_blocked;
  for (auto it = styles.columns.lower_bound(range.first.column); it != styles.columns.end(); ++it) {
    const auto& [last, band] = *it;
    if (band.first > range.last.column) break;
    const int width = std::min(range.last.column, last) - std::max(range.first.column, band.first) + 1;
    blocked_per_row += width * (forbidden(band.second) - default_blocked);
  }
  int64_t blocked = int64_t{range.Height()} * blocked_per_row;
  for (auto it = styles.rows.lower_bound(range.first.row); it != styles.rows.end() && it->first <= range.last.row; ++it)
    blocked += range.Width() * forbidden(it->second) - blocked_per_row;
  // Materialized cells override scalars, which in turn override row and column styles.
  const auto& scalars = *styles.scalars;
  for (auto it = scalars.lower_bound(range.first); it != scalars.end() && it->first <= range.last; ++it)
    if (range.Contains(it->first)) blocked += forbidden(it->second.style) - forbidden(styles.At(it->first));
  for (size_t i = CellPosition(sheet, range.first); i < blocks.size() && blocks[i].section == sheet; ++i) {
    const CellAddress cell{blocks[i].row, blocks[i].column};
    if (cell > range.last) break;
    if (!range.Contains(cell)) continue;
    const auto scalar = scalars.find(cell);
    blocked += forbidden(blocks[i].cell_style) - forbidden(scalar != scalars.end() ? scalar->second.style : styles.At(cell));
  }
  return blocked == 0;
}

std::optional<CellAddress> OfficeDocument::NextProtectedCell(size_t sheet, CellAddress from, bool horizontal, bool backwards) const {
  const auto& styles = worksheet_styles[sheet];
  if (!styles.select_locked && !styles.select_unlocked) return {};
  constexpr int rows = SheetRowGeometry::kLastRow, columns = 16384;
  const int step = backwards ? -1 : 1;
  auto key = [&](CellAddress pos) -> int64_t {
    return horizontal ? int64_t{pos.row - 1} * columns + pos.column : int64_t{pos.column} * rows + pos.row - 1;
  };
  auto distance = [&](CellAddress pos) {
    int64_t d = (key(pos) - key(from)) * step;
    return d > 0 ? d : d + int64_t{rows} * columns;
  };
  std::optional<CellAddress> best;
  auto consider = [&](CellAddress pos) {
    if ((!best || distance(pos) < distance(*best)) && !styles.Hidden(pos) &&
        styles.Anchor(pos) == pos && CanSelectCell(sheet, pos)) best = pos;
  };
  auto allowed = [&](size_t style) { return cell_styles[style].locked ? styles.select_locked : styles.select_unlocked; };
  for (auto i = CellPosition(sheet, {1, 0}); i < blocks.size() && blocks[i].section == sheet; ++i)
    if (!blocks[i].merge_covered && allowed(blocks[i].cell_style)) consider({blocks[i].row, blocks[i].column});
  for (const auto& [pos, scalar] : *styles.scalars)
    if (allowed(scalar.style)) consider(pos);

  // Unstored cells inherit a row style first, then a column style. Search
  // these two products of intervals without expanding the worksheet.
  using Bands = std::map<int, int>;  // Inclusive end -> start.
  Bands default_rows, styled_rows, allowed_columns, all_columns;
  int first = 1;
  for (const auto& [row, style] : styles.rows) {
    if (first < row) default_rows.emplace(row - 1, first);
    if (allowed(style)) styled_rows.emplace(row, row);
    first = row + 1;
  }
  if (first <= rows) default_rows.emplace(rows, first);
  first = 0;
  auto add_columns = [&](int lo, int hi, size_t style) {
    if (lo <= hi && allowed(style)) allowed_columns.emplace(hi, lo);
  };
  for (const auto& [end, band] : styles.columns) {
    add_columns(first, band.first - 1, 0);
    add_columns(band.first, end, band.second);
    first = end + 1;
  }
  add_columns(first, columns - 1, 0);
  all_columns.emplace(columns - 1, 0);
  auto seek = [&](const Bands& bands, int at, bool row) -> std::optional<int> {
    while (!bands.empty()) {
      auto it = bands.lower_bound(at);
      if (backwards && (it == bands.end() || it->second > at)) {
        if (it == bands.begin()) return {};
        --it;
      }
      if (it == bands.end()) return {};
      at = std::clamp(at, it->second, it->first);
      if (row && styles.RowHidden(at)) {
        int y = styles.row_geometry.Offset(at);
        if (backwards && !y) return {};
        at = styles.row_geometry.RowAtOffset(y - backwards);
      } else if (!row) {
        auto hidden = styles.hidden_columns.lower_bound(at);
        if (hidden == styles.hidden_columns.end() || at < hidden->second) return at;
        at = backwards ? hidden->second - 1 : hidden->first + 1;
      } else return at;
    }
    return {};
  };
  auto search = [&](const Bands& row_bands, const Bands& col_bands) {
    const Bands& outer = horizontal ? row_bands : col_bands;
    const Bands& inner = horizontal ? col_bands : row_bands;
    const int start = backwards ? rows + 1 : -1;
    auto first_inner = seek(inner, start, !horizontal);
    if (!first_inner) return;
    const int major = horizontal ? from.row : from.column, minor = horizontal ? from.column : from.row;
    for (bool wrap : {false, true}) {
      for (auto a = seek(outer, wrap ? start : major, horizontal); a; a = seek(outer, *a + step, horizontal)) {
        if (wrap && (*a - major) * step > 0) return;
        auto b = !wrap && *a == major ? seek(inner, minor + step, !horizontal) : first_inner;
        while (b) {
          CellAddress pos = horizontal ? CellAddress{*a, *b} : CellAddress{*b, *a};
          if (best && distance(pos) >= distance(*best)) return;
          if (CanSelectCell(sheet, pos) && styles.Anchor(pos) == pos) { best = pos; return; }
          int next = *b + step;
          if (const auto* merge = styles.MergeAt(pos)) {
            next = backwards ? (horizontal ? merge->first.column : merge->first.row) :
                               (horizontal ? merge->last.column : merge->last.row) + 1;
            if (next == *b) next += step;
          }
          b = seek(inner, next, !horizontal);
        }
      }
    }
  };
  search(default_rows, allowed_columns);
  search(styled_rows, all_columns);
  return best;
}

bool WorksheetStyles::RangePassword::Matches(std::u16string_view password) const {
  if (password.empty() || password.size() > 255) return false;
  auto legacy_code = [&]() -> uint16_t {
    const auto& locale = icu::Locale::getDefault();
    const std::string_view lang = locale.getLanguage(), country = locale.getCountry();
    const char* encoding = "windows-1252";
    if (lang == "zh") encoding = country == "TW" || country == "HK" || country == "MO" ? "windows-950" : "windows-936";
    else if (lang == "ja") encoding = "windows-932";
    else if (lang == "ko") encoding = "windows-949";
    else if (lang == "ru") encoding = "windows-1251";
    else if (lang == "ar") encoding = "windows-1256";
    std::string bytes;
    auto input = password;
    if (input.starts_with(u'\ufeff')) input.remove_prefix(1);
    for (char16_t ch : input) {
      std::string encoded;
      if (base::UTF16ToCodepage(std::u16string_view(&ch, 1), encoding, base::OnStringConversionError::FAIL, &encoded))
        bytes += encoded;
      else bytes += '?';
    }
    uint16_t code = 0;
    auto mix = [&](uint8_t byte) { code = (((code << 1) & 0x7fff) | (code >> 14)) ^ byte; };
    for (auto it = bytes.rbegin(); it != bytes.rend(); ++it) mix(*it);
    mix(static_cast<uint8_t>(bytes.size()));
    return code ^ 0xce4b;
  };
  if (legacy) return *legacy == legacy_code();
  crypto::hash::HashKind kind;
  if (algorithm == "SHA-512") kind = crypto::hash::kSha512;
  else if (algorithm == "SHA-384") kind = crypto::hash::kSha384;
  else if (algorithm == "SHA-256") kind = crypto::hash::kSha256;
  else if (algorithm == "SHA-1") kind = crypto::hash::kSha1;
  else return false;
  if (digest.size() != crypto::hash::DigestSizeForHashKind(kind)) return false;
  auto matches = [&](std::u16string_view text) {
    std::string initial = salt;
    for (char16_t c : text) { initial.push_back(static_cast<char>(c)); initial.push_back(static_cast<char>(c >> 8)); }
    auto hash = crypto::hash::Hash(kind, initial);
    std::vector<uint8_t> input(hash.size() + 4);
    for (unsigned i = 0; i < spins; ++i) {
      std::ranges::copy(hash, input.begin());
      for (unsigned j = 0; j < 4; ++j) input[hash.size() + j] = static_cast<uint8_t>(i >> (8 * j));
      crypto::hash::Hash(kind, input, hash);
    }
    return crypto::SecureMemEqual(hash, base::as_byte_span(digest));
  };
  if (matches(password)) return true;
  const char16_t code = legacy_code();
  return matches(std::u16string_view(&code, 1));
}

bool OfficeDocument::CanEditCell(size_t sheet, CellAddress address, size_t style) const {
  const auto& styles = worksheet_styles[sheet];
  return !sheet_locked[sheet] && (!styles.protected_contents || !cell_styles[style].locked ||
                                  (styles.editable_ranges && styles.editable_ranges->Contains(address)) ||
      std::ranges::any_of(styles.password_ranges, [&](const auto& entry) {
        return entry.second.unlocked && entry.second.cells.Contains(address);
      }));
}

bool OfficeDocument::CanWriteFormula(size_t section, const SheetCommand& cmd) const {
  if (format != "xlsx" || !cmd.target || !cmd.range.IsValid() ||
      !CellRange{*cmd.target, *cmd.target}.IsValid() ||
      section >= sheet_locked.size() || sheet_locked[section] ||
      !std::ranges::binary_search(visible_sheets, section)) return false;
  const auto cell = worksheet_styles[section].Anchor(*cmd.target);
  if (IsLookupChild(section, cell)) return false;
  if (worksheet_styles[section].InPivot(cell)) return false;
  if ((!iterative_calculation && cmd.operation != Aggregate::kUnevaluated && (cmd.arguments.empty() ? cmd.range.Contains(cell) :
       AnyReference(cmd, [&](const SheetCommand::RangeArgument& ref) {
         return ref.sheet == section && ref.cells.Contains(cell);
       }, ReferenceUse::kValue))) || worksheet_styles[section].Hidden(cell)) return false;
  for (const auto& range : reserved_cells[section])
    if (range.Contains(cell)) return false;
  const auto key = std::tuple(section, cell.row, cell.column);
  const auto pos = std::ranges::lower_bound(blocks, key, {}, [](const Block& b) {
    return std::tuple(b.section, b.row, b.column);
  });
  if (pos != blocks.end() && std::tuple(pos->section, pos->row, pos->column) == key) return pos->editable;
  const auto& styles = worksheet_styles[section];
  auto scalar = styles.scalars->find(cell);
  return (blocks.size() < kMaxDocumentBlocks || (transient_blank_ && cmd.operation == Aggregate::kUnevaluated && cmd.expression.empty())) && CanEditCell(section, cell, scalar == styles.scalars->end() ? styles.At(cell) : scalar->second.style);
}

std::optional<size_t> OfficeDocument::WriteFormula(size_t section, const SheetCommand& cmd) {
  if (!CanWriteFormula(section, cmd)) return {};
  auto cell = worksheet_styles[section].Anchor(*cmd.target);
  auto pos = std::ranges::lower_bound(blocks, std::tuple(section, cell.row, cell.column), {},
      [](const Block& b) { return std::tuple(b.section, b.row, b.column); });
  const size_t index = pos - blocks.begin();
  Change change{{index, gfx::Range(0)}, {index, gfx::Range(0)}, {}, {}};
  change.sheet_structure = true;
  change.first_block = index;
  Block result;
  if (pos != blocks.end() && pos->section == section && pos->row == cell.row && pos->column == cell.column) {
    result = *pos;
    change.old_paragraphs.push_back(result);
  } else {
    const auto& styles = worksheet_styles[section];
    auto scalar = styles.scalars->find(cell);
    result.cell_style = scalar == styles.scalars->end() ? styles.At(cell) : scalar->second.style;
    result.section = section;
    result.row = cell.row;
    result.column = cell.column;
    result.source_index = next_cell_id_++;
    result.caption = base::ASCIIToUTF16(cell.Name());
  }
  // Iterative formulas must see the newly installed formula at their own address.
  auto value = iterative_calculation ? Calculation{} : Evaluate(section, cmd);
  ApplyFormulaNumberFormat(result, cmd);
  result.shared_formula_id.reset();
  result.sheet_formula = SheetFormula{section, cmd, {}, next_revision_ + 1};
  result.sheet_formula->command.target = cell;
  result.sheet_value = SheetValue::kFormula;
  result.editable = false;
  result.original_formula_value.reset();
  result.runs.clear();
  result.formula_text = worksheet_styles[section].protected_contents && cell_styles[result.cell_style].hidden
      ? std::u16string() : base::UTF8ToUTF16("=" + cmd.Formula());
  result.calculate_always = result.date_cache = false;
  result.runs.emplace_back();
  auto cache_value = [](Block& block, const Calculation& value) {
    block.sheet_formula->cached_result = value;
    block.boolean_cell = value && std::holds_alternative<bool>(value->value);
    block.string_cache = value && std::holds_alternative<std::u16string>(value->value);
    block.error_cache = value && std::holds_alternative<std::string>(value->value);
    block.numeric_cache = value && value->Number().has_value();
    block.formula_cache = value.has_value();
    block.runs.front().text = value ? base::UTF8ToUTF16(value->Serialize()) : std::u16string();
  };
  cache_value(result, value);
  change.new_paragraphs.push_back(std::move(result));
  ReplaceParagraphs(index, change.old_paragraphs.size(), change.new_paragraphs);
  Record(std::move(change));
  if (iterative_calculation) {
    FormulaResults results;
    size_t visits = 0;
    auto updated = EvaluateSheetFormula(section, blocks[index].sheet_formula->command, results, visits, true);
    cache_value(blocks[index], updated);
    cache_value(history_[position_ - 1].new_paragraphs.front(), updated);
  }
  return index;
}
}  // namespace croffice
