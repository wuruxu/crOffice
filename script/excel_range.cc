#include "crOffice/script/excel_range.h"

#include "crOffice/engine/model.h"

#include <algorithm>
#include <cmath>

#include "base/json/json_writer.h"
#include "base/i18n/number_formatting.h"
#include "crOffice/grit/croffice_strings.h"
#include "ui/base/l10n/l10n_util.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"

namespace croffice {

bool HasExcelRowData(const Block& cell) {
  if (cell.runs.empty()) return false;
  const auto& run = cell.runs.front();
  if (run.input_type) return *run.input_type != CellInputType::kBlank;
  return cell.HasStoredFormula() || (cell.sheet_value == SheetValue::kText && !run.cleared_cell) ||
         !cell.CellValueText().empty();
}

namespace {

constexpr int kMaxCells = 65536;
constexpr size_t kPayloadLimit = 16u << 20;
using Result = std::optional<base::Value>;
using Writes = std::set<std::pair<size_t, CellAddress>>;

std::string Address(CellRange range) {
  return range.first.Name() + ":" + range.last.Name();
}

bool IsFormula(const OfficeDocument& model, const Block& cell) {
  return cell.HasStoredFormula() || model.EnteredFormula(cell).has_value();
}

bool IsLiteralText(const OfficeDocument& model, const Block& cell) {
  if (cell.runs.empty()) return false;
  const auto input = cell.runs.front().input_type;
  if (input) return *input == CellInputType::kText;
  if (cell.runs == cell.original) return cell.sheet_value == SheetValue::kText;
  return !IsFormula(model, cell) && !cell.IsBooleanValue() && !model.CellNumber(cell) && !cell.CellValueText().empty();
}

// Blank, typed scalar, or unavailable (including a formula error).
std::optional<SheetOperand> ValueOf(const OfficeDocument& model, const Block& cell) {
  if (!HasExcelRowData(cell)) return SheetOperand{};
  if (IsFormula(model, cell)) {
    if (auto calculated = model.CalculatedValue(cell)) return calculated->Operand();
    if (!model.CurrentFormulaCache(cell) || cell.error_cache) return {};
  }
  if (cell.runs.empty()) return SheetOperand{};
  if (!cell.runs.front().input_type && cell.sheet_value == SheetValue::kError) return {};
  if (cell.IsBooleanValue()) {
    const auto raw = cell.CellValueText();
    return raw == u"1" || base::EqualsCaseInsensitiveASCII(raw, u"true");
  }
  if (auto n = model.CellNumber(cell)) return *n;
  auto text = cell.CellValueText();
  if (!text.empty() || IsLiteralText(model, cell) || cell.string_cache) return text;
  return SheetOperand{};
}

base::Value Json(const SheetOperand& value) {
  if (const auto* text = std::get_if<std::u16string>(&value)) return base::Value(*text);
  if (const auto* number = std::get_if<double>(&value)) return base::Value(*number);
  if (const auto* flag = std::get_if<bool>(&value)) return base::Value(*flag);
  return base::Value();
}

base::DictValue Headers(CellRange range, int first, int last, const std::vector<std::u16string>& names) {
  base::DictValue out;
  out.Set("address", Address(range));
  const bool empty = first > last;
  out.Set("data", empty ? base::Value() : base::Value(Address({{first, range.first.column}, {last, range.last.column}})));
  base::ListValue columns;
  for (size_t i = 0; i < names.size(); ++i) {
    const int col = range.first.column + static_cast<int>(i);
    columns.Append(base::DictValue().Set("name", names[i]).Set("index", col)
        .Set("address", empty ? base::Value() : base::Value(Address({{first, col}, {last, col}}))));
  }
  out.Set("columns", std::move(columns));
  return out;
}

struct Condition {
  int column;
  std::string op;
  SheetOperand value;
  bool Matches(const SheetOperand& actual) const {
    if (op == "eq") return actual == value;
    if (op == "ne") return actual != value;
    if (value.index() != actual.index()) return false;
    if (op == "contains") return std::get<std::u16string>(actual).contains(std::get<std::u16string>(value));
    if (op == "gt") return actual > value;
    if (op == "gte") return actual >= value;
    if (op == "lt") return actual < value;
    return actual <= value;
  }
};

struct Statistics {
  int rows = 0, count = 0;
  double min = 0, max = 0;
  long double sum = 0;
  void Add(const SheetOperand& value) {
    ++rows;
    if (const auto* n = std::get_if<double>(&value)) {
      min = count ? std::min(min, *n) : *n;
      max = count ? std::max(max, *n) : *n;
      sum += *n;
      ++count;
    }
  }
  base::DictValue Metrics(const base::ListValue& metrics) const {
    base::DictValue out;
    for (const auto& metric : metrics) {
      const auto& key = metric.GetString();
      if (key == "rowCount") out.Set(key, rows);
      else if (key == "count") out.Set(key, count);
      else if (key == "sum") out.Set(key, static_cast<double>(sum));
      else if (!count) out.Set(key, base::Value());
      else if (key == "min") out.Set(key, min);
      else if (key == "max") out.Set(key, max);
      else out.Set(key, static_cast<double>(sum / count));
    }
    return out;
  }
};

std::string_view Underline(SheetUnderline mode) {
  switch (mode) {
    case SheetUnderline::kNone: return "none";
    case SheetUnderline::kSingle: return "single";
    case SheetUnderline::kDouble: return "double";
    case SheetUnderline::kSingleAccounting: return "singleAccounting";
    case SheetUnderline::kDoubleAccounting: return "doubleAccounting";
  }
}

base::DictValue Format(const OfficeDocument& model, size_t id) {
  const auto& style = model.cell_styles.at(id);
  auto color = [](std::optional<uint32_t> rgb) {
    return rgb ? base::Value(base::StringPrintf("#%06X", *rgb & 0xffffff)) : base::Value();
  };
  return base::DictValue().Set("bold", style.appearance.bold.value_or(false))
      .Set("italic", style.appearance.italic.value_or(false)).Set("color", color(style.appearance.foreground))
      .Set("fill", color(style.appearance.fill)).Set("name", style.font_name.empty() ? model.normal_font : style.font_name)
      .Set("size", style.font_points > 0 ? style.font_points : model.normal_font_points)
      .Set("underline", Underline(style.underline)).Set("wrapText", style.wrap_text)
      .Set("horizontalAlignment", style.horizontal.empty() ? "general" : style.horizontal)
      .Set("verticalAlignment", style.vertical.empty() ? "bottom" : style.vertical)
      .Set("numberFormat", model.CellFormatCode(id));
}

class RangeOperation {
 public:
  RangeOperation(OfficeDocument& model, const base::DictValue& req, size_t sheet,
                 Writes& writes, std::u16string& summary, std::string& error)
      : model_(model), req_(req), sheet_(sheet), writes_(writes), summary_(summary), error_(error) {}

