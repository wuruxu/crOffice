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
#include "base/i18n/case_conversion.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "crOffice/office_document.h"

namespace croffice {
namespace {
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
  std::string Shift(int dr, int dc) const {
    auto shifted = cell;
    if (kind != RefKind::kRow && !fixed_column) shifted.column += dc;
    if (kind != RefKind::kColumn && !fixed_row) shifted.row += dr;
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

enum class FormulaUse { kDisplay, kStorage };
std::string RewriteFormula(std::string_view formula, CellAddress master, CellAddress cell, FormulaUse use) {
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
  for (size_t i = 0; i < formula.size();) {
    const size_t start = i;
    const char c = formula[i++];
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
      if (use == FormulaUse::kStorage) {
        if (after < formula.size() && formula[after] == '(' && base::EqualsCaseInsensitiveASCII(token, "IFNA"))
          result += "_xlfn.IFNA";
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
            result += ref->Shift(dr, dc);
            result.append(formula.substr(i, last_start - i));
            result += last->Shift(dr, dc);
            i = end;
            continue;
          }
        }
        if (ref->kind == RefKind::kCell) {
          result += ref->Shift(dr, dc);
          continue;
        }
      }
    }
    result.append(formula.substr(start, i - start));
  }
  return result;
}
}  // namespace


