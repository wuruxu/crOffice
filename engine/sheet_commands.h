#ifndef CROFFICE_ENGINE_SHEET_COMMANDS_H_
#define CROFFICE_ENGINE_SHEET_COMMANDS_H_

#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace croffice {

struct CellAddress {
  int row = 1;     // Excel row numbers start at 1.
  int column = 0;  // A is column 0.
  auto operator<=>(const CellAddress&) const = default;
  std::string Name() const;
  static std::optional<CellAddress> Parse(std::string_view text, bool allow_lowercase = true);
};

struct CellRange {
  CellAddress first, last;
  bool IsValid() const;
  bool Contains(CellAddress cell) const;
  bool operator==(const CellRange&) const = default;
  static std::optional<CellRange> Parse(std::string_view text);
};

inline constexpr bool FitsExcelCell(std::u16string_view text) { return text.size() <= 32767; }

std::string CopyColumnFormula(std::string_view expression, CellAddress origin, CellAddress target);

std::optional<double> ParseSheetNumber(std::string_view text);

std::optional<double> ExcelDateSerial(std::string_view iso, bool date1904);

enum class Aggregate { kSum, kAverage, kMin, kMax, kCount, kCountA, kCountIf, kSumIf, kCountIfs, kRound, kMod, kLen, kTrim, kFind, kSearch, kLeft, kRight, kVLookup, kRow, kIndirect, kToday, kMonth, kYear, kMid, kReplace, kCountBlank, kAverageIf, kAverageIfs, kSumIfs, kSubtotal, kAnd, kOr, kNot, kIsBlank, kIsNumber, kIsText, kIsError, kIsNa, kIf, kIfError, kIfNa, kArithmetic, kUnevaluated };
enum class SheetValue { kBlank, kNumber, kText, kDate, kOther, kError, kFormula };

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
  };
  enum class Operator { kAdd, kSubtract, kMultiply, kDivide, kNegate, kPercent, kPower, kConcat, kEqual,
                        kNotEqual, kLess, kGreater, kLessEqual, kGreaterEqual };
  using Subexpression = std::shared_ptr<const SheetCommand>;
  using Argument = std::variant<double, bool, std::string, RangeArgument, ErrorLiteral, Operator, Subexpression>;
  std::vector<Argument> arguments;
  CellAddress reference_origin{0, 0};
  std::string Formula() const;
  std::string StorageFormula() const;
};

class OfficeDocument;
std::optional<SheetCommand> ParseCellArithmetic(std::string_view expression, const OfficeDocument& doc,
                                                size_t sheet, bool comparisons = false, CellAddress origin = {0, 0});

struct CellBoundReference {
  CellAddress address;
  bool fixed_row, fixed_column;
  CellAddress Resolve(CellAddress origin, CellAddress target) const;
  static std::optional<CellBoundReference> Parse(std::string_view token);
};

using SheetOperand = std::variant<std::monostate, double, std::u16string, bool>;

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