  Result Run(std::string_view op) {
    if (op == "excelTables") {
      base::ListValue tables;
      for (const auto& [id, table] : model_.sheet_tables) {
        if (table.sheet != sheet_) continue;
        auto item = Headers(table.range, table.range.first.row + table.headers, table.range.last.row - table.totals,
                            table.column_names);
        item.Set("name", table.display_name);
        tables.Append(std::move(item));
      }
      return base::Value(std::move(tables));
    }
    const auto* addr = req_.FindString("address");
    const auto parsed = addr ? CellRange::Parse(*addr) : std::nullopt;
    if (!parsed) return Fail("Expected an A1 range.");
    const CellRange range = *parsed;
    if (op == "excelHeaders") {
      const auto header = req_.FindInt("headerRow").value_or(range.first.row);
      if (header < range.first.row || header > range.last.row) return Fail("Header row is outside the range.");
      std::vector<std::u16string> names(range.Width());
      size_t payload = 0;
      if (!model_.VisitSheetCells(sheet_, {{header, range.first.column}, {header, range.last.column}},
          [&](const Block& cell) {
            const auto value = ValueOf(model_, cell);
            if (!value) return false;
            if (auto* s = std::get_if<std::u16string>(&*value)) {
              names[cell.column - range.first.column] = *s;
              payload += s->size();
            }
            return payload <= kPayloadLimit / 2;
          })) return Fail("Cannot read headers.");
      return base::Value(Headers(range, header + 1, range.last.row, names));
    }
    if (op == "excelQuery") return Query(range);
    if (op == "excelReadPage") return ReadPage(range);
    if (op == "excelClearConstants") {
      std::vector<CellAddress> cells;
      const auto& styles = model_.worksheet_styles[sheet_];
      if (!model_.VisitStoredSheetCells(sheet_, range, [&](const Block& cell) {
            const CellAddress at{cell.row, cell.column};
            if (!HasExcelRowData(cell) || IsFormula(model_, cell) || model_.IsLookupChild(sheet_, at) ||
                std::ranges::any_of(styles.data_tables, [&](const auto& entry) { return entry.second.results.Contains(at); }) ||
                std::ranges::any_of(styles.array_results, [&](CellRange area) { return area.Contains(at); })) return true;
            if (cells.size() == kMaxCells) return false;
            cells.push_back(at);
            return true;
          })) return Fail("Clear at most 65536 populated cells at a time.");
      for (const auto at : cells)
        if (!Write(at, {}, CellInputType::kBlank)) return {};
      return base::Value(true);
    }
    if (op == "excelFind" || op == "excelReplace") return Search(range, op == "excelReplace");
    if (range.CellCount() > kMaxCells) return Fail("Use at most 65536 cells per edit or format read.");
    if (op == "excelFillFormula") {
      const auto* formula = req_.FindString("formula");
      if (!formula || !formula->starts_with('=') || formula->size() < 2 || base::UTF8ToUTF16(*formula).size() > 8193)
        return Fail("Expected an Excel formula starting with '='.");
      for (int i = 0; i < range.CellCount(); ++i) {
        const auto at = range.AddressAt(i);
        if (!WriteFormula(at, range.first, *formula)) return {};
      }
      return base::Value(true);
    }
    if (op == "excelCopy") return Copy(range);
    if (op == "excelFormat") {
      std::set<size_t> styles;
      auto ids = Styles(sheet_, range);
      for (const auto& item : ids) styles.insert(item.first);
      base::DictValue common = Format(model_, *styles.begin());
      for (auto it = std::next(styles.begin()); it != styles.end(); ++it) {
        auto other = Format(model_, *it);
        for (const auto [key, value] : other)
          if (*common.Find(key) != value) common.Set(key, base::Value());
      }
      return base::Value(std::move(common));
    }
    return Fail("Unknown Excel range operation.");
  }

