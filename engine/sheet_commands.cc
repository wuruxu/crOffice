#include "crOffice/engine/sheet_commands.h"

#include "third_party/re2/src/re2/re2.h"
#include "base/i18n/rtl.h"
#include "third_party/icu/source/common/unicode/normalizer2.h"
#include "third_party/icu/source/common/unicode/uchar.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iterator>
#include <tuple>

#include "base/strings/string_number_conversions.h"
#include "base/time/time.h"
#include "base/command_line.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/i18n/case_conversion.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "crOffice/office_document.h"
#include "crOffice/engine/model.h"

namespace croffice {
namespace {
thread_local uint64_t lookup_scans = 0, lookup_blocks_scanned = 0;
thread_local uint64_t formula_parses = 0;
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
  for (size_t i = 0; i < formula.size();) {
    const size_t start = i;
    const char c = formula[i++];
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
      if (use == FormulaUse::kDisplay && after < formula.size() && formula[after] == '(' &&
          base::EqualsCaseInsensitiveASCII(token, "_xlfn._xlws.FILTER")) {
        result += "FILTER";
        continue;
      }
      if (use == FormulaUse::kDisplay && after < formula.size() && formula[after] == '(' &&
          base::EqualsCaseInsensitiveASCII(token, "_xlfn.XMATCH")) {
        result += "XMATCH";
        continue;
      }
      if (use == FormulaUse::kStorage) {
        if (after < formula.size() && formula[after] == '(' && base::EqualsCaseInsensitiveASCII(token, "IFNA"))
          result += "_xlfn.IFNA";
        else if (after < formula.size() && formula[after] == '(' && base::EqualsCaseInsensitiveASCII(token, "XMATCH"))
          result += "_xlfn.XMATCH";
        else if (after < formula.size() && formula[after] == '(' && base::EqualsCaseInsensitiveASCII(token, "XLOOKUP"))
          result += "_xlfn.XLOOKUP";
        else if (after < formula.size() && formula[after] == '(' && base::EqualsCaseInsensitiveASCII(token, "FILTER"))
          result += "_xlfn._xlws.FILTER";
        else result.append(token);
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
  return result;
}
}  // namespace


base::ScopedClosureRunner ProfileSheetFormulas(const char* phase) {
  static const bool enabled = base::CommandLine::InitializedForCurrentProcess() &&
      base::CommandLine::ForCurrentProcess()->HasSwitch("profile-sheet-formulas");
  if (!enabled) return {};
  return base::ScopedClosureRunner(base::BindOnce([](const char* phase, uint64_t parses, uint64_t evaluations,
                                                      uint64_t rule_parses, uint64_t rule_evaluations, uint64_t scans, uint64_t blocks, base::TimeTicks start) {
    LOG(INFO) << "Sheet formula profile " << phase << " parses=" << formula_parses - parses
              << " evaluations=" << formula_evaluations - evaluations
              << " conditional_parses=" << conditional_parses - rule_parses
              << " conditional_evaluations=" << conditional_evaluations - rule_evaluations
              << " lookup_scans=" << lookup_scans - scans << " lookup_blocks=" << lookup_blocks_scanned - blocks
              << " elapsed_us=" << (base::TimeTicks::Now() - start).InMicroseconds();
  }, phase, formula_parses, formula_evaluations, conditional_parses, conditional_evaluations, lookup_scans, lookup_blocks_scanned, base::TimeTicks::Now()));
}

std::string CopyColumnFormula(std::string_view expression, CellAddress origin, CellAddress target) {
  return RewriteFormula(expression, origin, target, FormulaUse::kCopy);
}

std::u16string DisplayCellFormula(std::string_view expression) {
  // Most ordinary formulas can keep their original spelling verbatim.
  if (expression.find('_') == expression.npos) return u"=" + base::UTF8ToUTF16(expression);
  const auto lower = base::ToLowerASCII(expression);
  if (!lower.contains("_xlfn.anchorarray(") && !lower.contains("_xlfn._xlws.filter"))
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
        std::ranges::any_of(styles.merges, overlaps) || std::ranges::any_of(reserved_cells[sheet], overlaps) ||
        std::ranges::any_of(styles.pivots, [&](const auto& p) { return overlaps(p.result); })) return nullptr;
    if (table.totals) {
      auto note = styles.notes.lower_bound({row - 1, table.range.first.column});
      if (note != styles.notes.end() && note->first.row == row - 1 && table.range.Contains(note->first)) return nullptr;
    }
    return &table;
  }
  return nullptr;
}

