#ifndef CROFFICE_ENGINE_SHEET_COMMANDS_H_
#define CROFFICE_ENGINE_SHEET_COMMANDS_H_

#include <algorithm>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "base/functional/callback_helpers.h"

namespace croffice {

[[nodiscard]] base::ScopedClosureRunner ProfileSheetFormulas(const char* phase);

struct CellAddress {
  int row = 1;     // Excel row numbers start at 1.
  int column = 0;  // A is column 0.
  auto operator<=>(const CellAddress&) const = default;
  CellAddress OffsetAlong(bool vertical, int offset) const {
    return {row + (vertical ? offset : 0), column + (vertical ? 0 : offset)};
  }
  std::string Name() const;
  static std::optional<CellAddress> Parse(std::string_view text, bool allow_lowercase = true);
};

struct CellRange {
  CellAddress first, last;
  int Width() const { return last.column - first.column + 1; }
  int Height() const { return last.row - first.row + 1; }
  int64_t CellCount() const { return int64_t(Width()) * Height(); }
  CellAddress AddressAt(int index) const {
    return {first.row + index / Width(), first.column + index % Width()};
  }
  CellRange Intersection(const CellRange& other) const {
    return {{std::max(first.row, other.first.row), std::max(first.column, other.first.column)},
            {std::min(last.row, other.last.row), std::min(last.column, other.last.column)}};
  }
  bool IsValid() const;
  bool Contains(CellAddress cell) const;
  bool operator==(const CellRange&) const = default;
  static std::optional<CellRange> Parse(std::string_view text);
};

inline constexpr bool FitsExcelCell(std::u16string_view text) { return text.size() <= 32767; }
inline constexpr bool FitsExcelEntry(std::u16string_view text) {
  if (text.starts_with(u'\'')) text.remove_prefix(1);
  return FitsExcelCell(text);
}

std::string CopyColumnFormula(std::string_view expression, CellAddress origin, CellAddress target);

std::u16string DisplayCellFormula(std::string_view expression);

std::optional<double> ParseSheetNumber(std::string_view text);

std::chrono::year_month_day ExcelCalendarDate(double serial, bool date1904);
std::optional<std::string> ExcelTimestamp(double serial, bool date1904);
std::optional<double> ExcelDateSerial(std::string_view iso, bool date1904);

enum class Aggregate { kProduct, kLookup, kSum, kUpper, kLower, kDateValue, kTimeValue, kRandArray, kTextValue, kExact, kDatabaseGet, kNumberValue, kDatabaseSum, kDatabaseCount, kDatabaseCountA, kDatabaseAverage, kSumProduct, kMmult, kAverage, kMedian, kLarge, kSmall, kPercentileInc, kPercentileExc, kFrequency, kRankEq, kRankAvg, kPercentRankInc, kPercentRankExc, kIsFormula, kQuartileInc, kQuartileExc, kStdevS, kStdevP, kVarS, kVarP, kMin, kMax, kCount, kCountA, kCountIf, kSumIf, kCountIfs, kIsEven, kIsOdd, kAbs, kSign, kRound, kRoundUp, kRoundDown, kInt, kTrunc, kMod, kPv, kFv, kRand, kRandBetween, kRate, kNper, kPmt, kIpmt, kPpmt, kText, kLen, kTrim, kHyperlink, kFind, kSearch, kRegexTest, kRegexExtract, kRegexReplace, kSingle, kLeft, kRight, kVLookup, kHLookup, kXLookup, kIndex, kMatch, kXMatch, kFilter, kUnique, kSort, kSortBy, kSequence, kHStack, kVStack, kTranspose, kToRow, kToCol, kExpand, kWrapRows, kWrapCols, kTextBefore, kTextAfter, kChooseRows, kChooseCols, kGetPivotData, kTake, kDrop, kRows, kColumns, kRow, kColumn, kIndirect, kOffset, kRange, kIndexAreas, kToday, kNow, kWorkday, kNetworkdays, kWorkdayIntl, kNetworkdaysIntl, kDate, kTime, kHour, kMinute, kSecond, kEDate, kEoMonth, kDays, kDateDif, kSheet, kSheets, kCorrel, kDays360, kCeilingMath, kFloorMath, kMRound, kPower, kSqrt, kYearFrac, kWeekday, kWeekNum, kIsoWeekNum, kSubstitute, kDay, kMonth, kYear, kMid, kReplace, kCountBlank, kAverageIf, kAverageIfs, kMaxIfs, kMinIfs, kSumIfs, kSubtotal, kAggregate, kMap, kByRow, kByCol, kScan, kReduce, kMirr, kXirr, kXnpv, kIrr, kNpv, kLet, kLetVariable, kTextSplit, kTextJoin, kConcat, kAnd, kOr, kNot, kFormulaText, kPhonetic, kIsBlank, kIsNumber, kIsLogical, kIsNonText, kIsRef, kIsText, kIsError, kIsErr, kErrorType, kIsNa, kIfs, kChoose, kSwitch, kIf, kIfError, kIfNa, kArithmetic, kUnevaluated };
enum class SheetValue { kBlank, kNumber, kText, kDate, kOther, kError, kFormula };

struct FormulaResult;

inline bool IsElementwiseMath(Aggregate op) {
  return op == Aggregate::kIsEven || op == Aggregate::kIsOdd || op == Aggregate::kMRound || op == Aggregate::kPower || op == Aggregate::kSqrt || op == Aggregate::kFloorMath || op == Aggregate::kCeilingMath;
}

inline bool IsTypePredicate(Aggregate op) {
  return op == Aggregate::kIsLogical || op == Aggregate::kIsNonText || op == Aggregate::kIsRef ||
         op == Aggregate::kIsBlank || op == Aggregate::kIsNumber || op == Aggregate::kIsText ||
         op == Aggregate::kIsError || op == Aggregate::kIsNa || op == Aggregate::kIsErr || op == Aggregate::kErrorType;
}

struct SheetCommand {
  Aggregate operation;
  CellRange range;
  std::optional<CellAddress> target;
  std::string expression;
  struct ErrorLiteral { std::string code; };
  struct RangeArgument {
    size_t sheet;
    CellRange cells;
    int implicit_row = 0;  // Calculated-column intersection before argument context is resolved.
    bool spill_anchor = false;
    bool current_table_row = false;
    // A1 components that move when a conditional formatting rule is copied.
    enum Axis { kFirstRow = 1, kFirstColumn = 2, kLastRow = 4, kLastColumn = 8 };
    unsigned char relative_axes = 0;
  };
  enum class Operator { kAdd, kSubtract, kMultiply, kDivide, kNegate, kPercent, kPower, kConcat, kEqual,
                        kNotEqual, kLess, kGreater, kLessEqual, kGreaterEqual };
  using Subexpression = std::shared_ptr<const SheetCommand>;
  struct ArrayConstant {
    int columns = 0;
    std::vector<FormulaResult> cells;
  };
  using ArrayArgument = std::shared_ptr<const ArrayConstant>;
  using Argument = std::variant<double, bool, std::string, RangeArgument, ErrorLiteral, Operator, Subexpression, ArrayArgument>;
  std::vector<Argument> arguments;
  CellAddress reference_origin{0, 0};
  bool omitted_lookup_value = false;
  bool omitted_lookup_fallback = false;
  // Numeric arguments produced by ROW() or ROW(table[@column]).
  std::vector<size_t> current_row_arguments;
  bool needs_reference_origin = false;
  bool variable_may_spill = false;
  bool omitted_accumulator = false;
  bool MaySpill() const;
  std::string Formula() const;
  std::string StorageFormula() const;
};

class OfficeDocument;
bool IsSheetLambdaDefinition(std::string_view value);
std::optional<SheetCommand> ParseCellArithmetic(std::string_view expression, const OfficeDocument& doc,
                                                size_t sheet, bool comparisons = false, CellAddress origin = {0, 0});

struct CellBoundReference {
  CellAddress address;
  bool fixed_row, fixed_column;
  CellAddress Resolve(CellAddress origin, CellAddress target) const;
  static std::optional<CellBoundReference> Parse(std::string_view token);
};

bool CompareCellNumber(std::string_view comparison, long double value, double first, double second, bool fallback);

using SheetOperand = std::variant<std::monostate, double, std::u16string, bool>;

std::string_view ApplySheetOperator(SheetCommand::Operator op, std::vector<SheetOperand>& operands);

// A missing result means this engine cannot evaluate the expression.
struct FormulaResult {
  // UTF-8 strings are Excel error codes. Text and logical caches have their
  // own types so a reference can preserve them without numeric coercion.
  std::variant<double, std::string, std::u16string, bool> value;
  std::optional<SheetOperand> Operand() const;
  std::optional<double> Number() const;
  std::string Serialize() const;
  bool operator==(const FormulaResult&) const = default;
};
using Calculation = std::optional<FormulaResult>;

struct SheetFormula {
  size_t sheet;
  SheetCommand command;
  Calculation cached_result;
  uint64_t revision = 0;
};

}  // namespace croffice
#endif