 private:
  Result Fail(std::string message) {
    error_ = std::move(message);
    return {};
  }

  bool Write(CellAddress at, std::u16string text, CellInputType type) {
    bool changed = false;
    if (!model_.SetScriptCell(sheet_, at, std::move(text), type, changed)) {
      error_ = "Cannot write " + at.Name() + ". Check protection, formula, validation and merged cells.";
      return false;
    }
    if (changed) writes_.emplace(sheet_, at);
    return true;
  }

  bool WriteFormula(CellAddress at, CellAddress origin, std::string_view formula) {
    auto text = u"=" + base::UTF8ToUTF16(CopyColumnFormula(formula.substr(1), origin, at));
    if (text.size() > 8193 || text.size() > formula_units_left_) {
      error_ = "Translated formulas exceed the cell or operation limit.";
      return false;
    }
    formula_units_left_ -= text.size();
    return Write(at, std::move(text), CellInputType::kFormula);
  }

  std::vector<std::pair<size_t, size_t>> Styles(size_t sheet, CellRange range) const {
    const auto& tracks = model_.worksheet_styles[sheet];
    std::vector<std::pair<size_t, size_t>> ids;
    ids.reserve(range.CellCount());
    for (int i = 0; i < range.CellCount(); ++i) {
      const auto at = range.AddressAt(i);
      const size_t pos = model_.CellPosition(sheet, at);
      if (pos < model_.blocks.size()) {
        const auto& cell = model_.blocks[pos];
        if (cell.section == sheet && cell.row == at.row && cell.column == at.column) {
          ids.emplace_back(cell.cell_style, cell.original_cell_style.value_or(cell.cell_style));
          continue;
        }
      }
      auto scalar = tracks.scalars->find(at);
      const auto style = scalar == tracks.scalars->end() ? tracks.At(at) : scalar->second.style;
      ids.emplace_back(style, style);
    }
    return ids;
  }