std::optional<CellAddress> CellAddress::Parse(std::string_view text, bool allow_lowercase) {
  int column = 0, row = 0;
  size_t n = 0;
  while (n < text.size() && base::IsAsciiAlpha(text[n])) {
    if (n == 3 || (!allow_lowercase && base::IsAsciiLower(text[n]))) return {};
    column = column * 26 + base::ToUpperASCII(text[n++]) - 'A' + 1;
  }
  text.remove_prefix(n);
  if (!column || column > 16384 || text.empty() || text.front() == '0') return {};
  for (char digit : text) {
    if (!base::IsAsciiDigit(digit)) return {};
    row = row * 10 + digit - '0';
    if (row > 1048576) return {};
  }
  return CellAddress{row, column - 1};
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
  if (operation == Aggregate::kRow || operation == Aggregate::kColumn) {
    if (arguments.empty()) return false;
    const auto* ref = std::get_if<RangeArgument>(&arguments.front());
    return ref ? ref->spill_anchor || (operation == Aggregate::kRow ? ref->cells.Height() : ref->cells.Width()) > 1 :
                 std::holds_alternative<Subexpression>(arguments.front());
  }
  if (operation == Aggregate::kFilter || operation == Aggregate::kIndex || operation == Aggregate::kXLookup)
    return true;
  if (operation != Aggregate::kArithmetic && operation != Aggregate::kIfError) return false;
  for (const auto& arg : arguments) {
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
    case Aggregate::kAnd:
    case Aggregate::kOr:
    case Aggregate::kLen:
    case Aggregate::kXLookup:
    case Aggregate::kIndex:
    case Aggregate::kXMatch:
    case Aggregate::kMatch:
    case Aggregate::kFilter:
    case Aggregate::kHLookup:
    case Aggregate::kVLookup:
    case Aggregate::kColumn:
    case Aggregate::kRow:
    case Aggregate::kIndirect:
    case Aggregate::kToday:
    case Aggregate::kDay:
    case Aggregate::kDate:
    case Aggregate::kMonth:
    case Aggregate::kYear:
    case Aggregate::kLeft:
    case Aggregate::kRight:
    case Aggregate::kMid:
    case Aggregate::kReplace:
    case Aggregate::kSearch:
    case Aggregate::kFind:
    case Aggregate::kHyperlink:
    case Aggregate::kTrim:
    case Aggregate::kIsBlank:
    case Aggregate::kIsNumber:
    case Aggregate::kIsText:
    case Aggregate::kIsError:
    case Aggregate::kIsNa:
    case Aggregate::kNot:
    case Aggregate::kSubtotal:
    case Aggregate::kIf:
    case Aggregate::kCountIf:
    case Aggregate::kCountBlank:
    case Aggregate::kAverageIf:
    case Aggregate::kAverageIfs:
    case Aggregate::kCountIfs:
    case Aggregate::kSumIfs:
    case Aggregate::kSumIf:
    case Aggregate::kMod:
    case Aggregate::kRound:
    case Aggregate::kIfNa:
    case Aggregate::kIfError:
    case Aggregate::kArithmetic:
    case Aggregate::kUnevaluated: return expression;
    case Aggregate::kSum: function = "SUM"; break;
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
  if (manual_calculation) return true;
  if (cell.calculate_always) return false;
  if (cell.sheet_formula) return cell.sheet_formula->revision == CellValueRevision();
  return calculation_complete && !worksheet_styles[cell.section].recalc_on_load &&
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

// Expand a 3-D aggregate into the same per-sheet ranges the evaluator and
// dependency index already consume. Workbook order includes hidden sheets.
bool AppendSheetSpan(SheetCommand& call, std::string_view text, const OfficeDocument& doc, bool copy_references) {
  const auto op = call.operation;
  if (op != Aggregate::kSum && op != Aggregate::kAverage && op != Aggregate::kCount &&
      op != Aggregate::kCountA && op != Aggregate::kMin && op != Aggregate::kMax) return false;
  const auto bang = text.rfind('!');
  if (bang == text.npos || text.find(':') >= bang) return false;
  auto qualifier = text.substr(0, bang);
  if (qualifier.starts_with('\'') && qualifier.ends_with('\'') && !qualifier.contains("':'")) {
    qualifier.remove_prefix(1);
    qualifier.remove_suffix(1);
  }
  auto find_sheet = [&](std::string_view value) {
    if (value.size() >= 2 && value.front() == '\'' && value.back() == '\'') {
      value.remove_prefix(1);
      value.remove_suffix(1);
    }
    std::string name(value);
    base::ReplaceSubstringsAfterOffset(&name, 0, "''", "'");
    return doc.sheet_by_name.find(base::i18n::FoldCase(base::UTF8ToUTF16(name)));
  };
  const auto colon = qualifier.find(':');
  const auto first = find_sheet(qualifier.substr(0, colon));
  const auto last = find_sheet(qualifier.substr(colon + 1));
  unsigned char axes = 0;
  auto range = FunctionRange(text.substr(bang + 1), copy_references ? &axes : nullptr);
  if (!range || first == doc.sheet_by_name.end() || last == doc.sheet_by_name.end()) return false;
  const auto [lo, hi] = std::minmax(first->second, last->second);
  if (hi - lo + 1 > kMaxDocumentBlocks - call.arguments.size()) return false;
  std::vector<size_t> members;
  for (const auto& entry : doc.sheet_by_name)
    if (entry.second >= lo && entry.second <= hi) members.push_back(entry.second);
  std::ranges::sort(members);
  for (size_t section : members)
    call.arguments.emplace_back(SheetCommand::RangeArgument{section, *range, 0, false, false, axes});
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

bool IsTypePredicate(Aggregate op) {
  return op == Aggregate::kIsBlank || op == Aggregate::kIsNumber || op == Aggregate::kIsText ||
         op == Aggregate::kIsError || op == Aggregate::kIsNa;
}

std::optional<Aggregate> FunctionName(std::string_view name) {
  for (auto [text, op] : {std::pair{"SUM", Aggregate::kSum}, {"AVERAGE", Aggregate::kAverage},
                          {"COUNTA", Aggregate::kCountA}, {"COUNT", Aggregate::kCount}, {"MIN", Aggregate::kMin}, {"MAX", Aggregate::kMax},
                          {"INDEX", Aggregate::kIndex}, {"MATCH", Aggregate::kMatch}, {"XMATCH", Aggregate::kXMatch}, {"_xlfn.XMATCH", Aggregate::kXMatch}, {"FILTER", Aggregate::kFilter},
                          {"_xlfn._xlws.FILTER", Aggregate::kFilter}, {"HLOOKUP", Aggregate::kHLookup}, {"VLOOKUP", Aggregate::kVLookup}, {"XLOOKUP", Aggregate::kXLookup}, {"_xlfn.XLOOKUP", Aggregate::kXLookup}, {"ROW", Aggregate::kRow}, {"COLUMN", Aggregate::kColumn}, {"INDIRECT", Aggregate::kIndirect},
                          {"TODAY", Aggregate::kToday}, {"DATE", Aggregate::kDate}, {"DAY", Aggregate::kDay}, {"MONTH", Aggregate::kMonth}, {"YEAR", Aggregate::kYear},
                          {"LEFT", Aggregate::kLeft}, {"RIGHT", Aggregate::kRight}, {"MID", Aggregate::kMid}, {"REPLACE", Aggregate::kReplace}, {"FIND", Aggregate::kFind}, {"SEARCH", Aggregate::kSearch}, {"HYPERLINK", Aggregate::kHyperlink}, {"LEN", Aggregate::kLen}, {"TRIM", Aggregate::kTrim}, {"MOD", Aggregate::kMod}, {"ROUND", Aggregate::kRound}, {"COUNTBLANK", Aggregate::kCountBlank}, {"AVERAGEIFS", Aggregate::kAverageIfs},
                          {"AVERAGEIF", Aggregate::kAverageIf}, {"COUNTIF", Aggregate::kCountIf}, {"SUMIF", Aggregate::kSumIf},
                          {"SUBTOTAL", Aggregate::kSubtotal}, {"COUNTIFS", Aggregate::kCountIfs}, {"SUMIFS", Aggregate::kSumIfs},
                          {"IFNA", Aggregate::kIfNa}, {"_xlfn.IFNA", Aggregate::kIfNa},
                          {"ISBLANK", Aggregate::kIsBlank}, {"ISNUMBER", Aggregate::kIsNumber}, {"ISTEXT", Aggregate::kIsText},
                          {"ISERROR", Aggregate::kIsError}, {"ISNA", Aggregate::kIsNa}, {"AND", Aggregate::kAnd}, {"OR", Aggregate::kOr}, {"NOT", Aggregate::kNot},
                          {"IF", Aggregate::kIf}, {"IFERROR", Aggregate::kIfError}})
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

SheetCommand::Subexpression MakeFormulaNode(SheetCommand node) {
  node.needs_reference_origin = node.operation == Aggregate::kIndirect || (node.operation == Aggregate::kColumn && node.arguments.empty()) || !node.current_row_arguments.empty() ||
      std::ranges::any_of(node.arguments, [](const auto& arg) {
        if (const auto* range = std::get_if<SheetCommand::RangeArgument>(&arg)) return range->current_table_row || range->relative_axes;
        const auto* child = std::get_if<SheetCommand::Subexpression>(&arg);
        return child && (*child)->needs_reference_origin;
      });
  return std::make_shared<SheetCommand>(std::move(node));
}

struct NamedFormulaExpansion {
  std::set<const std::string*> active;
  size_t remaining = 65536;
};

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
        static constexpr std::string_view errors[] = {"#DIV/0!", "#N/A", "#VALUE!", "#REF!", "#NUM!", "#NAME?", "#NULL!", "#CALC!", "#SPILL!"};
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
  if (!names && !doc.defined_expressions.empty()) names = &root_names.emplace();
  SheetCommand command{Aggregate::kArithmetic, {}, {}, std::string(expression)};
  auto input = expression;
  auto spaces = [&] { input = base::TrimWhitespaceASCII(input, base::TRIM_LEADING); };
  auto name_char = [](char c) {
    return base::IsAsciiAlpha(c) || base::IsAsciiDigit(c) || c == '$' || c == '_' || c == '.' || c == '\\' ||
           static_cast<unsigned char>(c) >= 128;
  };
  auto operand = [&](int depth) -> bool {
    if (input.starts_with('#')) {
      for (std::string_view code : {"#DIV/0!", "#N/A", "#VALUE!", "#REF!", "#NUM!", "#NAME?", "#NULL!", "#CALC!", "#SPILL!"}) {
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
      auto function = FunctionName(input.substr(0, end));
      if (!function) return false;
      SheetCommand call{*function, {}, {}, {}};
      const bool axis_function = *function == Aggregate::kRow || *function == Aggregate::kColumn;
      if (*function == Aggregate::kIndirect || axis_function) call.reference_origin = origin;
      suffix.remove_prefix(1);
      suffix = base::TrimWhitespaceASCII(suffix, base::TRIM_LEADING);
      if (*function == Aggregate::kToday || (axis_function && suffix.starts_with(')'))) {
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
        const bool find_text = *function == Aggregate::kFind || *function == Aggregate::kSearch;
        const bool edge = *function == Aggregate::kLeft || *function == Aggregate::kRight;
        const bool hyperlink = *function == Aggregate::kHyperlink;
        const size_t text_arity = edge || hyperlink ? 2 : *function == Aggregate::kMid ? 3 : *function == Aggregate::kReplace ? 4 : 0;
        const bool conditional = *function == Aggregate::kMod || *function == Aggregate::kRound || *function == Aggregate::kIf || *function == Aggregate::kIfError || *function == Aggregate::kIfNa;
        const bool xlookup = *function == Aggregate::kXLookup;
        if (xlookup && call.arguments.size() >= 6) return false;
        const bool xmatch = *function == Aggregate::kXMatch;
        const bool position_lookup = xmatch || *function == Aggregate::kMatch;
        const bool optional_lookup_arg = (xlookup && (call.arguments.empty() || call.arguments.size() >= 3)) ||
                                         (xmatch && call.arguments.size() >= 2);
        if (xlookup && call.arguments.empty()) call.omitted_lookup_value = part.empty();
        if (part.empty() && xlookup && call.arguments.size() == 3) call.omitted_lookup_fallback = true;
        if (part.empty() && !optional_lookup_arg && !conditional && *function != Aggregate::kDate && !(edge && call.arguments.size() == 1) &&
            !(*function == Aggregate::kIndex && call.arguments.size() == 1 && c == ',')) return false;
        auto ref = part;
        size_t source_sheet = sheet;
        if (auto bang = ref.rfind('!'); bang != ref.npos) {
          auto sheet_name = std::string(ref.substr(0, bang));
          if (sheet_name.size() > 1 && sheet_name.front() == '\'' && sheet_name.back() == '\'') {
            sheet_name = sheet_name.substr(1, sheet_name.size() - 2);
            base::ReplaceSubstringsAfterOffset(&sheet_name, 0, "''", "'");
          }
          auto found = doc.sheet_by_name.find(base::i18n::FoldCase(base::UTF8ToUTF16(sheet_name)));
          if (found != doc.sheet_by_name.end()) { source_sheet = found->second; ref.remove_prefix(bang + 1); }
        }
        const bool criteria = *function == Aggregate::kCountIf || *function == Aggregate::kSumIf || *function == Aggregate::kAverageIf;
        if (criteria && call.arguments.size() >= (*function == Aggregate::kCountIf ? 2u : 3u)) return false;
        const bool multiple = *function == Aggregate::kAverageIfs || *function == Aggregate::kSumIfs || *function == Aggregate::kCountIfs;
        const size_t first_pair = multiple && *function != Aggregate::kCountIfs ? 1 : 0;
        const size_t index = call.arguments.size();
        const bool criterion = multiple ? index > first_pair && (index - first_pair) % 2 : criteria && index == 1;
        const bool lookup = *function == Aggregate::kVLookup || *function == Aggregate::kHLookup;
        const bool indirect = *function == Aggregate::kIndirect;
        if ((lookup && index >= 4) || (indirect && index >= 2)) return false;
        const bool subtotal = *function == Aggregate::kSubtotal;
        const bool unary = *function == Aggregate::kDay || *function == Aggregate::kMonth || *function == Aggregate::kYear || *function == Aggregate::kNot || *function == Aggregate::kLen || *function == Aggregate::kTrim || IsTypePredicate(*function);
        const bool date = *function == Aggregate::kDate;
        if (date && (index > 2 || (c == ')' && index != 2))) return false;
        if (unary && c != ')') return false;
        const bool indexed = *function == Aggregate::kIndex || position_lookup || *function == Aggregate::kFilter;
        if (indexed && (index > (xmatch ? 3u : 2u) || (c == ')' && index < 1))) return false;
        const bool scalar_index = (*function == Aggregate::kIndex && index > 0) ||
            (position_lookup && index != 1) || (*function == Aggregate::kFilter && index == 2);
        unsigned char axes = 0;
        if (lookup && index == 1 && part.starts_with('{')) {
          auto array = ReadArrayConstant(part);
          if (!array) return false;
          call.arguments.emplace_back(std::move(array));
        } else if (date || scalar_index || (xlookup && (index == 0 || index >= 3)) || (lookup && index != 1) || indirect || text_arity || find_text || conditional || criterion || unary || (subtotal && !index)) {
          if (text_arity && index >= text_arity) return false;
          if (find_text && index >= 3) return false;
          if (conditional && call.arguments.size() >= (*function == Aggregate::kIf ? 3u : 2u)) return false;
          auto arg = ParseExpression(part.empty() ? ((xlookup && index == 5) || (xmatch && index == 3) ? "1" : "0") : part, doc, sheet, true, depth + 1, origin, false, false, reusable, copy_references, names);
          if (!arg) return false;
          call.arguments.emplace_back(MakeFormulaNode(std::move(*arg)));
        } else if (auto range = FunctionRange(ref, copy_references ? &axes : nullptr))
          call.arguments.emplace_back(SheetCommand::RangeArgument{source_sheet, *range, 0, false, false, axes});
        else if (!AppendSheetSpan(call, part, doc, copy_references)) {
          auto arg = ParseExpression(part, doc, sheet, true, depth + 1, origin, true,
                                     *function == Aggregate::kFilter && index == 1, reusable, copy_references, names);
          if (!arg) return false;
          if (arg->arguments.size() == 1) {
            if (!arg->current_row_arguments.empty()) call.current_row_arguments.push_back(call.arguments.size());
            call.arguments.push_back(std::move(arg->arguments.front()));
          } else call.arguments.emplace_back(MakeFormulaNode(std::move(*arg)));
        }
        const bool requires_range = (subtotal && index) || (multiple && !criterion) || (criteria && !criterion) ||
                                    *function == Aggregate::kCountBlank || (lookup && index == 1) ||
                                    (*function == Aggregate::kIndex && index == 0) || (position_lookup && index == 1) ||
                                    (*function == Aggregate::kFilter && index == 0) || (xlookup && (index == 1 || index == 2));
        const auto* error = std::get_if<SheetCommand::ErrorLiteral>(&call.arguments.back());
        if (requires_range && error && !reference_error) reference_error = *error;
        if (!error && ((subtotal && index) || (multiple && !criterion) || *function == Aggregate::kCountBlank) &&
            !std::holds_alternative<SheetCommand::RangeArgument>(call.arguments.back())) return false;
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
          if (!expression || (*expression)->operation != Aggregate::kIndirect) return false;
        }
        if (c == ')') {
          if ((xlookup || lookup) && call.arguments.size() < 3) return false;
          if (text_arity && !edge && !hyperlink && call.arguments.size() != text_arity) return false;
          if (multiple && (index < first_pair + 1 || !criterion)) return false;
          if ((find_text || conditional || criteria || subtotal) && call.arguments.size() < 2) return false;
          if (reference_error) {
            command.arguments.emplace_back(std::move(*reference_error));
            input = suffix.substr(i + 1);
            return true;
          }
          if (criteria) {
            auto* criteria_range = std::get_if<SheetCommand::RangeArgument>(&call.arguments.front());
            if (!criteria_range) return false;
            if (call.arguments.size() == 3) {
              auto* sum = std::get_if<SheetCommand::RangeArgument>(&call.arguments.back());
              if (!sum) return false;
              if (reusable && (sum->current_table_row || criteria_range->current_table_row || sum->relative_axes || criteria_range->relative_axes)) reusable->last.row = 0;
              sum->cells.last = {sum->cells.first.row + criteria_range->cells.last.row - criteria_range->cells.first.row,
                                 sum->cells.first.column + criteria_range->cells.last.column - criteria_range->cells.first.column};
              if (!sum->cells.IsValid()) return false;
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
      auto it = doc.sheet_by_name.find(base::i18n::FoldCase(base::UTF8ToUTF16(name)));
      if (it == doc.sheet_by_name.end()) return false;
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
        const size_t start = ++end;
        while (end < input.size() && name_char(input[end])) ++end;
        auto last = CellBoundReference::Parse(input.substr(start, end - start));
        if (!last || !CellRange{ref->address, last->address}.IsValid()) return false;
        command.arguments.emplace_back(SheetCommand::RangeArgument{source, {ref->address, last->address}, 0, false, false, axes(*last)});
        input.remove_prefix(end);
        return true;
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
    else if (name_status == OfficeDocument::NameStatus::kMissing && !token.empty() && token.find('$') == token.npos &&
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
  if (result.operation == Aggregate::kIndirect || result.operation == Aggregate::kColumn) result.reference_origin = target;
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

bool ContainsFunction(const SheetCommand& command, Aggregate function) {
  if (command.operation == function) return true;
  for (const auto& arg : command.arguments)
    if (auto* child = std::get_if<SheetCommand::Subexpression>(&arg); child && ContainsFunction(**child, function)) return true;
  return false;
}

bool AnyReference(const SheetCommand& command, base::FunctionRef<bool(const SheetCommand::RangeArgument&)> matches,
                  bool address_only = false) {
  for (size_t i = 0; i < command.arguments.size(); ++i) {
    const auto& arg = command.arguments[i];
    // ROW uses the address returned by INDEX. The index arguments still read values.
    const bool address = command.operation == Aggregate::kRow || command.operation == Aggregate::kColumn || (address_only &&
        ((command.operation == Aggregate::kIndex && i == 0) ||
         (command.operation == Aggregate::kArithmetic && command.arguments.size() == 1)));
    if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg); ref && (!address || ref->spill_anchor) && matches(*ref)) return true;
    if (auto* nested = std::get_if<SheetCommand::Subexpression>(&arg); nested && AnyReference(**nested, matches, address)) return true;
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
  if (found == defined_ranges.end()) found = defined_ranges.find({SIZE_MAX, folded});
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
        })) {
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
  if (CellValueRevision() == 0 && cell.HasStoredFormula()) {
    auto it = opened_formula_results_.find(cell.source_index);
    if (it != opened_formula_results_.end() && it->second) return &*it->second;
  }
  return nullptr;
}

Calculation OfficeDocument::CalculatedValue(const Block& cell) const {
  RefreshLookupArrays();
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
  // Share dependency values and exact-match lookup columns between repaints
  // until an edit, undo, redo, or explicit recalculation starts a new cycle.
  if (displayed_revision_ != revision || displayed_results_.lookup_entries >= kMaxDocumentBlocks) {
    displayed_results_ = {};
    displayed_revision_ = revision;
  }
  size_t visits = 0;
  auto result = EvaluateSheetFormula(cell.section, *command, displayed_results_, visits, false);
  if (result) displayed_results_.cells.insert_or_assign(key, result);
  return result;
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

void OfficeDocument::IndexFormulaDependencies() {
  auto index = std::make_unique<DependencyIndex>();
  size_t edges = 0;
  for (const auto& cell : blocks) {
    if (!cell.HasStoredFormula()) continue;
    const FormulaCell target{cell.section, {cell.row, cell.column}};
    const auto command = CellCommand(cell);
    const bool volatile_formula = command && (ContainsFunction(*command, Aggregate::kToday) ||
                                              ContainsFunction(*command, Aggregate::kIndirect));
    index->volatile_on_open |= volatile_formula;
    if (!command || !cell.formula_cache || !calculation_complete || worksheet_styles[cell.section].recalc_on_load ||
        cell.calculate_always || volatile_formula) index->always.insert(target);
    if (!command) continue;
    auto add = [&](size_t sheet, const CellRange& range) {
      auto& users = range.first == range.last ? index->direct[{sheet, range.first}] :
                                               index->ranges[sheet][{range.first, range.last}];
      if (users.empty() || users.back() != target) { users.push_back(target); ++edges; }
    };
    if (command->arguments.empty()) add(cell.section, command->range);
    AnyReference(*command, [&](const SheetCommand::RangeArgument& ref) {
      add(ref.sheet, ref.cells);
      return false;
    });
    if (edges > 4 * kMaxDocumentBlocks) return;
  }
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
    if (!edit.added_worksheet.empty()) return false;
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
  size_t comparisons = 0;
  for (size_t i = 0; i < pending.size(); ++i) {
    const auto [sheet, address] = pending[i];
    auto direct = dependencies_->direct.find({sheet, address});
    if (direct != dependencies_->direct.end()) for (const auto& user : direct->second) mark(user);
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
  if (!dependencies_ || script_revision_) return true;
  if (dirty_revision_ != CellValueRevision()) {
    dirty_revision_ = CellValueRevision();
    all_formulas_dirty_ = !CollectDirtyFormulas(0, dirty_formulas_);
  }
  return all_formulas_dirty_ || dirty_formulas_.contains({cell.section, {cell.row, cell.column}});
}

void OfficeDocument::RecalculateOnOpen() {
  auto profile = ProfileSheetFormulas("open-recalculation");
  IndexFormulaDependencies();
  const bool full = !manual_calculation && (!calculation_complete ||
      std::ranges::any_of(worksheet_styles, &WorksheetStyles::recalc_on_load));
  // Recompute spill producers with their precedents once, before scalar dependents.
  RefreshLookupArrays(full);
  if (manual_calculation) return;
  if (full) CalculateWorkbook(true, true);
  else if (dependencies_ && dependencies_->volatile_on_open) CalculateWorkbook(false);
  else if (std::ranges::any_of(blocks, [](const Block& cell) { return cell.calculate_always; }))
    CalculateWorkbook(true);
  else if (!dependencies_) CalculateWorkbook(false, true);
}

void OfficeDocument::RecalculateWorkbook(bool full) {
  auto previous = std::move(lookup_cells_);
  RefreshLookupArrays(true);
  if (previous != lookup_cells_) ++calculation_generation_;
  dirty_revision_.reset();
  CalculateWorkbook(false, full);
}

void OfficeDocument::CalculateWorkbook(bool opening, bool full) {
  const bool always_only = opening && !full;
  // A sheet-level request includes users of its formulas on other sheets.
  const bool sheet_request = opening && full && calculation_complete && dependencies_ && !iterative_calculation;
  displayed_revision_.reset();
  conditional_expressions_.Clear();
  size_t section = SIZE_MAX, visits = 0;
  FormulaResults results;
  results.use_clean_caches = !opening && !full && !iterative_calculation && dependencies_ != nullptr;
  if (results.use_clean_caches && last_calculation_) {
    const auto [prior, revision] = *last_calculation_;
    std::set<FormulaCell> dirty;
    if (prior <= position_ && (!prior || history_[prior - 1].cell_value_revision == revision) &&
        CollectDirtyFormulas(prior, dirty)) {
      for (const auto& cell : blocks) {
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
  for (const auto& cell : blocks) {
    if ((always_only && !cell.calculate_always) || (!opening && sheet_locked[cell.section])) continue;
    if ((sheet_request || results.use_clean_caches) && cell.HasStoredFormula() && !FormulaNeedsCalculation(cell)) continue;
    auto command = CellCommand(cell);
    if (!command || command->operation == Aggregate::kUnevaluated) {
      if (always_only) opened_formula_results_.try_emplace(cell.source_index);
      continue;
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
      continue;
    }
    if (!entry->second) continue;
    const auto* held = HeldResult(cell, *command);
    auto previous = held ? Calculation(*held) : OriginalResult(cell);
    if (previous != entry->second) ++calculation_generation_;
    // A package action can change source values outside the cell edit history.
    // Its corrected result must take precedence over the imported cache.
    if (full && dependencies_ && entry->second != OriginalResult(cell))
      dependencies_->always.emplace(section, CellAddress{cell.row, cell.column});
    held_calculations_.insert_or_assign({cell.source_index, command->Formula()},
                                        HeldCalculation{*entry->second, CellValueRevision()});
  }
  if (!always_only) {
    if (full) dirty_revision_.reset();
    last_calculation_.emplace(position_, CellValueRevision());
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
      if (ContainsFunction(*command, Aggregate::kIndirect)) changed_sheets.insert(cell.section);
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
FormulaResult RoundDecimal(double value, double digits) {
  if (!value || digits < -309) return FormulaResult{0.0};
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
  if (keep < 0) return FormulaResult{0.0};
  if (keep >= static_cast<int>(decimal.size())) return FormulaResult{value};
  const bool up = decimal[keep] >= '5';
  decimal.resize(keep);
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
    for (auto code : {"#DIV/0!", "#N/A", "#VALUE!", "#REF!", "#NUM!", "#NAME?", "#NULL!", "#CALC!", "#SPILL!"}) {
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

std::string_view ApplyOperator(SheetCommand::Operator op, std::vector<SheetOperand>& operands) {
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

}  // namespace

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

bool OfficeDocument::UpdateFilterBounds(size_t sheet, CellRange range, AutoFilterColumn& filter) const {
  if (filter.kind == AutoFilterColumn::kDynamicInterval) {
    using namespace std::chrono;
    base::Time::Exploded local;
    base::Time::Now().LocalExplode(&local);
    const year_month_day date = year(local.year) / local.month / local.day_of_month;
    const sys_days today(date);
    const auto& type = filter.dynamic_type;
    const int shift = type.starts_with("last") || type == "yesterday" ? -1 :
                      type.starts_with("next") || type == "tomorrow" ? 1 : 0;
    sys_days start, end;
    if (type.ends_with("Week")) {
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
    filter.threshold = serial(start);
    filter.upper_bound = serial(end);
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
    if (results.pending_spills.empty()) return false;
    auto [input, added] = results.spill_input_bounds.try_emplace(sheet, range);
    if (!added) {
      auto& bounds = input->second;
      bounds.first.row = std::min(bounds.first.row, range.first.row);
      bounds.first.column = std::min(bounds.first.column, range.first.column);
      bounds.last.row = std::max(bounds.last.row, range.last.row);
      bounds.last.column = std::max(bounds.last.column, range.last.column);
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
  auto evaluate = [&](auto& self, size_t current_sheet, const SheetCommand& cmd, size_t depth,
                      bool blank_as_text = false, bool* was_blank = nullptr,
                      DocumentEdits::LookupArray* array = nullptr,
                      std::optional<SheetCommand::RangeArgument>* reference_result = nullptr, std::string* link = nullptr) -> Calculation {
    if (circular || results.required_spill) return {};
    if (deferred || depth > 128 || cmd.operation == Aggregate::kUnevaluated || !cmd.range.IsValid()) return {};
    if (!results.pending_spills.empty()) {
      for (const auto& arg : cmd.arguments) {
        auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg);
        if (!ref) continue;
        const bool address_only = cmd.operation == Aggregate::kRow || cmd.operation == Aggregate::kColumn ||
            (reference_result && cmd.operation == Aggregate::kIndex && &arg == &cmd.arguments.front());
        if ((!address_only || ref->spill_anchor) && wait_for_spill(ref->sheet, ref->cells)) return {};
      }
    }
    auto resolve_spill = [&](SheetCommand::RangeArgument& range, Calculation& failure) {
      const auto anchor = std::pair(range.sheet, range.cells.first);
      if (range.sheet < worksheet_styles.size() && worksheet_styles[range.sheet].fixed_axis_arrays.contains(anchor.second)) {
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
        else range.cells.last = it->second.AddressAt(anchor.second, static_cast<int>(values.size() - 1));
        return !failure;
      }
      if (range.sheet < worksheet_styles.size()) {
        const auto& styles = worksheet_styles[range.sheet];
        if (auto stored = styles.lookup_arrays.find(anchor.second); stored != styles.lookup_arrays.end()) {
          range.cells = stored->second;
          return true;
        }
        if (auto saved = styles.cached_dynamic_ranges.find(anchor.second); saved != styles.cached_dynamic_ranges.end()) {
          if (!manual_calculation && (!calculation_complete || styles.recalc_on_load || CellValueRevision())) return false;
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
        if (range && range->spill_anchor && !resolve_spill(*range, failure)) return failure;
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
    auto scalar_argument = [&](size_t index) -> Calculation {
      if (index >= cmd.arguments.size()) return {};
      const auto* item = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[index]);
      return item ? self(self, current_sheet, **item, depth + 1) : Calculation{};
    };
    auto read_cell = [&](size_t sheet, CellAddress address, bool as_text = false, bool* blank = nullptr) {
      SheetCommand ref{Aggregate::kArithmetic, {}, {}, {}};
      ref.arguments.emplace_back(SheetCommand::RangeArgument{sheet, {address, address}});
      return self(self, sheet, ref, depth + 1, as_text, blank);
    };
    auto as_literal = [](const FormulaResult& entry) -> SheetCommand::Argument {
      if (auto* n = std::get_if<double>(&entry.value)) return *n;
      if (auto* b = std::get_if<bool>(&entry.value)) return *b;
      if (auto* text = std::get_if<std::u16string>(&entry.value)) return base::UTF16ToUTF8(*text);
      return SheetCommand::ErrorLiteral{std::get<std::string>(entry.value)};
    };
    // Apply the ordinary scalar expression to each position. Keep individual
    // errors in the result so one invalid element does not discard its peers.
    if (array && cmd.operation == Aggregate::kArithmetic && cmd.MaySpill()) {
      SheetCommand projected = cmd;
      std::map<size_t, DocumentEdits::LookupArray> inputs;
      int width = 1, height = 1;
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        const auto& arg = cmd.arguments[i];
        if (auto* range = std::get_if<SheetCommand::RangeArgument>(&arg)) {
          width = std::max(width, range->cells.Width());
          height = std::max(height, range->cells.Height());
        } else if (auto* nested = std::get_if<SheetCommand::Subexpression>(&arg)) {
          if (cmd.arguments.size() == 1)
            return self(self, current_sheet, **nested, depth + 1, blank_as_text, was_blank, array, reference_result);
          DocumentEdits::LookupArray values;
          auto first = self(self, current_sheet, **nested, depth + 1, false, nullptr, &values);
          if (!first) return {};
          if (values.values.empty()) projected.arguments[i] = as_literal(*first);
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
          projected.arguments[index] = y < rows && x < input.columns ? as_literal(input.values[y * input.columns + x]) :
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
    if (cmd.operation == Aggregate::kToday) {
      if (results.today) return FormulaResult{*results.today};
      base::Time::Exploded local;
      base::Time::Now().LocalExplode(&local);
      using namespace std::chrono;
      sys_days today = year(local.year) / local.month / local.day_of_month;
      sys_days epoch = date1904 ? year(1904)/1/1 : year(1899)/12/31;
      results.today = (today - epoch).count() + (!date1904 && today >= sys_days(year(1900)/3/1));
      return FormulaResult{*results.today};
    }
    if (cmd.operation == Aggregate::kDate) {
      std::array<int, 3> parts;
      for (size_t i = 0; i < parts.size(); ++i) {
        auto arg = scalar_argument(i);
        if (!arg || !arg->Operand()) return arg;
        auto number = OperandNumber(*arg->Operand());
        if (!number) return FormulaResult{"#VALUE!"};
        if (!std::isfinite(*number) || *number > INT_MAX || *number < INT_MIN) return FormulaResult{"#NUM!"};
        parts[i] = static_cast<int>(*number);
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
    if (cmd.operation == Aggregate::kDay || cmd.operation == Aggregate::kMonth || cmd.operation == Aggregate::kYear) {
      auto input = scalar_argument(0);
      if (!input || !input->Operand()) return input;
      auto number = OperandNumber(*input->Operand());
      if (!number && std::holds_alternative<std::u16string>(input->value))
        number = ExcelDateSerial(base::UTF16ToUTF8(std::get<std::u16string>(input->value)), date1904);
      if (!number) return FormulaResult{"#VALUE!"};
      if (!std::isfinite(*number) || *number < 0 || *number >= (date1904 ? 2957004. : 2958466.))
        return FormulaResult{"#NUM!"};
      using namespace std::chrono;
      int day = static_cast<int>(*number);
      if (cmd.operation == Aggregate::kDay) {
        if (!date1904 && (day == 0 || day == 60)) return FormulaResult{day == 60 ? 29. : 0.};
        return FormulaResult{double(unsigned(ExcelCalendarDate(*number, date1904).day()))};
      }
      if (!date1904 && !day) return FormulaResult{cmd.operation == Aggregate::kYear ? 1900. : 1.};
      const year_month_day date{sys_days(date1904 ? year(1904)/1/1 : year(1899)/12/31) +
                                days(day - (!date1904 && day >= 60))};
      return FormulaResult{cmd.operation == Aggregate::kYear ? double(int(date.year())) : double(unsigned(date.month()))};
    }
    using IndirectReference = std::variant<Calculation, SheetCommand::RangeArgument>;
    auto indirect_reference = [&](const SheetCommand& indirect, size_t level) -> IndirectReference {
      auto argument = [&](size_t i) -> Calculation {
        if (i >= indirect.arguments.size()) return {};
        auto* expr = std::get_if<SheetCommand::Subexpression>(&indirect.arguments[i]);
        return expr ? self(self, current_sheet, **expr, level + 1) : Calculation{};
      };
      auto from = argument(0);
      if (!from || !from->Operand()) return from;
      bool use_a1 = true;
      if (indirect.arguments.size() == 2) {
        auto mode = argument(1);
        if (!mode || !mode->Operand()) return mode;
        auto a1 = LookupMode(*mode->Operand());
        if (!a1) return FormulaResult{"#VALUE!"};
        use_a1 = *a1;
      }
      std::string name = base::UTF16ToUTF8(OperandText(*from->Operand()));
      size_t sheet = current_sheet;
      std::string_view address = name;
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
      auto range = use_a1 ? FunctionRange(address) : IndirectR1C1(address, indirect.reference_origin);
      if (!range) {
        auto defined = DefinedRange(sheet, address);
        if (!defined) return FormulaResult{"#REF!"};
        range = defined->cells;
        sheet = defined->sheet;
      }
      if (!reference_result && wait_for_spill(sheet, *range)) return Calculation{};
      return SheetCommand::RangeArgument{sheet, *range};
    };
    if (cmd.operation == Aggregate::kRow || cmd.operation == Aggregate::kColumn) {
      const bool rows = cmd.operation == Aggregate::kRow;
      if (cmd.arguments.empty()) return FormulaResult{double(rows ? cmd.reference_origin.row : cmd.reference_origin.column + 1)};
      const auto& arg = cmd.arguments.front();
      std::optional<SheetCommand::RangeArgument> reference;
      if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg)) reference = *ref;
      else if (auto* error = std::get_if<SheetCommand::ErrorLiteral>(&arg)) return FormulaResult{error->code};
      else if (auto* nested = std::get_if<SheetCommand::Subexpression>(&arg)) {
        auto value = self(self, current_sheet, **nested, depth + 1, false, nullptr, nullptr, &reference);
        if (!reference && (!value || !value->Operand())) return value;
      }
      if (!reference) return FormulaResult{"#VALUE!"};
      const auto& area = reference->cells;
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
    if (cmd.operation == Aggregate::kIndirect) {
      auto ref = indirect_reference(cmd, depth);
      if (auto* error = std::get_if<Calculation>(&ref)) return *error;
      const auto& range = std::get<SheetCommand::RangeArgument>(ref);
      if (reference_result) {
        *reference_result = range;
        return {};
      }
      if (range.cells.first != range.cells.last) return FormulaResult{"#VALUE!"};
      return read_cell(range.sheet, range.cells.first, blank_as_text, was_blank);
    }
    if (cmd.operation == Aggregate::kIndex || cmd.operation == Aggregate::kFilter) {
      if (cmd.arguments.size() < 2 || cmd.arguments.size() > 3) return {};
      const auto* source = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments[0]);
      DocumentEdits::LookupArray input;
      int rows, cols;
      std::optional<SheetCommand::RangeArgument> dynamic_source;
      if (!source) {
        const auto* nested = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[0]);
        if (!nested) return {};
        auto value = self(self, current_sheet, **nested, depth + 1, false, nullptr, &input, &dynamic_source);
        if (dynamic_source) source = &*dynamic_source;
        else if (!value) return {};
        else if (input.values.empty()) {
          if (!value->Operand()) return value;
          input.values.push_back(std::move(*value));
        }
      }
      if (source) {
        if (!source->cells.IsValid()) return {};
        rows = source->cells.Height();
        cols = source->cells.Width();
      } else {
        cols = input.columns;
        rows = static_cast<int>(input.values.size()) / cols;
      }
      auto element = [&](int r, int c) -> Calculation {
        if (!source) return input.values[size_t(r) * cols + c];
        return read_cell(source->sheet, {source->cells.first.row + r, source->cells.first.column + c});
      };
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
        if (source && reference_result) {
          CellAddress start{source->cells.first.row + std::max(row - 1, 0),
                            source->cells.first.column + std::max(col - 1, 0)};
          *reference_result = SheetCommand::RangeArgument{source->sheet, {start, {start.row + height - 1, start.column + width - 1}}};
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
            else arg = as_literal(*value);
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
        for (const auto& [index, mask] : masks) predicate.arguments[index] = as_literal(mask.values[i]);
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
    if (cmd.operation == Aggregate::kXLookup || cmd.operation == Aggregate::kMatch || cmd.operation == Aggregate::kXMatch) {
      const bool xmatch = cmd.operation == Aggregate::kXMatch;
      const bool match = cmd.operation != Aggregate::kXLookup;
      if (match && (cmd.arguments.size() < 2 || cmd.arguments.size() > (xmatch ? 4u : 3u))) return {};
      if (!match && (cmd.arguments.size() < 3 || cmd.arguments.size() > 6)) return {};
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
        const auto* nested = std::get_if<SheetCommand::Subexpression>(&arg);
        if (!nested) return false;
        auto value = self(self, current_sheet, **nested, depth + 1, false, nullptr, &source.data, &source.range);
        if (results.required_spill || deferred) return false;
        if (source.range || !source.data.values.empty()) return true;
        if (!value || !value->Operand()) { failure = value; return false; }
        source.data.values.push_back(std::move(*value));
        return true;
      };
      Source lookup, returned;
      Calculation failure;
      if (!resolve(1, lookup, failure) || (!match && !resolve(2, returned, failure))) return failure;
      const Source& values = match ? lookup : returned;
      const auto* keys = lookup.range ? &*lookup.range : nullptr;
      const int rows = lookup.Rows(), cols = lookup.Columns();
      if (rows != 1 && cols != 1) return FormulaResult{"#VALUE!"};
      // The search vector fixes one dimension of the return range. The
      // matching slice may itself be an entire row or column.
      const bool column_keys = cols == 1 && rows == values.Rows();
      if (!column_keys && !(rows == 1 && cols == values.Columns())) return FormulaResult{"#VALUE!"};
      const int result_size = column_keys ? values.Columns() : values.Rows();
      if (result_size > 1 && !array && !reference_result) return {};
      auto key = scalar_argument(0);
      if (!key || !key->Operand()) return key;
      const auto needle = *key->Operand();
      double match_mode = 0, search_mode = 1;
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
      if (match_mode == 3) return {};  // Regex matching uses Excel's PCRE2 dialect.
      if (match_mode != 0 && match_mode != -1 && match_mode != 1 && match_mode != 2) return FormulaResult{"#VALUE!"};
      if (search_mode != 1 && search_mode != -1 && search_mode != 2 && search_mode != -2) return FormulaResult{"#VALUE!"};
      const bool binary = !cmd.omitted_lookup_value && std::abs(search_mode) == 2;
      if (binary && match_mode == 2) return {};
      std::unique_ptr<RE2> wildcard;
      if (const auto* text = std::get_if<std::u16string>(&needle); text && match_mode == 2)
        wildcard = ExcelWildcard(*text, true);
      auto address = [&](CellAddress first, int index) {
        return CellAddress{first.row + (cols == 1 ? index : 0), first.column + (cols == 1 ? 0 : index)};
      };
      const int length = std::max(rows, cols);
      std::vector<int> positions;
      // Whole-column references are common. A contiguous run of unstored
      // cells has one value, so only its first cell in search order matters.
      if (keys && !binary && length > 4096) {
        auto offset = [&](CellAddress cell) {
          return cols == 1 ? cell.row - keys->cells.first.row : cell.column - keys->cells.first.column;
        };
        std::vector<int> occupied;
        if (!VisitSheetCells(keys->sheet, keys->cells, [&](const Block& block) {
          occupied.push_back(offset({block.row, block.column}));
          return true;
        })) return {};
        if (pending && pending->sheet == keys->sheet && keys->cells.Contains(pending->address)) {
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
                           Calculation(lookup.data.values[index]);
        if (!cell || !cell->Operand()) return cell;
        const auto value = *cell->Operand();
        const int order = CompareOperands(value, needle);
        const auto* text = std::get_if<std::u16string>(&value);
        if (cmd.omitted_lookup_value ? blank : wildcard ? text && RE2::FullMatch(base::UTF16ToUTF8(*text), *wildcard) : order == 0) {
          found = index;
          if (!match || xmatch || match_mode == 2) break;
          closest = value;
        } else if (!cmd.omitted_lookup_value && value.index() == needle.index() && ((match_mode == -1 && order < 0) || (match_mode == 1 && order > 0)) &&
            (!closest || CompareOperands(value, *closest) * match_mode < 0 || (match && !xmatch && CompareOperands(value, *closest) == 0))) {
          closest = value;
          found = index;
        }
        if (binary ? (order < 0) == (search_mode > 0) : search_mode > 0) low = position + 1;
        else high = position - 1;
      }
      if (found >= 0) {
        if (match) return FormulaResult{double(found + 1)};
        const int row = column_keys ? found : 0, column = column_keys ? 0 : found;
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
      auto key = scalar_argument(0);
      if (!key || !key->Operand()) return key;
      const auto* table = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments[1]);
      const auto* literal = std::get_if<SheetCommand::ArrayArgument>(&cmd.arguments[1]);
      SheetCommand::RangeArgument local{};
      IndirectReference resolved;
      if (literal) {
        const auto& constant = **literal;
        local.cells = {{1, 0}, {static_cast<int>(constant.cells.size() / constant.columns), constant.columns - 1}};
        table = &local;
      } else if (!table) {
        auto* expression = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[1]);
        if (!expression || (*expression)->operation != Aggregate::kIndirect) return {};
        resolved = indirect_reference(**expression, depth + 1);
        if (auto* failure = std::get_if<Calculation>(&resolved)) return *failure;
        table = &std::get<SheetCommand::RangeArgument>(resolved);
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
      const auto needle = *key->Operand();
      std::unique_ptr<RE2> pattern;
      if (auto* text = std::get_if<std::u16string>(&needle); !approximate && text && text->find_first_of(u"*?~") != text->npos)
        pattern = ExcelWildcard(*text, true);
      CellRange keys = table->cells;
      keys.last.*across = keys.first.*across;
      // Exact lookups on a shared first row or column can reuse the prefix already scanned
      // in this calculation. Wildcards must still compare in worksheet order.
      auto fold = [](SheetOperand value) {
        if (auto* text = std::get_if<std::u16string>(&value)) *text = base::i18n::FoldCase(*text);
        return value;
      };
      auto* cache = literal || approximate || pattern ? nullptr : &results.lookups[{table->sheet, keys.first, keys.last, horizontal}];
      if (cache && cache->scanning) cache = nullptr;
      const auto wanted = fold(needle);
      auto lookup_cell = [&](CellAddress address, bool* blank = nullptr) -> Calculation {
        if (!literal) return read_cell(table->sheet, address, false, blank);
        const auto& constant = **literal;
        return constant.cells[(address.row - 1) * constant.columns + address.column];
      };
      auto result_at = [&](int position) {
        CellAddress address = table->cells.first;
        address.*along = position;
        address.*across += static_cast<int>(*index) - 1;
        return lookup_cell(address);
      };
      if (cache) {
        auto found = cache->first_match.find(wanted);
        if (found != cache->first_match.end()) return result_at(found->second);
        if (cache->last_scanned >= keys.last.*along) return FormulaResult{"#N/A"};
        keys.first.*along = std::max(keys.first.*along, cache->last_scanned + 1);
        cache->scanning = true;
      }
      int match = -1;
      Calculation failure;
      bool past_key = false;
      auto compare = [&](CellAddress address) {
        bool blank = false;
        auto value = lookup_cell(address, &blank);
        if (!value || !value->Operand()) { failure = value; return false; }
        const auto item = *value->Operand();
        if (approximate) {
          if (blank || item.index() != needle.index()) return true;
          past_key = CompareOperands(item, needle) > 0;
          if (!past_key) match = address.*along;
          return !past_key;
        }
        const auto* text = std::get_if<std::u16string>(&item);
        if (cache) {
          auto [found, inserted] = cache->first_match.try_emplace(fold(item), address.*along);
          if (inserted) ++results.lookup_entries;
          cache->last_scanned = address.*along;
          if (found->first == wanted) match = found->second;
        } else if (pattern ? text && RE2::FullMatch(base::UTF16ToUTF8(*text), *pattern) : CompareOperands(needle, item) == 0) {
          match = address.*along;
        }
        return match < 0;
      };
      bool check_pending = !literal && pending && pending->sheet == table->sheet && keys.Contains(pending->address);
      bool complete = true;
      if (literal) {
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
        if (complete) cache->last_scanned = keys.last.*along;
      }
      if (approximate && !complete && !past_key) return failure;
      if (match < 0) return complete || past_key ? Calculation(FormulaResult{"#N/A"}) : failure;
      return result_at(match);
    }
    const bool edge = cmd.operation == Aggregate::kLeft || cmd.operation == Aggregate::kRight;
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
    if (cmd.operation == Aggregate::kSearch || cmd.operation == Aggregate::kFind) {
      if (cmd.arguments.size() < 2 || cmd.arguments.size() > 3) return {};
      std::array<std::u16string, 2> text;
      double start = 1;
      for (size_t i = 0; i < cmd.arguments.size(); ++i) {
        const auto* arg = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[i]);
        if (!arg) return {};
        auto value = self(self, current_sheet, **arg, depth + 1, i < 2);
        if (!value || !value->Operand()) return value;
        if (i < 2) text[i] = OperandText(*value->Operand());
        else {
          auto number = OperandNumber(*value->Operand());
          if (!number) return FormulaResult{"#VALUE!"};
          start = *number;
        }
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
      if (!arg) return {};
      bool blank = false;
      auto result = self(self, current_sheet, **arg, depth + 1, false, &blank);
      if (!result) return {};
      if (cmd.operation == Aggregate::kIsBlank) return FormulaResult{blank};
      if (cmd.operation == Aggregate::kIsNumber) return FormulaResult{!blank && result->Number().has_value()};
      if (cmd.operation == Aggregate::kIsText) return FormulaResult{std::holds_alternative<std::u16string>(result->value)};
      const auto* code = std::get_if<std::string>(&result->value);
      return FormulaResult{code && (cmd.operation == Aggregate::kIsError || *code == "#N/A")};
    }
    if (cmd.operation == Aggregate::kRound || cmd.operation == Aggregate::kMod) {
      if (cmd.arguments.size() != 2) return {};
      std::array<double, 2> numbers;
      for (size_t i = 0; i < 2; ++i) {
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
      return RoundDecimal(numbers[0], numbers[1]);
    }
    if (array && cmd.operation == Aggregate::kIfError && cmd.arguments.size() == 2 && cmd.MaySpill()) {
      DocumentEdits::LookupArray values, replacements;
      auto branch = [&](size_t index, DocumentEdits::LookupArray& output) -> Calculation {
        auto* expr = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[index]);
        return expr ? self(self, current_sheet, **expr, depth + 1, true, nullptr, &output) : Calculation{};
      };
      auto first = branch(0, values);
      if (!first) return {};
      auto is_error = [](const FormulaResult& value) { return std::holds_alternative<std::string>(value.value); };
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
    if (cmd.operation == Aggregate::kIf || cmd.operation == Aggregate::kIfError || cmd.operation == Aggregate::kIfNa) {
      auto argument = [&](size_t i) -> Calculation {
        const auto* branch = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[i]);
        return branch ? self(self, current_sheet, **branch, depth + 1, cmd.operation != Aggregate::kIf,
                             nullptr, nullptr, nullptr, i || cmd.operation != Aggregate::kIf ? link : nullptr) : Calculation{};
      };
      if (cmd.arguments.size() < 2 || cmd.arguments.size() > (cmd.operation == Aggregate::kIf ? 3u : 2u)) return {};
      auto first = argument(0);
      if (!first) return {};
      if (cmd.operation == Aggregate::kIfNa) {
        const auto* error = std::get_if<std::string>(&first->value);
        return error && *error == "#N/A" ? argument(1) : first;
      }
      if (cmd.operation == Aggregate::kIfError)
        return std::holds_alternative<std::string>(first->value) ? argument(1) : first;
      if (std::holds_alternative<std::string>(first->value)) return first;
      bool condition = FormulaIsTrue(first);
      if (const auto* text = std::get_if<std::u16string>(&first->value)) {
        if (base::EqualsCaseInsensitiveASCII(*text, u"TRUE")) condition = true;
        else if (!base::EqualsCaseInsensitiveASCII(*text, u"FALSE")) return FormulaResult{"#VALUE!"};
      }
      if (condition) return argument(1);
      return cmd.arguments.size() == 3 ? argument(2) : FormulaResult{false};
    }
    const bool average_if = cmd.operation == Aggregate::kAverageIf;
    const bool average = average_if || cmd.operation == Aggregate::kAverageIfs;
    const bool count_blank = cmd.operation == Aggregate::kCountBlank;
    const bool multiple = cmd.operation == Aggregate::kAverageIfs || cmd.operation == Aggregate::kCountIfs || cmd.operation == Aggregate::kSumIfs;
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
              if (auto number = amount->Number()) { total += *number; ++amount_count; }
              else if (multiple && std::holds_alternative<bool>(amount->value)) {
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
    bool omit_hidden = false;
    if (operation == Aggregate::kSubtotal) {
      if (cmd.arguments.size() < 2) return {};
      const auto* function = std::get_if<SheetCommand::Subexpression>(&cmd.arguments.front());
      if (!function) return {};
      auto result = self(self, current_sheet, **function, depth + 1);
      if (!result || std::holds_alternative<std::string>(result->value)) return result;
      auto operand = result->Operand();
      auto number = operand ? OperandNumber(*operand) : std::nullopt;
      if (!number || !std::isfinite(*number) || *number < 1 || *number >= 112) return FormulaResult{"#VALUE!"};
      subtotal = static_cast<int>(*number);
      omit_hidden = subtotal > 100;
      if (omit_hidden) subtotal -= 100;
      if (subtotal < 1 || subtotal > 11) return FormulaResult{"#VALUE!"};
      constexpr std::array functions = {Aggregate::kAverage, Aggregate::kCount, Aggregate::kCountA,
          Aggregate::kMax, Aggregate::kMin, Aggregate::kSubtotal, Aggregate::kSubtotal,
          Aggregate::kSubtotal, Aggregate::kSum, Aggregate::kSubtotal, Aggregate::kSubtotal};
      operation = functions[subtotal - 1];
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
        case Aggregate::kSum:
        case Aggregate::kAverage: value += n; break;
        case Aggregate::kArithmetic: operands.push_back(n); break;
        case Aggregate::kSubtotal:
          if (subtotal == 6) value = count ? value * n : n;
          else {
            const double delta = n - mean;
            mean += delta / (count + 1);
            squared_deviations += delta * (n - mean);
          }
          break;
        case Aggregate::kLen:
        case Aggregate::kXLookup:
        case Aggregate::kIndex:
        case Aggregate::kXMatch:
        case Aggregate::kMatch:
        case Aggregate::kFilter:
        case Aggregate::kHLookup:
        case Aggregate::kVLookup:
        case Aggregate::kColumn:
        case Aggregate::kRow:
        case Aggregate::kIndirect:
        case Aggregate::kToday:
        case Aggregate::kDay:
        case Aggregate::kDate:
        case Aggregate::kMonth:
        case Aggregate::kYear:
        case Aggregate::kLeft:
        case Aggregate::kRight:
        case Aggregate::kMid:
        case Aggregate::kReplace:
        case Aggregate::kSearch:
        case Aggregate::kFind:
        case Aggregate::kHyperlink:
        case Aggregate::kTrim:
        case Aggregate::kIsBlank:
        case Aggregate::kIsNumber:
        case Aggregate::kIsText:
        case Aggregate::kIsError:
        case Aggregate::kIsNa:
        case Aggregate::kCountA:
        case Aggregate::kCount:
        case Aggregate::kIf:
        case Aggregate::kCountIf:
        case Aggregate::kCountBlank:
        case Aggregate::kAverageIf:
        case Aggregate::kAverageIfs:
        case Aggregate::kCountIfs:
        case Aggregate::kSumIfs:
        case Aggregate::kSumIf:
        case Aggregate::kMod:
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
              (!manual_calculation && (!calculation_complete || styles->recalc_on_load || CellValueRevision()))) return false;
        }
      const bool includes_pending = pending && pending->sheet == source && range.Contains(pending->address);
      auto skip_row = [&](int row) {
        return subtotal && styles && (styles->filtered_rows.contains(row) || (omit_hidden && styles->RowHidden(row)));
      };
      if (includes_pending && !skip_row(pending->address.row)) {
        if (subtotal && styles && styles->uncertain_filter_rows.contains(pending->address.row)) return false;
        if (pending->error) {
          if (operation == Aggregate::kCountA) ++count;
          else if (operation != Aggregate::kCount) { error = FormulaResult{*pending->error}; return false; }
        } else if (!pending->value) return false;
        else if (operation == Aggregate::kArithmetic) operands.push_back(*pending->value);
        else if (auto* number = std::get_if<double>(&*pending->value)) add(*number);
        else if (logical && std::holds_alternative<bool>(*pending->value)) add(std::get<bool>(*pending->value));
        else if (operation == Aggregate::kCountA && !std::holds_alternative<std::monostate>(*pending->value)) ++count;
      }
      return VisitSheetCells(source, range, [&](const Block& cell) {
        CellAddress address{cell.row, cell.column};
        if ((includes_pending && address == pending->address) || skip_row(cell.row)) return true;
        if (subtotal && styles && styles->uncertain_filter_rows.contains(cell.row)) return false;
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
        // SUBTOTAL must still inspect nested formulas to exclude subtotals.
        auto cached = results.cells.find({source, address});
        if (!subtotal && operation != Aggregate::kCountA && cached != results.cells.end() && cached->second) {
          operand = cached->second;
        } else {
          auto nested = CellCommand(cell);
          if (subtotal && nested && ContainsFunction(*nested, Aggregate::kSubtotal)) return true;
          if (operation == Aggregate::kCountA) {
            if (nested || cell.HasStoredFormula() || ScalarValue(cell, {})) ++count;
            return true;
          }
          const auto* held = nested && !force ? HeldResult(cell, *nested) : nullptr;
          if (held) operand = *held;
          else if (results.use_clean_caches && cell.HasStoredFormula() && !FormulaNeedsCalculation(cell))
            operand = OriginalResult(cell);
          else if (nested && nested->operation != Aggregate::kUnevaluated && (force || !CurrentFormulaCache(cell))) {
            auto [it, inserted] = results.cells.try_emplace({source, address});
            if (!inserted && !it->second && iterative_calculation) circular = it->first;
            if (inserted && depth >= 32) {
              // Resume this dependency with a fresh expression stack. Retrying
              // its caller reuses the cells already computed in this pass.
              deferred.emplace(Frame{{source, address}, std::move(*nested)});
            } else if (inserted) {
              it->second = self(self, source, *nested, depth + 1);
            }
            operand = it->second;
            if (!operand) {
              // A depth or visit limit in this call must not poison later reads.
              if (inserted) results.cells.erase(it);
              return false;
            }
          } else if (cell.HasStoredFormula()) {
            if (!CurrentFormulaCache(cell) || (force && CellValueRevision() != 0)) return false;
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
            else scalar();
            return !error;
          }
        }
        if (auto n = operand->Number()) add(*n);
        else if (auto scalar_value = operand->Operand()) {
          if (operation == Aggregate::kArithmetic) operands.push_back(std::move(*scalar_value));
          else if (logical && std::holds_alternative<bool>(*scalar_value)) add(std::get<bool>(*scalar_value));
        } else if (operation != Aggregate::kCount) { error = operand; return false; }
        return true;
      }, &visits);
    };
    if (cmd.arguments.empty()) {
      if (!consume_range(current_sheet, cmd.range)) return error;
    } else {
      for (const auto& arg : base::span(cmd.arguments).subspan(subtotal ? 1u : 0u)) {
        if (const auto* range = std::get_if<SheetCommand::RangeArgument>(&arg)) {
          if (operation == Aggregate::kArithmetic && range->cells.first != range->cells.last)
            return FormulaResult{"#VALUE!"};
          auto previous = operands.size();
          if (!consume_range(range->sheet, range->cells)) return error;
          if (operation == Aggregate::kArithmetic && operands.size() == previous) operands.emplace_back();
        } else if (const auto* nested = std::get_if<SheetCommand::Subexpression>(&arg)) {
          if (depth >= 128) return {};
          if ((*nested)->operation == Aggregate::kIndirect && operation != Aggregate::kArithmetic) {
            auto ref = indirect_reference(**nested, depth + 1);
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
          auto result = self(self, current_sheet, **nested, depth + 1, false, nullptr, &nested_array);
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
                else if (!entry.Operand() && operation != Aggregate::kCount) return entry;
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
          } else if (operation != Aggregate::kCount) return result;
        } else if (const auto* number = std::get_if<double>(&arg)) {
          add(*number);
        } else if (const auto* op = std::get_if<SheetCommand::Operator>(&arg)) {
          auto code = ApplyOperator(*op, operands);
          if (!code.empty()) return FormulaResult{std::string(code)};
        } else if (const auto* flag = std::get_if<bool>(&arg)) {
          if (operation == Aggregate::kArithmetic) operands.emplace_back(*flag);
          else add(*flag ? 1 : 0);
        } else if (const auto* literal = std::get_if<SheetCommand::ErrorLiteral>(&arg)) {
          if (operation == Aggregate::kCountA) ++count;
          else if (operation != Aggregate::kCount) return FormulaResult{literal->code};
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
    if (subtotal == 7 || subtotal == 8 || subtotal == 10 || subtotal == 11) {
      const bool sample = subtotal == 7 || subtotal == 10;
      if (count <= static_cast<size_t>(sample)) return FormulaResult{"#DIV/0!"};
      value = squared_deviations / (count - sample);
      if (subtotal == 7 || subtotal == 8) value = std::sqrt(value);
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
        })) return false;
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
  pass.today = results.today;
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

namespace {
bool CompareCellNumber(const std::string& comparison, double n, double first, double second, bool fallback) {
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
}  // namespace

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
      if (style.wrap) result.wrap = style.wrap;
      if (style.strike) result.strike = style.strike;
      if (style.underline) result.underline = style.underline;
      if (style.font_size) result.font_size = style.font_size;
      if (!style.font_family.empty()) result.font_family = style.font_family;
      if (style.fill) result.fill = style.fill;
      if (style.foreground) result.foreground = style.foreground;
      if (style.bold) result.bold = style.bold;
      if (style.italic) result.italic = style.italic;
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
      auto value = command ? Evaluate(cell.section, *command) : Calculation{};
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
  for (size_t i = 0; i < rules.size(); ++i) {
    const auto& rule = rules[i];
    const auto& group = sheet.conditional_ranges[rule.range_group];
    if (!group.Contains(target)) continue;
    const auto& ranges = group.areas;
    if (!rule.scale.empty()) {
      auto n = numeric(cell, calculated);
      if (!n || !apply_scale(rule, ranges, *n)) continue;
    } else if (rule.statistic != ConditionalCellRule::Statistic::kNone) {
      auto value = numeric(cell, calculated);
      if (!value || !rank_matches(rule, ranges, *value)) continue;
    } else if (rule.frequency != ConditionalCellRule::Frequency::kNone) {
      if (!frequency_matches(rule, ranges)) continue;
    } else if (!matches(i, ranges.front().first)) continue;
    if (rule.style) {
      const auto& dxf = differential_styles[*rule.style];
      if (!style.number_format) style.number_format = dxf.number_format;
      if (!style.fill) style.fill = dxf.fill;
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

bool CellValidation::VisitChoices(const OfficeDocument& document, CellAddress target, base::FunctionRef<bool(const std::u16string&)> visit) const {
  std::optional<CellRange> range;
  size_t sheet;
  if (list_formula_sheet) {
    sheet = *list_formula_sheet;
    auto expression = base::TrimWhitespaceASCII(std::string_view(list_formula), base::TRIM_ALL);
    if (expression.starts_with('=')) expression.remove_prefix(1);
    auto shifted = CopyColumnFormula(expression, ranges.front().first, target);
    auto command = ParseCellArithmetic(shifted, document, sheet, true, target);
    auto ref = command ? document.EvaluateReference(sheet, *command) : std::nullopt;
    if (!ref) return true;
    sheet = ref->sheet;
    range = ref->cells;
  } else if (list_source) {
    sheet = list_source->sheet;
    range = list_source->Resolve(ranges.front().first, target);
  } else return std::ranges::all_of(choices, visit);
  if (!range || (range->first.row != range->last.row && range->first.column != range->last.column)) return true;
  return document.VisitSheetCells(sheet, *range, [&](const Block& cell) {
    if (cell.HasStoredFormula() || document.EnteredFormula(cell)) {
      if (auto result = document.CalculatedValue(cell)) return visit(base::UTF8ToUTF16(result->Serialize()));
      if (!document.CurrentFormulaCache(cell)) return true;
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

const CellValidation* WorksheetStyles::Validation(CellAddress cell) const {
  for (const auto& rule : validations)
    if (std::ranges::any_of(rule.ranges, [&](const auto& range) { return range.Contains(cell); })) return &rule;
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
  for (int node = SheetRowGeometry::kLastRow + cell.row - 1; node > 0; node /= 2) {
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
  cell.editable = !worksheet_styles[sheet].InPivot(address) && !cell.merge_covered && cell.sheet_value != SheetValue::kFormula && CanEditCell(sheet, scalar.style);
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

bool LookupExpression(std::u16string_view expression, bool allow_index = true) {
  expression = base::TrimWhitespace(expression, base::TRIM_ALL);
  if (expression.starts_with(u'=')) expression.remove_prefix(1);
  expression = base::TrimWhitespace(expression, base::TRIM_LEADING);
  return (allow_index && base::StartsWith(expression, u"INDEX(", base::CompareCase::INSENSITIVE_ASCII)) ||
         base::StartsWith(expression, u"FILTER(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn._xlws.FILTER(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"XLOOKUP(", base::CompareCase::INSENSITIVE_ASCII) ||
         base::StartsWith(expression, u"_xlfn.XLOOKUP(", base::CompareCase::INSENSITIVE_ASCII);
}
}  // namespace

void OfficeDocument::RefreshLookupArrays(bool force) const {
  if (format != "xlsx" || opening_viewport || (!snapshot && !script_revision_) ||
      (!force && lookup_revision_ == CellValueRevision())) return;
  auto profile = ProfileSheetFormulas("lookup-array-scan");
  ++lookup_scans;
  lookup_blocks_scanned += blocks.size();
  decltype(lookup_arrays_) held;
  decltype(lookup_expressions_) expressions;
  if (manual_calculation && !force) {
    held.swap(lookup_arrays_);
    expressions.swap(lookup_expressions_);
  }
  lookup_revision_ = CellValueRevision();
  lookup_expressions_.clear();
  lookup_arrays_.clear();
  lookup_owners_.clear();
  lookup_cells_.clear();
  size_t visits = 0;
  FormulaResults results;
  struct Producer {
    size_t block;
    std::optional<SheetCommand> command;
    enum State { kWaiting, kEvaluating, kCircular, kDone } state = kWaiting;
  };
  std::vector<Producer> producers;
  for (size_t i = 0; i < blocks.size(); ++i) {
    const auto& cell = blocks[i];
    const CellAddress origin{cell.row, cell.column};
    const auto& styles = worksheet_styles[cell.section];
    auto stored = styles.lookup_arrays.find(origin);
    const bool imported = stored != styles.lookup_arrays.end();
    const bool stored_formula = cell.HasStoredFormula();
    const bool typed = !stored_formula && !cell.runs.empty() && cell.runs.front().text.starts_with(u'=') &&
                       (!cell.runs.front().input_type || cell.runs.front().input_type == CellInputType::kFormula);
    if (stored_formula && !imported && !cell.editable && !cell.sheet_formula) continue;
    // Only an imported dynamic INDEX or a newly entered INDEX may claim spill
    // cells. Older workbooks can use implicit intersection in ordinary formulas.
    if (!imported && !LookupExpression(cell.formula_text, !stored_formula) &&
        !typed && !cell.sheet_formula) continue;
    auto command = CellCommand(cell);
    if (!imported && (!command || !command->MaySpill())) continue;
    producers.push_back({i, std::move(command)});
  }
  auto calculate = [&](const Producer& producer) {
    const auto& cell = blocks[producer.block];
    const CellAddress origin{cell.row, cell.column};
    const auto key = std::pair(cell.section, origin);
    const auto& styles = worksheet_styles[cell.section];
    auto stored = styles.lookup_arrays.find(origin);
    const bool imported = stored != styles.lookup_arrays.end();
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
      for (int offset = 1; offset < stored->second.CellCount(); ++offset) {
        CellAddress addr = stored->second.AddressAt(offset);
        const size_t i = CellPosition(cell.section, addr);
        if (i < blocks.size() && blocks[i].section == cell.section && blocks[i].row == addr.row &&
            blocks[i].column == addr.column && (blocks[i].sheet_formula || blocks[i].runs != blocks[i].original)) continue;
        lookup_cells_.try_emplace({cell.section, addr}, std::nullopt);
      }
    };
    const bool changed_anchor = !cell.HasStoredFormula() || cell.sheet_formula.has_value();
    const bool filter = call && call->operation == Aggregate::kFilter;
    const bool index_array = call && call->operation == Aggregate::kIndex;
    if ((filter || index_array) && call->arguments.size() < 2) return;
    const bool elementwise = call && (call->operation == Aggregate::kArithmetic || call->operation == Aggregate::kIfError ||
        call->operation == Aggregate::kRow || call->operation == Aggregate::kColumn) && call->MaySpill();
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
    if (manual_calculation && !force && imported && cell.HasStoredFormula() && !cell.sheet_formula) return;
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
    const bool fixed = styles.fixed_axis_arrays.contains(origin);
    if (fixed) {
      const auto& area = stored->second;
      const size_t count = static_cast<size_t>(area.CellCount());
      if (lookup_cells_.size() + count > kMaxDocumentBlocks) return;
      output.values.resize(count, FormulaResult{"#N/A"});
      output.columns = area.Width();
    }
    if (lookup_cells_.size() + output.values.size() > kMaxDocumentBlocks) return;
    if (!fixed && output.values.size() > 1) {
      CellRange target{origin, output.AddressAt(origin, static_cast<int>(output.values.size() - 1))};
      bool blocked = !target.IsValid() || styles.MergeAt(origin) || styles.InPivot(origin);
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
  std::map<DocumentEdits::CellKey, size_t> anchors;
  for (size_t i = 0; i < producers.size(); ++i) {
    const auto& cell = blocks[producers[i].block];
    anchors.emplace(DocumentEdits::CellKey{cell.section, {cell.row, cell.column}}, i);
  }
  std::set<size_t> circular;
  while (!producers.empty()) {
    results = {};
    results.pending_spills = anchors;
    std::vector<std::vector<DocumentEdits::CellKey>> children(producers.size());
    for (const auto& [child, origin] : footprints) {
      const size_t owner = anchors.at({child.first, origin});
      if (results.pending_spills.emplace(child, owner).second) children[owner].push_back(child);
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
        for (const auto& child : children[stack.back()]) results.pending_spills.erase(child);
        producer.state = Producer::kDone;
        stack.pop_back();
      }
    }
    // Only a newly assigned child in a range read by a formula can change a
    // completed result. Independent arrays need just one pass.
    if (results.pending_spills.empty() && std::ranges::none_of(lookup_owners_, [&](const auto& entry) {
          const auto& [child, owner] = entry;
          auto bounds = results.spill_input_bounds.find(child.first);
          if (bounds == results.spill_input_bounds.end() || !bounds->second.Contains(child.second)) return false;
          auto earlier = footprints.find(child);
          return earlier == footprints.end() || earlier->second != owner;
        })) break;
    footprints = std::move(lookup_owners_);
    lookup_owners_.clear();
    lookup_cells_.clear();
    lookup_arrays_.clear();
    lookup_expressions_.clear();
    if (visits >= 4 * kMaxDocumentBlocks) break;
    for (size_t i = 0; i < producers.size(); ++i)
      producers[i].state = circular.contains(i) ? Producer::kCircular : Producer::kWaiting;
  }
  if (!lookup_arrays_.empty()) dirty_revision_.reset();
}

std::optional<CellAddress> OfficeDocument::LookupOrigin(size_t sheet, CellAddress address) const {
  RefreshLookupArrays();
  if ((!snapshot && !script_revision_) || sheet >= worksheet_styles.size()) return {};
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

void OfficeDocument::VisitLookupCells(size_t sheet, CellRange range, base::FunctionRef<void(const Block&)> visit) const {
  RefreshLookupArrays();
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
  auto it = lookup_cells_.lower_bound({sheet, range.first});
  auto end = lookup_cells_.upper_bound({sheet, range.last});
  if (it == end) return VisitStoredSheetCells(sheet, range, visit, formula_visits);
  auto emit = [&] {
    const auto& [key, value] = *it++;
    return !value || !range.Contains(key.second) || visit(LookupCell(sheet, key.second, worksheet_styles[sheet].At(key.second), *value));
  };
  if (!VisitStoredSheetCells(sheet, range, [&](const Block& cell) {
    CellAddress address{cell.row, cell.column};
    while (it != end && it->first.second < address) if (!emit()) return false;
    if (it != end && it->first.second == address) return emit();
    return visit(cell);
  }, formula_visits)) return false;
  while (it != end) if (!emit()) return false;
  return true;
}

bool OfficeDocument::VisitStoredSheetCells(size_t sheet, CellRange range, base::FunctionRef<bool(const Block&)> visit,
                                    size_t* formula_visits) const {
  if (sheet >= worksheet_styles.size()) {
    auto found = external_sheets.find(sheet);
    if (found == external_sheets.end()) return false;
    const auto& cache = *found->second;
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
    }
    return true;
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
    block.editable = writable || (IsLookupChild(sheet, address) && CanEditCell(sheet, styles.At(address)));
    block.section = sheet;
    block.row = address.row;
    block.column = address.column;
    block.cell_style = styles.At(address);
    block.caption = base::ASCIIToUTF16(address.Name());
    block.sheet_value = SheetValue::kBlank;
    block.runs.emplace_back();
    block.original = block.runs;
  }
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
  copy->sheet_by_name = sheet_by_name;
  copy->defined_ranges = defined_ranges;
  copy->defined_expressions = defined_expressions;
  copy->broken_range_names = broken_range_names;
  copy->external_sheets = external_sheets;
  copy->sheet_tables = sheet_tables;
  copy->worksheet_styles = worksheet_styles;
  copy->differential_styles = differential_styles;
  copy->calculation_generation_ = calculation_generation_;
  copy->cell_styles = cell_styles;
  copy->reading_fonts = reading_fonts;
  copy->number_formats = number_formats;
  copy->sheet_locked = sheet_locked;
  copy->reserved_cells = reserved_cells;
  copy->date1904 = date1904;
  copy->calculation_complete = calculation_complete;
  copy->full_precision = full_precision;
  copy->manual_calculation = manual_calculation;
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
  copy->lookup_cells_ = lookup_cells_;
  copy->lookup_arrays_ = lookup_arrays_;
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
  if (current == text && (cell.runs.front().input_type == type ||
      (cell.runs == cell.original && same_type(cell.sheet_value)))) {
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
  script_revision_ = ++next_revision_;
  return true;
}

void OfficeDocument::SwapSheetCells(ScriptCells& cells) {
  std::vector<Block> updated;
  updated.reserve(blocks.size() + cells.size());
  auto it = blocks.begin();
  for (auto& [key, replacement] : cells) {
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

void OfficeDocument::CommitScriptCells(ScriptCells cells) {
  if (cells.empty()) return;
  Change change{};
  change.script_cells = std::move(cells);
  SwapSheetCells(change.script_cells);
  for (const auto& [key, old] : change.script_cells) {
    size_t pos = CellPosition(key.first, key.second);
    if (pos < blocks.size() && blocks[pos].section == key.first && blocks[pos].row == key.second.row &&
        blocks[pos].column == key.second.column) GrowBestFitColumn(blocks[pos], change);
  }
  Record(std::move(change));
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

bool OfficeDocument::CanEditCell(size_t sheet, size_t style) const {
  return !sheet_locked[sheet] &&
         (!worksheet_styles[sheet].protected_contents || !cell_styles[style].locked);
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
       }))) || worksheet_styles[section].Hidden(cell)) return false;
  for (const auto& range : reserved_cells[section])
    if (range.Contains(cell)) return false;
  const auto key = std::tuple(section, cell.row, cell.column);
  const auto pos = std::ranges::lower_bound(blocks, key, {}, [](const Block& b) {
    return std::tuple(b.section, b.row, b.column);
  });
  if (pos != blocks.end() && std::tuple(pos->section, pos->row, pos->column) == key) return pos->editable;
  const auto& styles = worksheet_styles[section];
  auto scalar = styles.scalars->find(cell);
  return (blocks.size() < kMaxDocumentBlocks || (transient_blank_ && cmd.operation == Aggregate::kUnevaluated && cmd.expression.empty())) && CanEditCell(section, scalar == styles.scalars->end() ? styles.At(cell) : scalar->second.style);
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