std::string CopyColumnFormula(std::string_view expression, CellAddress origin, CellAddress target) {
  return RewriteFormula(expression, origin, target, FormulaUse::kDisplay).substr(1);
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

std::string SheetCommand::Formula() const {
  if (!expression.empty()) return expression;
  std::string function;
  switch (operation) {
    case Aggregate::kAnd:
    case Aggregate::kOr:
    case Aggregate::kLen:
    case Aggregate::kVLookup:
    case Aggregate::kRow:
    case Aggregate::kIndirect:
    case Aggregate::kToday:
    case Aggregate::kMonth:
    case Aggregate::kYear:
    case Aggregate::kLeft:
    case Aggregate::kRight:
    case Aggregate::kMid:
    case Aggregate::kReplace:
    case Aggregate::kSearch:
    case Aggregate::kFind:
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

std::u16string OfficeDocument::FormulaTooltip(const Block& cell) const {
  if (worksheet_styles[cell.section].protected_contents && cell_styles[cell.cell_style].hidden) return {};
  if (EnteredFormula(cell)) return cell.Text();
  if ((!cell.runs.empty() && cell.runs.front().input_type) || (cell.original_formula_value && !cell.HasStoredFormula())) return {};
  if (!cell.shared_formula_id) return cell.formula_text;
  const auto& formulas = worksheet_styles[cell.section].shared_formulas;
  const auto found = formulas.find(*cell.shared_formula_id);
  const CellAddress address{cell.row, cell.column};
  if (found == formulas.end() || !found->second.range.Contains(address)) return {};
  const auto& formula = found->second;
  if (formula.master == address) return base::UTF8ToUTF16("=" + formula.expression);
  return base::UTF8ToUTF16(RewriteFormula(formula.expression, formula.master, address, FormulaUse::kDisplay));
}

bool OfficeDocument::CurrentFormulaCache(const Block& cell) const {
  if (!cell.HasStoredFormula() || !cell.formula_cache) return false;
  if (manual_calculation) return true;
  if (cell.calculate_always) return false;
  if (cell.sheet_formula) return cell.sheet_formula->revision == CellValueRevision();
  return CellValueRevision() == 0 && calculation_complete && !worksheet_styles[cell.section].recalc_on_load;
}

namespace {
std::optional<CellRange> FunctionRange(std::string_view arg) {
  auto colon = arg.find(':');
  auto first = FormulaReference::Parse(base::TrimWhitespaceASCII(arg.substr(0, colon), base::TRIM_ALL));
  auto last = colon == arg.npos ? first : FormulaReference::Parse(base::TrimWhitespaceASCII(arg.substr(colon + 1), base::TRIM_ALL));
  if (!first || !last || first->kind != last->kind || (colon == arg.npos && first->kind != RefKind::kCell))
    return {};
  CellRange range{{std::min(first->cell.row, last->cell.row), std::min(first->cell.column, last->cell.column)},
                  {std::max(first->cell.row, last->cell.row), std::max(first->cell.column, last->cell.column)}};
  if (first->kind == RefKind::kRow) range.last.column = 16383;
  if (first->kind == RefKind::kColumn) range.last.row = 1048576;
  return range.IsValid() ? std::optional(range) : std::nullopt;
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
                          {"VLOOKUP", Aggregate::kVLookup}, {"ROW", Aggregate::kRow}, {"INDIRECT", Aggregate::kIndirect},
                          {"TODAY", Aggregate::kToday}, {"MONTH", Aggregate::kMonth}, {"YEAR", Aggregate::kYear},
                          {"LEFT", Aggregate::kLeft}, {"RIGHT", Aggregate::kRight}, {"MID", Aggregate::kMid}, {"REPLACE", Aggregate::kReplace}, {"FIND", Aggregate::kFind}, {"SEARCH", Aggregate::kSearch}, {"LEN", Aggregate::kLen}, {"TRIM", Aggregate::kTrim}, {"MOD", Aggregate::kMod}, {"ROUND", Aggregate::kRound}, {"COUNTBLANK", Aggregate::kCountBlank}, {"AVERAGEIFS", Aggregate::kAverageIfs},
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
    CellAddress origin, std::string_view name, std::string_view spec) {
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
      origin.row <= range.last.row ? origin.row : 0};
}

std::optional<SheetCommand> ParseExpression(std::string_view expression, const OfficeDocument& doc,
                                           size_t sheet, bool comparisons, int nesting, CellAddress origin = {0, 0},
                                           bool range_argument = false) {
  if (nesting > 64) return {};
  using Op = SheetCommand::Operator;
  struct Token { std::string_view text; int precedence; Op op; };
  static constexpr Token operators[] = {
      {"<>", 1, Op::kNotEqual}, {"<=", 1, Op::kLessEqual}, {">=", 1, Op::kGreaterEqual},
      {"=", 1, Op::kEqual}, {"<", 1, Op::kLess}, {">", 1, Op::kGreater},
      {"&", 2, Op::kConcat}, {"+", 3, Op::kAdd}, {"-", 3, Op::kSubtract},
      {"*", 4, Op::kMultiply}, {"/", 4, Op::kDivide}, {"^", 5, Op::kPower}};
  if (expression.empty() || expression.size() > 32768) return {};
  SheetCommand command{Aggregate::kArithmetic, {}, {}, std::string(expression)};
  auto input = expression;
  auto spaces = [&] { input = base::TrimWhitespaceASCII(input, base::TRIM_LEADING); };
  auto name_char = [](char c) {
    return base::IsAsciiAlpha(c) || base::IsAsciiDigit(c) || c == '$' || c == '_' || c == '.' || c == '\\' ||
           static_cast<unsigned char>(c) >= 128;
  };
  auto operand = [&](int depth) -> bool {
    if (input.starts_with('#')) {
      for (std::string_view code : {"#DIV/0!", "#N/A", "#VALUE!", "#REF!", "#NUM!", "#NAME?", "#NULL!"}) {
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
      auto ref = TableReference(doc, sheet, origin, input.substr(0, end), input.substr(end, length));
      if (!ref) return false;
      command.arguments.push_back(std::move(*ref));
      input.remove_prefix(end + length);
      return true;
    }
    if (suffix.starts_with('(')) {
      auto function = FunctionName(input.substr(0, end));
      if (!function) return false;
      SheetCommand call{*function, {}, {}, {}};
      if (*function == Aggregate::kIndirect) call.reference_origin = origin;
      suffix.remove_prefix(1);
      suffix = base::TrimWhitespaceASCII(suffix, base::TRIM_LEADING);
      if (*function == Aggregate::kToday || (*function == Aggregate::kRow && suffix.starts_with(')'))) {
        if (!suffix.starts_with(')')) return false;
        if (*function == Aggregate::kRow) {
          if (origin.row < 1) return false;
          command.arguments.emplace_back(double(origin.row));
        } else command.arguments.emplace_back(std::make_shared<SheetCommand>(std::move(call)));
        input = suffix.substr(1);
        return true;
      }
      size_t start = 0;
      char quote = 0;
      int level = 0;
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
        if (c == '(') { ++level; continue; }
        if (c == ')' && level) { --level; continue; }
        if (level || (c != ')' && c != ',')) continue;
        auto part = base::TrimWhitespaceASCII(suffix.substr(start, i - start), base::TRIM_ALL);
        if (call.arguments.size() >= 255) return false;
        const bool find_text = *function == Aggregate::kFind || *function == Aggregate::kSearch;
        const bool edge = *function == Aggregate::kLeft || *function == Aggregate::kRight;
        const size_t text_arity = edge ? 2 : *function == Aggregate::kMid ? 3 : *function == Aggregate::kReplace ? 4 : 0;
        const bool conditional = *function == Aggregate::kMod || *function == Aggregate::kRound || *function == Aggregate::kIf || *function == Aggregate::kIfError || *function == Aggregate::kIfNa;
        if (part.empty() && !conditional && !(edge && call.arguments.size() == 1)) return false;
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
        const bool lookup = *function == Aggregate::kVLookup;
        const bool indirect = *function == Aggregate::kIndirect;
        if ((lookup && index >= 4) || (indirect && index >= 2)) return false;
        const bool subtotal = *function == Aggregate::kSubtotal;
        const bool unary = *function == Aggregate::kMonth || *function == Aggregate::kYear || *function == Aggregate::kNot || *function == Aggregate::kLen || *function == Aggregate::kTrim || IsTypePredicate(*function);
        if (unary && c != ')') return false;
        if ((lookup && index != 1) || indirect || text_arity || find_text || conditional || criterion || unary || (subtotal && !index)) {
          if (text_arity && index >= text_arity) return false;
          if (find_text && index >= 3) return false;
          if (conditional && call.arguments.size() >= (*function == Aggregate::kIf ? 3u : 2u)) return false;
          auto arg = ParseExpression(part.empty() ? "0" : part, doc, sheet, true, depth + 1, origin);
          if (!arg) return false;
          call.arguments.emplace_back(std::make_shared<SheetCommand>(std::move(*arg)));
        } else if (auto range = FunctionRange(ref))
          call.arguments.emplace_back(SheetCommand::RangeArgument{source_sheet, *range});
        else {
          auto arg = ParseExpression(part, doc, sheet, true, depth + 1, origin, true);
          if (!arg) return false;
          if (arg->arguments.size() == 1) call.arguments.push_back(std::move(arg->arguments.front()));
          else call.arguments.emplace_back(std::make_shared<SheetCommand>(std::move(*arg)));
        }
        if (subtotal && index && !std::holds_alternative<SheetCommand::RangeArgument>(call.arguments.back())) return false;
        if (multiple && !criterion && !std::holds_alternative<SheetCommand::RangeArgument>(call.arguments.back())) return false;
        if (*function == Aggregate::kCountBlank &&
            (c != ')' || !std::holds_alternative<SheetCommand::RangeArgument>(call.arguments.front()))) return false;
        if (*function == Aggregate::kRow) {
          auto* ref_arg = std::get_if<SheetCommand::RangeArgument>(&call.arguments.back());
          if (c != ')' || !ref_arg) return false;
          command.arguments.emplace_back(double(ref_arg->cells.first.row));
          input = suffix.substr(i + 1);
          return true;
        }
        if (lookup && index == 1 && !std::holds_alternative<SheetCommand::RangeArgument>(call.arguments.back())) return false;
        if (c == ')') {
          if (lookup && call.arguments.size() < 3) return false;
          if (text_arity && !edge && call.arguments.size() != text_arity) return false;
          if (multiple && (index < first_pair + 1 || !criterion)) return false;
          if ((find_text || conditional || criteria || subtotal) && call.arguments.size() < 2) return false;
          if (criteria) {
            auto* criteria_range = std::get_if<SheetCommand::RangeArgument>(&call.arguments.front());
            if (!criteria_range) return false;
            if (call.arguments.size() == 3) {
              auto* sum = std::get_if<SheetCommand::RangeArgument>(&call.arguments.back());
              if (!sum) return false;
              sum->cells.last = {sum->cells.first.row + criteria_range->cells.last.row - criteria_range->cells.first.row,
                                 sum->cells.first.column + criteria_range->cells.last.column - criteria_range->cells.first.column};
              if (!sum->cells.IsValid()) return false;
            }
          }
          input = suffix.substr(i + 1);
          command.arguments.emplace_back(std::make_shared<SheetCommand>(std::move(call)));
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
    if (auto ref = CellBoundReference::Parse(token)) {
      command.arguments.emplace_back(SheetCommand::RangeArgument{source, {ref->address, ref->address}});
    } else if (auto range = doc.DefinedRange(source, token)) {
      command.arguments.emplace_back(*range);
    } else if (qualified) return false;
    else if (auto n = ParseSheetNumber(token)) command.arguments.emplace_back(*n);
    else if (comparisons && (base::EqualsCaseInsensitiveASCII(token, "true") || base::EqualsCaseInsensitiveASCII(token, "false")))
      command.arguments.emplace_back(base::EqualsCaseInsensitiveASCII(token, "true"));
    else if (auto table = !token.empty() ? TableReference(doc, sheet, origin, token, {}) : std::nullopt)
      command.arguments.push_back(std::move(*table));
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
    if (!range_argument || command.arguments.size() != 1)
      ref->cells.first.row = ref->cells.last.row = ref->implicit_row;
    ref->implicit_row = 0;
  }
  return command;
}

bool ContainsFunction(const SheetCommand& command, Aggregate function) {
  if (command.operation == function) return true;
  for (const auto& arg : command.arguments)
    if (auto* child = std::get_if<SheetCommand::Subexpression>(&arg); child && ContainsFunction(**child, function)) return true;
  return false;
}

bool AnyReference(const SheetCommand& command, base::FunctionRef<bool(const SheetCommand::RangeArgument&)> matches) {
  for (const auto& arg : command.arguments) {
    if (auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg); ref && matches(*ref)) return true;
    if (auto* nested = std::get_if<SheetCommand::Subexpression>(&arg); nested && AnyReference(**nested, matches)) return true;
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

std::optional<SheetCommand::RangeArgument> OfficeDocument::DefinedRange(size_t sheet, std::string_view name) const {
  if (defined_ranges.empty() || name.empty()) return {};
  auto folded = base::i18n::FoldCase(base::UTF8ToUTF16(name));
  auto found = defined_ranges.find({sheet, folded});
  if (found == defined_ranges.end()) found = defined_ranges.find({SIZE_MAX, folded});
  if (found == defined_ranges.end() || !found->second) return {};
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
  auto command = ParseExpression(base::UTF16ToUTF8(text.substr(1)), *this, sheet, true, 0, target);
  if (command) {
    if (AnyReference(*command, [&](const SheetCommand::RangeArgument& ref) {
          return ref.sheet == sheet && ref.cells.Contains(target);
        })) {
      // Preserve circular formulas as authored. Their result depends on
      // Excel's iterative calculation settings and cannot be cached here.
      return {};
    }
    command->target = target;
  }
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
  if (held_calculations_.empty()) return nullptr;
  auto it = held_calculations_.find({cell.source_index, command.Formula()});
  if (it != held_calculations_.end() && (manual_calculation || it->second.revision == CellValueRevision()))
    return &it->second.result;
  return nullptr;
}

Calculation OfficeDocument::CalculatedValue(const Block& cell) const {
  if (opening_viewport) return {};  // Only saved formula results are meaningful in a partial sheet.
  if (held_calculations_.empty() && CurrentFormulaCache(cell)) return {};
  auto command = CellCommand(cell);
  if (!command) return {};
  if (auto* value = HeldResult(cell, *command)) return *value;
  if (manual_calculation || CurrentFormulaCache(cell)) return {};
  return Evaluate(cell.section, *command);
}

Calculation OfficeDocument::Evaluate(size_t section, const SheetCommand& command) const {
  FormulaResults results;
  size_t visits = 0;
  return EvaluateSheetFormula(section, command, results, visits, false);
}

std::optional<double> OfficeDocument::Summarize(size_t section, const SheetCommand& command) const {
  auto value = Evaluate(section, command);
  return value ? value->Number() : std::nullopt;
}

void OfficeDocument::RecalculateVolatileDatesOnOpen() {
  if (manual_calculation) return;
  for (const auto& cell : blocks) {
    if (!cell.HasStoredFormula()) continue;
    if (cell.shared_formula_id) {
      const auto& shared = worksheet_styles[cell.section].shared_formulas;
      auto it = shared.find(*cell.shared_formula_id);
      if (it == shared.end() || it->second.master != CellAddress{cell.row, cell.column} ||
          !base::ToUpperASCII(it->second.expression).contains("TODAY")) continue;
    } else if (!base::ToUpperASCII(cell.formula_text).contains(u"TODAY")) continue;
    auto command = CellCommand(cell);
    if (command && ContainsFunction(*command, Aggregate::kToday)) {
      // Recalculate dependents too, including formulas on other worksheets.
      RecalculateWorkbook();
      return;
    }
  }
}

void OfficeDocument::RecalculateWorkbook() {
  size_t section = SIZE_MAX, visits = 0;
  FormulaResults results;
  for (const auto& cell : blocks) {
    if (sheet_locked[cell.section]) continue;
    auto command = CellCommand(cell);
    if (!command || command->operation == Aggregate::kUnevaluated) continue;
    if (section != cell.section) {
      section = cell.section;
      results.cells.clear();
      results.lookups.clear();
      visits = 0;
    }
    auto [entry, inserted] = results.cells.try_emplace({section, {cell.row, cell.column}});
    if (inserted) entry->second = EvaluateSheetFormula(section, *command, results, visits, true);
    if (!entry->second) continue;
    const auto* held = HeldResult(cell, *command);
    auto previous = held ? Calculation(*held) : OriginalResult(cell);
    if (previous != entry->second) ++calculation_generation_;
    held_calculations_.insert_or_assign({cell.source_index, command->Formula()},
                                        HeldCalculation{*entry->second, CellValueRevision()});
  }
}

void OfficeDocument::RefreshStoredFormulaCaches(ParagraphEdits& edits) const {
  std::set<size_t> changed_sheets;
  for (const auto& cell : blocks)
    if (edits.contains(cell.source_index)) changed_sheets.insert(cell.section);
  if (!manual_calculation && !changed_sheets.empty() && sections.size() > 1) {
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
      if (manual_calculation || !changed_sheets.contains(cell.section)) continue;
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
    for (auto code : {"#DIV/0!", "#N/A", "#VALUE!", "#REF!", "#NUM!", "#NAME?", "#NULL!"}) {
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
  using namespace std::chrono;
  if (serial < 0 || serial >= (date1904 ? 2957004.0 : 2958466.0)) return false;
  int day = static_cast<int>(serial);
  auto date = year_month_day{sys_days(date1904 ? year(1904)/1/1 : year(1899)/12/31) +
                             days(day - (!date1904 && day >= 60))};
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

void OfficeDocument::ClassifyFilterRows(size_t sheet, CellRange range, base::span<const int> hidden_rows,
                                        const AutoFilterColumn& filter, std::optional<size_t> filter_index) {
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
    if (filter.kind == AutoFilterColumn::kUnknown) {
      record();
      if (!styles.filtered_rows.contains(row)) styles.uncertain_filter_rows.insert(row);
      continue;
    }
    const CellAddress address{row, filter.column};
    Calculation value;
    std::u16string raw, display;
    bool known = true;
    VisitSheetCells(sheet, {address, address}, [&](const Block& cell) {
      value = cell.HasStoredFormula() ? OriginalResult(cell) : ScalarValue(cell, {});
      known = !cell.HasStoredFormula() || value.has_value();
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
    if (filter.kind == AutoFilterColumn::kValues) {
      matches = !value || (raw.empty() && display.empty()) ? filter.blanks :
          filter.values.contains(base::i18n::FoldCase(raw)) || filter.values.contains(base::i18n::FoldCase(display));
      if (!matches && !filter.dates.empty() && value && value->Number())
        matches = MatchesDateGroup(filter, *value->Number(), date1904);
    } else if (filter.kind == AutoFilterColumn::kCalendarMonths) {
      matches = value && value->Number() && MatchesDateGroup(filter, *value->Number(), date1904);
    } else if (filter.kind != AutoFilterColumn::kCustom) {
      auto n = value ? value->Number() : std::nullopt;
      matches = n && (filter.kind == AutoFilterColumn::kDynamicInterval ? *n >= filter.threshold && *n < filter.upper_bound :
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
    FormulaResults& results, size_t& visits, bool force, const PendingCell* pending) const {
  if (format != "xlsx" || section >= reserved_cells.size()) return {};
  auto evaluate = [&](auto& self, size_t current_sheet, const SheetCommand& cmd, size_t depth,
                      bool blank_as_text = false, bool* was_blank = nullptr) -> Calculation {
    if (depth > 128 || cmd.operation == Aggregate::kUnevaluated || !cmd.range.IsValid()) return {};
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
    if (cmd.operation == Aggregate::kMonth || cmd.operation == Aggregate::kYear) {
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
      return SheetCommand::RangeArgument{sheet, *range};
    };
    if (cmd.operation == Aggregate::kIndirect) {
      auto ref = indirect_reference(cmd, depth);
      if (auto* error = std::get_if<Calculation>(&ref)) return *error;
      const auto& range = std::get<SheetCommand::RangeArgument>(ref);
      if (range.cells.first != range.cells.last) return FormulaResult{"#VALUE!"};
      return read_cell(range.sheet, range.cells.first, blank_as_text, was_blank);
    }
    if (cmd.operation == Aggregate::kVLookup) {
      if (cmd.arguments.size() < 3 || cmd.arguments.size() > 4) return {};
      auto key = scalar_argument(0);
      if (!key || !key->Operand()) return key;
      const auto* table = std::get_if<SheetCommand::RangeArgument>(&cmd.arguments[1]);
      if (!table) return {};
      auto column = scalar_argument(2);
      if (!column || !column->Operand()) return column;
      auto index = OperandNumber(*column->Operand());
      if (!index || !std::isfinite(*index) || *index < 1) return FormulaResult{"#VALUE!"};
      if (std::trunc(*index) > table->cells.last.column - table->cells.first.column + 1) return FormulaResult{"#REF!"};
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
      keys.last.column = keys.first.column;
      // Exact lookups on a shared first column can reuse the prefix already scanned
      // in this calculation. Wildcards must still compare in worksheet order.
      auto fold = [](SheetOperand value) {
        if (auto* text = std::get_if<std::u16string>(&value)) *text = base::i18n::FoldCase(*text);
        return value;
      };
      auto* cache = approximate || pattern ? nullptr : &results.lookups[{table->sheet, keys.first, keys.last.row}];
      if (cache && cache->scanning) cache = nullptr;
      const auto wanted = fold(needle);
      const int result_col = keys.first.column + static_cast<int>(*index) - 1;
      if (cache) {
        auto found = cache->first_row.find(wanted);
        if (found != cache->first_row.end()) return read_cell(table->sheet, {found->second, result_col});
        if (cache->last_scanned >= keys.last.row) return FormulaResult{"#N/A"};
        keys.first.row = std::max(keys.first.row, cache->last_scanned + 1);
        cache->scanning = true;
      }
      int match = 0;
      Calculation failure;
      bool past_key = false;
      auto compare = [&](CellAddress address) {
        bool blank = false;
        auto value = read_cell(table->sheet, address, false, &blank);
        if (!value || !value->Operand()) { failure = value; return false; }
        const auto item = *value->Operand();
        if (approximate) {
          if (blank || item.index() != needle.index()) return true;
          past_key = CompareOperands(item, needle) > 0;
          if (!past_key) match = address.row;
          return !past_key;
        }
        const auto* text = std::get_if<std::u16string>(&item);
        if (cache) {
          auto found = cache->first_row.try_emplace(fold(item), address.row).first;
          cache->last_scanned = address.row;
          if (found->first == wanted) match = found->second;
        } else if (pattern ? text && RE2::FullMatch(base::UTF16ToUTF8(*text), *pattern) : CompareOperands(needle, item) == 0) {
          match = address.row;
        }
        return !match;
      };
      bool check_pending = pending && pending->sheet == table->sheet && keys.Contains(pending->address);
      bool complete = VisitSheetCells(table->sheet, keys, [&](const Block& cell) {
        if (check_pending && pending->address.row <= cell.row) {
          check_pending = false;
          if (!compare(pending->address)) return false;
          if (pending->address.row == cell.row) return true;
        }
        return compare({cell.row, cell.column});
      }, &visits);
      if (complete && check_pending) complete = compare(pending->address);
      if (cache) {
        cache->scanning = false;
        if (complete) cache->last_scanned = keys.last.row;
      }
      if (approximate && !complete && !past_key) return failure;
      if (!match) return complete || past_key ? Calculation(FormulaResult{"#N/A"}) : failure;
      return read_cell(table->sheet, {match, result_col});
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
    if (cmd.operation == Aggregate::kIf || cmd.operation == Aggregate::kIfError || cmd.operation == Aggregate::kIfNa) {
      auto argument = [&](size_t i) -> Calculation {
        const auto* branch = std::get_if<SheetCommand::Subexpression>(&cmd.arguments[i]);
        return branch ? self(self, current_sheet, **branch, depth + 1, cmd.operation != Aggregate::kIf) : Calculation{};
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
        if (ref.sheet >= worksheet_styles.size() || !ref.cells.IsValid()) return false;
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
        case Aggregate::kVLookup:
        case Aggregate::kRow:
        case Aggregate::kIndirect:
        case Aggregate::kToday:
        case Aggregate::kMonth:
        case Aggregate::kYear:
        case Aggregate::kLeft:
        case Aggregate::kRight:
        case Aggregate::kMid:
        case Aggregate::kReplace:
        case Aggregate::kSearch:
        case Aggregate::kFind:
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
      for (const auto& array : worksheet_styles[source].array_results)
        if (array.first.row <= range.last.row && range.first.row <= array.last.row &&
            array.first.column <= range.last.column && range.first.column <= array.last.column) return false;
      const bool includes_pending = pending && pending->sheet == source && range.Contains(pending->address);
      const auto& styles = worksheet_styles[source];
      auto skip_row = [&](int row) {
        return subtotal && (styles.filtered_rows.contains(row) || (omit_hidden && styles.RowHidden(row)));
      };
      if (includes_pending && !skip_row(pending->address.row)) {
        if (subtotal && styles.uncertain_filter_rows.contains(pending->address.row)) return false;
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
        if (subtotal && styles.uncertain_filter_rows.contains(cell.row)) return false;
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
        auto nested = CellCommand(cell);
        if (subtotal && nested && ContainsFunction(*nested, Aggregate::kSubtotal)) return true;
        if (operation == Aggregate::kCountA) {
          if (nested || cell.HasStoredFormula() || ScalarValue(cell, {})) ++count;
          return true;
        }
        const auto* held = nested && !force ? HeldResult(cell, *nested) : nullptr;
        if (held) operand = *held;
        else if (nested && nested->operation != Aggregate::kUnevaluated && (force || !CurrentFormulaCache(cell))) {
          auto [it, inserted] = results.cells.try_emplace({source, address});
          if (inserted && depth < 128) it->second = self(self, source, *nested, depth + 1);
          operand = it->second;
          if (!operand) return false;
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
          auto result = self(self, current_sheet, **nested, depth + 1);
          if (!result) return {};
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
  return evaluate(evaluate, section, command, 0);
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
      if (edges) {
        const std::array<size_t, 4> side{
            cell.column == region.first.column ? 0u : 5u, cell.column == region.last.column ? 1u : 5u,
            cell.row == region.first.row ? 2u : 4u, cell.row == region.last.row ? 3u : 4u};
        for (size_t i = 0; i < side.size(); ++i)
          if (element.edges[side[i]].kind != CellBorder::kAbsent) (*edges)[i] = element.edges[side[i]];
      }
    };
    auto apply = [&](T::Area area, CellRange region) { overlay(table.elements[area], region); };
    apply(T::kWhole, range);
    CellRange body = range;
    body.first.row += table.header;
    body.last.row -= table.total;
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
  auto evaluate = [&](std::string_view expression, CellAddress origin) {
    auto shifted = RewriteFormula(expression, origin, target, FormulaUse::kDisplay);
    auto command = ParseCellArithmetic(std::string_view(shifted).substr(1), *this, cell.section, true, target);
    return command ? Evaluate(cell.section, *command) : Calculation{};
  };
  auto matches = [&](const ConditionalCellRule& rule, CellAddress origin) {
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
    if (!rule.expression.empty()) return FormulaIsTrue(evaluate(rule.expression, origin));
    auto first = evaluate(rule.first, origin);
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
    auto second = evaluate(rule.second, origin);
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
      if (!style.icon) style.icon = CellIcon{*rule.icons, static_cast<int>(level), rule.show_value, sheet.right_to_left};
      return true;
    }
    if (!std::ranges::is_sorted(limits)) return false;
    if (rule.data_bar) {
      const double low = limits.front(), high = limits.back();
      const double clamped = std::clamp(value, low, high);
      const double ratio = high == low ? 1 : std::isfinite(high - low) ? (clamped - low) / (high - low) :
          (clamped / 2 - low / 2) / (high / 2 - low / 2);
      if (!style.bar) style.bar = CellDataBar{rule.scale.front().rgb,
          std::lerp(rule.min_length / 100., rule.max_length / 100., ratio), rule.show_value, sheet.right_to_left};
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
  for (const auto& rule : rules) {
    const auto& ranges = sheet.conditional_ranges[rule.range_group];
    if (!std::ranges::any_of(ranges, [&](const auto& range) { return range.Contains(target); })) continue;
    if (!rule.scale.empty()) {
      auto n = numeric(cell, calculated);
      if (!n || !apply_scale(rule, ranges, *n)) continue;
    } else if (rule.statistic != ConditionalCellRule::Statistic::kNone) {
      auto value = numeric(cell, calculated);
      if (!value || !rank_matches(rule, ranges, *value)) continue;
    } else if (rule.frequency != ConditionalCellRule::Frequency::kNone) {
      if (!frequency_matches(rule, ranges)) continue;
    } else if (!matches(rule, ranges.front().first)) continue;
    if (rule.style) {
      const auto& dxf = differential_styles[*rule.style];
      if (!style.number_format) style.number_format = dxf.number_format;
      if (!style.fill) style.fill = dxf.fill;
      if (!style.foreground) style.foreground = dxf.foreground;
      if (!style.bold) style.bold = dxf.bold;
      if (!style.italic) style.italic = dxf.italic;
    }
    if (rule.stop) break;
  }
  return style;
}

bool CellValidation::VisitChoices(const OfficeDocument& document, CellAddress target, base::FunctionRef<bool(const std::u16string&)> visit) const {
  if (!list_source) return std::ranges::all_of(choices, visit);
  const auto range = list_source->Resolve(ranges.front().first, target);
  if (!range || (range->first.row != range->last.row && range->first.column != range->last.column)) return true;
  return document.VisitSheetCells(list_source->sheet, *range, [&](const Block& cell) {
    if (cell.HasStoredFormula() || document.EnteredFormula(cell)) {
      if (auto result = document.CalculatedValue(cell)) return visit(base::UTF8ToUTF16(result->Serialize()));
      if (!document.CurrentFormulaCache(cell)) return true;
    }
    return visit(cell.CellValueText());
  });
}

bool CellValidation::Accepts(std::u16string_view text, const OfficeDocument& document,
                             CellAddress target, std::optional<double> date, double lower, double upper) const {
  if (type == Type::kAny) return true;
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

CellAddress WorksheetStyles::Anchor(CellAddress address) const {
  for (const auto& range : merges)
    if (range.Contains(address)) return range.first;
  return address;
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

bool OfficeDocument::VisitSheetCells(size_t sheet, CellRange range, base::FunctionRef<bool(const Block&)> visit,
                                    size_t* formula_visits) const {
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
      !(for_selection && styles.protected_contents && CellRange{address, address}.IsValid() &&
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
    block.editable = writable;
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
  copy->sheet_tables = sheet_tables;
  copy->worksheet_styles = worksheet_styles;
  copy->differential_styles = differential_styles;
  copy->calculation_generation_ = calculation_generation_;
  copy->cell_styles = cell_styles;
  copy->number_formats = number_formats;
  copy->sheet_locked = sheet_locked;
  copy->reserved_cells = reserved_cells;
  copy->date1904 = date1904;
  copy->calculation_complete = calculation_complete;
  copy->full_precision = full_precision;
  copy->manual_calculation = manual_calculation;
  copy->held_calculations_ = held_calculations_;
  copy->next_cell_id_ = next_cell_id_;
  copy->next_revision_ = next_revision_;
  // Formula caches on the private model use the same starting revision.
  copy->script_revision_ = CellValueRevision();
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
          for (const auto& merge : styles.merges) {
            if (!merge.Contains(pos)) continue;
            next = backwards ? (horizontal ? merge.first.column : merge.first.row) :
                               (horizontal ? merge.last.column : merge.last.row) + 1;
            if (next == *b) next += step;
            break;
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
  if (worksheet_styles[section].InPivot(cell)) return false;
  if ((cmd.operation != Aggregate::kUnevaluated && (cmd.arguments.empty() ? cmd.range.Contains(cell) :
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
  auto value = Evaluate(section, cmd);
  result.sheet_formula = SheetFormula{section, cmd, value, next_revision_ + 1};
  result.sheet_formula->command.target = cell;
  result.sheet_value = SheetValue::kFormula;
  result.editable = false;
  result.original_formula_value.reset();
  result.runs.clear();
  result.formula_text = worksheet_styles[section].protected_contents && cell_styles[result.cell_style].hidden
      ? std::u16string() : base::UTF8ToUTF16("=" + cmd.Formula());
  result.boolean_cell = value && std::holds_alternative<bool>(value->value);
  result.calculate_always = result.date_cache = false;
  result.string_cache = value && std::holds_alternative<std::u16string>(value->value);
  result.error_cache = value && std::holds_alternative<std::string>(value->value);
  result.numeric_cache = value && value->Number().has_value();
  result.formula_cache = value.has_value();
  auto& run = result.runs.emplace_back();
  if (value) run.text = base::UTF8ToUTF16(value->Serialize());
  change.new_paragraphs.push_back(std::move(result));
  ReplaceParagraphs(index, change.old_paragraphs.size(), change.new_paragraphs);
  Record(std::move(change));
  return index;
}
}  // namespace croffice