  using Row = std::map<int, SheetOperand>;
  bool VisitRows(CellRange range, std::set<int> needed, base::FunctionRef<bool(int, Row&)> visit);
  Result Query(CellRange range);
  Result ReadPage(CellRange range);
  Result Search(CellRange range, bool replace);
  Result Copy(CellRange destination);

  OfficeDocument& model_;
  const base::DictValue& req_;
  size_t sheet_;
  size_t formula_units_left_ = kPayloadLimit / 2;
  Writes& writes_;
  std::u16string& summary_;
  std::string& error_;
};

bool RangeOperation::VisitRows(CellRange range, std::set<int> needed, base::FunctionRef<bool(int, Row&)> visit) {
  const auto reject = [&](const char* reason) { error_ = reason; return false; };
  const auto valid = [&](int c) { return c >= range.first.column && c <= range.last.column; };
  const auto* filters = req_.FindList("conditions");
  if (!filters || filters->size() > 32) return reject("Invalid filter conditions.");
  std::vector<Condition> conditions;
  for (const auto& item : *filters) {
    const auto* spec = item.GetIfDict();
    if (!spec) return reject("Invalid condition.");
    const auto col = spec->FindInt("column");
    const auto* op = spec->FindString("op");
    const auto* raw = spec->Find("value");
    if (!col || !valid(*col) || !op || !raw) return reject("Invalid condition.");
    SheetOperand value;
    if (raw->is_string()) value = base::UTF8ToUTF16(raw->GetString());
    else if (auto number = raw->GetIfDouble()) value = *number;
    else if (raw->is_bool()) value = raw->GetBool();
    else if (!raw->is_none()) return reject("Expected a scalar condition value.");
    if (*op == "contains") {
      if (!raw->is_string()) return reject("contains requires a string.");
    } else if (*op != "eq" && *op != "ne") {
      if ((*op != "gt" && *op != "gte" && *op != "lt" && *op != "lte") ||
          (!raw->is_string() && !raw->GetIfDouble())) return reject("Invalid comparison.");
    }
    needed.insert(*col);
    conditions.push_back({*col, *op, std::move(value)});
  }
  std::map<int, SheetOperand> row;
  std::set<int> unavailable;
  const bool visible = req_.FindBool("visibleRows").value_or(false);
  int current_row = 0;
  bool hidden = false;
  bool populated = false;
  const auto finish_row = [&] {
    if (!populated) return true;
    for (const auto& condition : conditions)
      if (!unavailable.contains(condition.column) && !condition.Matches(row[condition.column])) return true;
    // A matching lookahead row can start the next page even if a projected
    // value there cannot be read. Filter values must still be known.
    if (std::ranges::any_of(conditions, [&](const Condition& c) { return unavailable.contains(c.column); })) {
      error_ = "Unavailable filter value on row " + base::NumberToString(current_row) + ".";
      return false;
    }
    if (!visit(current_row, row)) return false;
    if (!unavailable.empty()) {
      error_ = "Unavailable or erroneous value at " + CellAddress{current_row, *unavailable.begin()}.Name() + ".";
      return false;
    }
    return true;
  };
  if (!req_.FindBool("empty").value_or(false) && !model_.VisitSheetCells(sheet_, range, [&](const Block& cell) {
        if (current_row != cell.row) {
          if (!finish_row()) return false;
          current_row = cell.row;
          hidden = visible && model_.worksheet_styles[sheet_].RowHidden(current_row);
          row.clear();
          unavailable.clear();
          populated = false;
        }
        if (hidden) return true;
        populated |= HasExcelRowData(cell);
        if (needed.contains(cell.column)) {
          auto v = ValueOf(model_, cell);
          if (v) row[cell.column] = std::move(*v);
          else unavailable.insert(cell.column);
        }
        return true;
      })) return false;
  return finish_row();
}

Result RangeOperation::ReadPage(CellRange range) {
  const auto* columns = req_.FindList("columns");
  const auto limit = req_.FindInt("limit");
  const auto cursor = req_.FindInt("cursor");
  if (!columns || columns->empty() || columns->size() > 16384 || !limit || *limit < 1 ||
      static_cast<size_t>(*limit) > kMaxCells / columns->size()) return Fail("Invalid projection or page size.");
  if (cursor) {
    if (*cursor < range.first.row || *cursor > range.last.row) return Fail("Page cursor outside the source range.");
    range.first.row = *cursor;
  }
  std::vector<int> projection;
  for (const auto& column : *columns) {
    auto c = column.GetIfInt();
    if (!c || *c < range.first.column || *c > range.last.column) return Fail("Invalid projection column.");
    projection.push_back(*c);
  }
  base::ListValue rows;
  std::optional<int> next;
  size_t units = 0;
  const bool complete = VisitRows(range, {projection.begin(), projection.end()}, [&](int number, Row& row) {
    if (rows.size() == static_cast<size_t>(*limit)) { next = number; return false; }
    size_t row_units = 0;
    for (int col : projection)
      if (const auto* text = std::get_if<std::u16string>(&row[col])) row_units += text->size();
    if (units + row_units > kPayloadLimit / 2) {
      if (rows.empty()) error_ = "Read fewer columns from this row.";
      else next = number;
      return false;
    }
    units += row_units;
    base::ListValue values;
    for (int col : projection) values.Append(Json(row[col]));
    rows.Append(base::DictValue().Set("rowNumber", number).Set("values", std::move(values)));
    return true;
  });
  if (!complete && !next) return Fail(error_.empty() ? "Cannot read worksheet rows." : error_);
  return base::Value(base::DictValue().Set("rows", std::move(rows))
      .Set("nextCursor", next ? base::Value(*next) : base::Value()));
}

Result RangeOperation::Query(CellRange range) {
  const auto* metrics = req_.FindList("metrics");
  const auto value_col = req_.FindInt("valueColumn");
  const auto group_col = req_.FindInt("groupColumn");
  const auto valid = [&](int c) { return c >= range.first.column && c <= range.last.column; };
  if (!metrics || metrics->empty() || metrics->size() > 6 || !value_col || !valid(*value_col) ||
      (group_col && !valid(*group_col))) return Fail("Invalid query columns or metrics.");
  bool needs_value = false;
  for (const auto& item : *metrics) {
    const auto* key = item.GetIfString();
    if (!key || (*key != "sum" && *key != "count" && *key != "min" && *key != "max" &&
                 *key != "rowCount" && *key != "average")) return Fail("Unknown summary metric.");
    needs_value |= *key != "rowCount";
  }
  std::set<int> needed;
  if (needs_value) needed.insert(*value_col);
  if (group_col) needed.insert(*group_col);
  std::map<SheetOperand, Statistics> groups;
  if (!group_col) groups.try_emplace(SheetOperand{});
  size_t group_units = 0;
  const SheetOperand blank;
  if (!VisitRows(range, std::move(needed), [&](int row_number, Row& row) {
        const auto& key = group_col ? row[*group_col] : blank;
        auto [it, inserted] = groups.try_emplace(key);
        if (inserted) {
          if (const auto* text = std::get_if<std::u16string>(&key)) group_units += text->size();
          if (groups.size() > 65536 || group_units > kPayloadLimit / 2) return false;
        }
        it->second.Add(row[*value_col]);
        return true;
      })) return Fail(error_.empty() ? "Query exceeds the group limit." : error_);
  base::ListValue rows;
  std::u16string preview;
  const bool needs_sum = std::ranges::any_of(*metrics, [](const base::Value& m) { return m.GetString() == "sum"; });
  for (const auto& [key, stats] : groups) {
    if (needs_sum && !std::isfinite(static_cast<double>(stats.sum))) return Fail("Summary exceeds the numeric range.");
    auto item = stats.Metrics(*metrics);
    if (group_col) item.Set("key", Json(key));
    if (rows.size() < 5) {
      if (!preview.empty()) preview += u"  ·  ";
      preview += base::UTF8ToUTF16(base::WriteJson(item).value_or("")).substr(0, 180);
    }
    if (!group_col) {
      summary_ = std::move(preview);
      return base::Value(std::move(item));
    }
    rows.Append(std::move(item));
  }
  if (rows.size() > 5) preview += u"  …";
  summary_ = preview.empty() ? u"[]" : std::move(preview);
  return base::Value(std::move(rows));
}

Result RangeOperation::Search(CellRange range, bool replace) {
  const auto* needle = req_.FindString("needle");
  const auto* replacement = req_.FindString("replacement");
  if (!needle || needle->empty() || (replace && !replacement)) return Fail("Specify a nonempty text to find.");
  const auto whole = req_.FindBool("wholeCell").value_or(true);
  const auto limit = req_.FindInt("limit").value_or(1000);
  if (limit < 1 || limit > kMaxCells) return Fail("Invalid search result limit.");
  const auto old_text = base::UTF8ToUTF16(*needle);
  const auto new_text = replace ? base::UTF8ToUTF16(*replacement) : std::u16string();
  base::ListValue found;
  std::vector<std::pair<CellAddress, std::u16string>> changes;
  int matched = 0;
  size_t units = 0;
  bool reached_limit = false;
  if (!model_.VisitStoredSheetCells(sheet_, range, [&](const Block& cell) {
        if (!IsLiteralText(model_, cell)) return true;
        const auto text = cell.CellValueText();
        if (whole ? text != old_text : text.find(old_text) == text.npos) return true;
        const CellAddress at{cell.row, cell.column};
        if (model_.IsLookupChild(sheet_, at)) return true;
        ++matched;
        if (!replace) {
          found.Append(at.Name());
          reached_limit = static_cast<int>(found.size()) == limit;
          return !reached_limit;
        }
        if (old_text == new_text) return true;
        std::u16string changed;
        size_t start = 0;
        for (auto pos = text.find(old_text); pos != text.npos; pos = text.find(old_text, start)) {
          if (changed.size() + pos - start + new_text.size() > 32767) return false;
          changed.append(text, start, pos - start);
          changed += new_text;
          start = pos + old_text.size();
        }
        changed.append(text, start);
        units += changed.size();
        if (!FitsExcelCell(changed) || units > kPayloadLimit / 2 || changes.size() == kMaxCells) return false;
        changes.emplace_back(at, std::move(changed));
        return true;
      }) && !reached_limit) return Fail("Replacement exceeds the cell or operation limit.");
  if (!replace) {
    summary_ = base::NumberToString16(found.size()) + (reached_limit ? u"+" : u"");
    for (size_t i = 0; i < std::min<size_t>(5, found.size()); ++i)
      summary_ += u"  " + base::UTF8ToUTF16(found[i].GetString());
    return base::Value(std::move(found));
  }
  for (auto& [at, text] : changes)
    if (!Write(at, std::move(text), CellInputType::kText)) return {};
  summary_ = l10n_util::GetStringFUTF16(IDS_CROFFICE_SHEET_REPLACEMENTS, base::FormatNumber(matched),
                                        base::FormatNumber(changes.size()));
  return base::Value(base::DictValue().Set("matched", matched).Set("replaced", static_cast<int>(changes.size())));
}

Result RangeOperation::Copy(CellRange destination) {
  const auto source_sheet = req_.FindInt("sourceSheet");
  const auto* address = req_.FindString("sourceAddress");
  const auto source = address ? CellRange::Parse(*address) : std::nullopt;
  const auto* mode = req_.FindString("mode");
  if (!source_sheet || *source_sheet < 0 || !std::ranges::binary_search(model_.visible_sheets, size_t(*source_sheet)) ||
      !source || source->Width() != destination.Width() || source->Height() != destination.Height() || !mode)
    return Fail("Copy requires equal-sized ranges on visible sheets.");
  if (*mode == "formats") {
    const auto styles = Styles(*source_sheet, *source);
    for (int i = 0; i < destination.CellCount(); ++i) {
      bool changed = false;
      const auto at = destination.AddressAt(i);
      if (!model_.CopyScriptCellStyle(sheet_, at, styles[i].first, styles[i].second, changed))
        return Fail("Cannot copy format to " + at.Name() + ".");
      if (changed) writes_.emplace(sheet_, at);
    }
    return base::Value(true);
  }
  if (*mode != "formulas" && *mode != "values") return Fail("Unknown copy mode.");
  const bool formulas = *mode == "formulas";
  std::vector<SheetOperand> contents(source->CellCount());
  size_t units = 0;
  auto capture = [&](const Block& cell) {
    auto& value = contents[(cell.row - source->first.row) * source->Width() + cell.column - source->first.column];
    if (formulas) {
      if (!IsFormula(model_, cell)) return true;
      auto formula = model_.FormulaTooltip(cell);
      if (formula.empty() || formula.front() != u'=') return false;
      value = std::move(formula);
    } else {
      auto v = ValueOf(model_, cell);
      if (!v) return false;
      value = std::move(*v);
    }
    if (auto* s = std::get_if<std::u16string>(&value)) units += s->size();
    return units <= kPayloadLimit / 2;
  };
  const bool complete = formulas ? model_.VisitStoredSheetCells(*source_sheet, *source, capture) :
                                   model_.VisitSheetCells(*source_sheet, *source, capture);
  if (!complete) return Fail("Cannot copy unavailable, hidden formula or error data, or the range exceeds the payload limit.");
  for (int i = 0; i < destination.CellCount(); ++i) {
    const auto at = destination.AddressAt(i);
    auto& v = contents[i];
    if (formulas) {
      if (auto* s = std::get_if<std::u16string>(&v))
        if (!WriteFormula(at, source->AddressAt(i), base::UTF16ToUTF8(*s))) return {};
    } else if (auto* s = std::get_if<std::u16string>(&v)) {
      if (!Write(at, std::move(*s), CellInputType::kText)) return {};
    } else if (auto* n = std::get_if<double>(&v)) {
      if (!Write(at, base::NumberToString16(*n), CellInputType::kNumber)) return {};
    } else if (auto* b = std::get_if<bool>(&v)) {
      if (!Write(at, *b ? u"1" : u"0", CellInputType::kBoolean)) return {};
    } else if (!Write(at, {}, CellInputType::kBlank)) return {};
  }
  return base::Value(true);
}

}  // namespace

std::optional<SheetOperand> ExcelKeyValue(const OfficeDocument& model, const Block& cell) {
  if (IsLiteralText(model, cell)) return cell.CellValueText();
  return ValueOf(model, cell);
}

base::ListValue ExcelSelectionTables(const OfficeDocument& model, size_t sheet, base::span<const CellRange> areas) {
  base::ListValue tables;
  for (const auto& [id, table] : model.sheet_tables) {
    if (table.sheet != sheet) continue;
    std::vector<bool> selected(table.column_names.size(), false);
    for (const auto& area : areas) {
      if (area.first.row > table.range.last.row || area.last.row < table.range.first.row) continue;
      const int left = std::max(area.first.column, table.range.first.column);
      const int right = std::min(area.last.column, table.range.last.column);
      for (int col = left; col <= right; ++col) selected[col - table.range.first.column] = true;
    }
    if (std::ranges::find(selected, true) == selected.end()) continue;
    base::ListValue columns, selected_columns;
    for (size_t i = 0; i < table.column_names.size(); ++i) {
      columns.Append(table.column_names[i]);
      if (selected[i]) selected_columns.Append(table.column_names[i]);
    }
    tables.Append(base::DictValue().Set("name", table.display_name).Set("address", Address(table.range))
        .Set("columnNames", std::move(columns)).Set("selectedColumns", std::move(selected_columns)));
  }
  return tables;
}

// Read saved rules from the addressed table part. The calculation model folds
// filter strings for matching and does not retain all of Excel's sort options.
std::optional<base::Value> ReadTableRules(const OfficeDocument& model, const SheetTable& table,
                                          bool sort, std::string& error) {
  if (!model.snapshot) return {};
  ooxml::Package package(*model.snapshot);
  constexpr auto ns = ooxml::S;
  auto* root = package.Part(table.part);
  if (!root || !root->Is(ns, "table")) {
    error = "Could not read the Excel table definition.";
    return {};
  }
  auto flag = [](const ooxml::Node& node, const char* key) {
    const auto raw = node.Attr(key);
    return raw == "1" || raw == "true";
  };
  auto attributes = [](const ooxml::Node& node) {
    base::DictValue values;
    for (const auto& attr : node.attrs)
      if (attr.uri.empty()) values.Set(attr.name, attr.value);
    return values;
  };
  auto* filter = root->First(ns, "autoFilter");
  if (sort) {
    auto* state = filter ? filter->First(ns, "sortState") : nullptr;
    if (!state) state = root->First(ns, "sortState");
    if (!state) return base::Value();
    const bool horizontal = flag(*state, "columnSort");
    const auto area = CellRange::Parse(state->Attr("ref"));
    const int first = table.range.first.row + table.headers, last = table.range.last.row - table.totals;
    bool simple = !horizontal && !flag(*state, "caseSensitive") && state->Attr("sortMethod").empty() &&
                  area && area->first.column == table.range.first.column && area->last.column == table.range.last.column &&
                  area->first.row <= first && area->last.row >= last;
    std::set<int> seen;
    base::ListValue keys;
    for (auto* key : state->All(ns, "sortCondition")) {
      const auto range = CellRange::Parse(key->Attr("ref"));
      const int col = range ? range->first.column - table.range.first.column : -1;
      const bool named = !horizontal && col >= 0 && size_t(col) < table.column_names.size();
      auto by = key->Attr("sortBy");
      if (by.empty()) by = "value";
      simple &= named && seen.insert(col).second && by == "value" && key->Attr("customList").empty() &&
                key->Attr("dataOption").empty() &&
                key->First(ns, "extLst") == nullptr;
      keys.Append(base::DictValue().Set("column", named ? base::Value(table.column_names[col]) : base::Value())
          .Set("order", flag(*key, "descending") ? "descending" : "ascending")
          .Set("by", by).Set("attributes", attributes(*key)));
    }
    simple &= !keys.empty() && keys.size() < 64;
    return base::Value(base::DictValue().Set("keys", std::move(keys)).Set("attributes", attributes(*state))
        .Set("canExtend", simple && !state->First(ns, "extLst")));
  }
  base::ListValue rules;
  if (filter) for (auto* item : filter->All(ns, "filterColumn")) {
    int col;
    if (!base::StringToInt(item->Attr("colId"), &col) || col < 0 || size_t(col) >= table.column_names.size()) {
      error = "Invalid table filter column.";
      return {};
    }
    for (const auto& rule : item->children) {
      if (rule->name.empty() || rule->name.front() == '#') continue;
      auto data = base::DictValue().Set("column", table.column_names[col])
          .Set("kind", std::string(rule->Local())).Set("attributes", attributes(*rule));
      base::ListValue values, details;
      for (const auto& member : rule->children) {
        if (member->name.empty() || member->name.front() == '#') continue;
        if (member->Is(ns, "filter")) values.Append(ooxml::DecodeSheetString(member->Attr("val")));
        else details.Append(base::DictValue().Set("kind", std::string(member->Local())).Set("attributes", attributes(*member)));
      }
      if (rule->Is(ns, "filters") && flag(*rule, "blank")) values.Append("");
      data.Set("canExtendValues", rule->Is(ns, "filters") && details.empty() && !item->First(ns, "extLst"));
      data.Set("values", std::move(values));
      data.Set("details", std::move(details));
      rules.Append(std::move(data));
    }
  }
  return base::Value(std::move(rules));
}

std::optional<base::Value> RunExcelRangeOperation(OfficeDocument& model, const base::DictValue& request,
    Writes& writes, std::u16string& summary, std::string& error) {
  const auto sheet = request.FindInt("sheet");
  const auto* op = request.FindString("op");
  if (!sheet || *sheet < 0 || !std::ranges::binary_search(model.visible_sheets, size_t(*sheet)) || !op) {
    error = "Expected a visible worksheet.";
    return {};
  }
  return RangeOperation(model, request, *sheet, writes, summary, error).Run(*op);
}

}  // namespace croffice
