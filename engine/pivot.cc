#include "crOffice/engine/model.h"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <limits>

#include "base/i18n/case_conversion.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"

namespace croffice {

bool WorksheetStyles::InPivot(CellAddress address) const {
  return std::ranges::any_of(pivots, [&](const auto& table) { return table.result.Contains(address); });
}

namespace ooxml {
namespace {

int Index(Node* node, std::string_view key, int fallback = -1) {
  auto v = Attr(node, key);
  int n;
  return v.empty() ? fallback : base::StringToInt(v, &n) ? n : -1;
}

std::optional<SheetOperand> CacheItem(Node* item, bool date1904) {
  const auto raw = item->Attr("v");
  if (item->Is(S, "s")) return DecodeSheetString(raw);
  if (item->Is(S, "m")) return std::monostate{};
  if (item->Is(S, "b")) return raw == "1" || raw == "true";
  auto n = item->Is(S, "d") ? ExcelDateSerial(raw, date1904) :
           item->Is(S, "n") ? ParseSheetNumber(raw) : std::nullopt;
  if (n) return *n;
  return {};
}

bool AppendCacheItem(Node* members, const SheetOperand& value, bool date1904) {
  Node* ext = members->First(S, "extLst");
  if (auto* text = std::get_if<std::u16string>(&value)) {
    members->Add("s", ext)->SetAttr("v", EncodeSheetString(*text));
  } else if (auto* number = std::get_if<double>(&value)) {
    if (members->Attr("containsDate") == "1" || members->Attr("containsDate") == "true") {
      using namespace std::chrono;
      if (*number < 0 || *number >= 2958466 || (!date1904 && int(*number) == 60)) return false;
      const auto epoch = date1904 ? year(1904)/1/1 : year(1899)/12/31;
      const auto fraction = nanoseconds(std::llround((*number - std::floor(*number)) * 86400000000000.));
      const auto carry = floor<days>(fraction);
      const year_month_day date(sys_days(epoch) + days(int(*number) - (!date1904 && *number >= 61)) + carry);
      if (int(date.year()) > 9999) return false;
      const hh_mm_ss clock(fraction - carry);
      auto iso = base::StringPrintf("%04d-%02u-%02uT%02d:%02d:%02d.%09d", int(date.year()), unsigned(date.month()),
          unsigned(date.day()), int(clock.hours().count()), int(clock.minutes().count()), int(clock.seconds().count()),
          int(clock.subseconds().count()));
      members->Add("d", ext)->SetAttr("v", iso);
    } else members->Add("n", ext)->SetAttr("v", base::NumberToString(*number));
  } else if (auto* flag = std::get_if<bool>(&value)) members->Add("b", ext)->SetAttr("v", *flag ? "1" : "0");
  else members->Add("m", ext);
  return true;
}

void UpdateCacheTypes(Node* members, size_t size) {
  bool blank = false, text = false, error = false, numeric = false, date = false, boolean = false, integral = true;
  std::optional<double> low, high;
  for (const auto& item : members->children) {
    blank |= item->Is(S, "m");
    text |= item->Is(S, "s");
    boolean |= item->Is(S, "b");
    error |= item->Is(S, "e");
    date |= item->Is(S, "d");
    if (item->Is(S, "n")) {
      numeric = true;
      if (auto n = ParseSheetNumber(item->Attr("v"))) {
        integral &= std::trunc(*n) == *n;
        low = std::min(low.value_or(*n), *n);
        high = std::max(high.value_or(*n), *n);
      }
    }
  }
  auto flag = [&](const char* name, bool set) { members->SetAttr(name, set ? "1" : "0"); };
  bool mixed = int(text) + numeric + date + boolean + error > 1;
  members->SetAttr("count", base::NumberToString(size));
  flag("containsBlank", blank);
  flag("containsString", text);
  flag("containsDate", date);
  flag("containsNonDate", text || numeric || boolean || error);
  flag("containsNumber", numeric);
  flag("containsInteger", numeric && integral && !mixed);
  flag("containsMixedTypes", mixed);
  flag("containsSemiMixedTypes", text || boolean || blank || error);
  // Bounds are optional. Omit date bounds instead of retaining stale limits.
  std::erase_if(members->attrs, [](const Attribute& a) {
    return a.name == "minDate" || a.name == "maxDate" || a.name == "minValue" || a.name == "maxValue";
  });
  if (low && !mixed) {
    members->SetAttr("minValue", base::NumberToString(*low));
    members->SetAttr("maxValue", base::NumberToString(*high));
  }
}

std::optional<SheetCommand::RangeArgument> SourceRange(const OfficeDocument& doc, Node* source) {
  if (!source || !source->Attr("id", Ns::kOfficeRel).empty()) return {};
  auto name = source->Attr("name");
  auto sheet = doc.sheet_by_name.find(base::i18n::FoldCase(base::UTF8ToUTF16(source->Attr("sheet"))));
  if (name.empty()) {
    auto cells = CellRange::Parse(source->Attr("ref"));
    if (cells && sheet != doc.sheet_by_name.end()) return SheetCommand::RangeArgument{sheet->second, *cells};
    return {};
  }
  auto it = doc.sheet_tables.find(base::i18n::FoldCase(base::UTF8ToUTF16(name)));
  if (it == doc.sheet_tables.end()) {
    auto range = doc.DefinedRange(sheet == doc.sheet_by_name.end() ? SIZE_MAX : sheet->second, name);
    if (range && range->sheet < doc.worksheet_styles.size()) return range;
    return {};
  }
  const auto& table = it->second;
  if (table.headers != 1) return {};
  CellRange cells = table.range;
  cells.last.row -= table.totals;
  return SheetCommand::RangeArgument{table.sheet, cells};
}

struct Axis {
  int field = -1;
  std::set<int> excluded, observed;
  // One shared-item index per displayed row or column. -1 denotes the grand total.
  std::vector<int> displayed;
  // One dataField index per track when the axis includes the Values field (-2).
  std::vector<size_t> measures;
};

bool ReadAxis(Node* table, std::string_view fields_name, std::string_view items_name,
              const std::vector<Node*>& fields, size_t measure_count, Axis& axis) {
  auto* declaration = table->First(S, fields_name);
  if (!declaration) {
    axis.displayed.push_back(-1);
    return true;
  }
  auto entries = declaration->All(S, "field");
  if (entries.empty() || entries.size() > 2) return false;
  int value_slot = -1, member_slot = -1;
  std::vector<Node*> items;
  for (size_t i = 0; i < entries.size(); ++i) {
    const int field = Index(entries[i], "x");
    if (field == -2 && value_slot < 0) {
      value_slot = i;
    } else {
      if (field < 0 || size_t(field) >= fields.size() || member_slot >= 0) return false;
      axis.field = field;
      member_slot = i;
      auto* members = fields[field]->First(S, "items");
      if (!members) return false;
      items = members->All(S, "item");
      for (auto* item : items)
        if (item->Attr("h") == "1" || item->Attr("h") == "true") axis.excluded.insert(Index(item, "x"));
    }
  }
  auto* order = table->First(S, items_name);
  if (!order) return false;
  std::vector<int> path;
  for (auto* line : order->All(S, "i")) {
    const int repeat = Index(line, "r", 0);
    if (repeat < 0 || size_t(repeat) > path.size()) return false;
    path.resize(repeat);
    for (auto* x : line->All(S, "x")) path.push_back(Index(x, "v", 0));
    const auto type = line->Attr("t");
    if (type != "grand" && type != "data" && !type.empty()) return false;
    int key = -1;
    if (member_slot >= 0 && type != "grand") {
      if (size_t(member_slot) >= path.size()) return false;
      const int at = path[member_slot];
      if (at < 0 || size_t(at) >= items.size() || (key = Index(items[at], "x")) < 0) return false;
    }
    axis.displayed.push_back(key);
    if (value_slot >= 0) {
      int measure = Index(line, "i", size_t(value_slot) < path.size() ? path[value_slot] : 0);
      if (measure < 0 || size_t(measure) >= measure_count) return false;
      axis.measures.push_back(measure);
    }
  }
  return !axis.displayed.empty();
}

// Item indices in a report field and indices in the cache are separate namespaces.
bool UpdateAxis(Node* table, Node* field, std::string_view name, Axis& axis) {
  auto* members = field->First(S, "items");
  auto* order = table->First(S, name);
  if (!members || !order) return false;
  std::map<int, int> positions;
  auto items = members->All(S, "item");
  for (size_t i = 0; i < items.size(); ++i) {
    const int key = Index(items[i], "x");
    if (key >= 0) positions.emplace(key, i);
  }
  if (!axis.measures.empty()) {
    // Nested Values headers may be merged. Preserve their saved track order.
    std::set<int> existing(axis.displayed.begin(), axis.displayed.end());
    existing.erase(-1);
    return existing == axis.observed || (field->Attr("showAll") == "1" &&
        std::ranges::includes(existing, axis.observed));
  }
  std::vector<int> next;
  const bool grand = std::ranges::contains(axis.displayed, -1);
  for (int key : axis.displayed)
    if (key >= 0 && (axis.observed.contains(key) || field->Attr("showAll") == "1")) next.push_back(key);
  std::set<int> present(next.begin(), next.end());
  for (int key : axis.observed) if (present.insert(key).second) next.push_back(key);
  if (grand) next.push_back(-1);
  if (axis.displayed == next) return true;
  if (next.empty()) return false;

  for (auto* line : order->All(S, "i")) order->Take(line);
  for (int key : next) {
    auto* line = order->Add("i");
    if (key < 0) line->SetAttr("t", "grand");
    auto* item = line->Add("x");
    if (key >= 0) {
      const auto pos = positions.find(key);
      if (pos == positions.end()) return false;
      item->SetAttr("v", base::NumberToString(pos->second));
    }
  }
  order->SetAttr("count", base::NumberToString(next.size()));
  axis.displayed = std::move(next);
  return true;
}

bool RefreshTable(Model& model, size_t sheet, WorksheetStyles::PivotTable& report, Node* cache,
                  const std::string& cache_path) {
  auto* table = model.package->Part(report.part);
  auto* data_fields = First(table, S, "dataFields");
  auto* pivot_fields = First(table, S, "pivotFields");
  auto* cache_fields = First(cache, S, "cacheFields");
  auto* source = First(cache, S, "cacheSource");
  if (!cache_fields || !pivot_fields || !data_fields || Attr(source, "type") != "worksheet" ||
      cache->Attr("enableRefresh") == "0" || cache->Attr("enableRefresh") == "false" ||
      table->First(S, "filters") || cache->First(S, "calculatedItems")) return false;
  auto range = SourceRange(*model.doc, source->First(S, "worksheetSource"));
  if (!range || range->sheet >= model.doc->worksheet_styles.size()) return false;
  auto fields = pivot_fields->All(S, "pivotField");
  auto columns = cache_fields->All(S, "cacheField");
  if (fields.size() != columns.size() ||
      columns.size() != size_t(range->cells.last.column - range->cells.first.column + 1) ||
      columns.size() > 256) return false;
  struct Measure { size_t field; std::string aggregation, display; };
  std::vector<Measure> measures;
  std::set<size_t> measure_fields;
  for (auto* data : data_fields->All(S, "dataField")) {
    const int field = Index(data, "fld");
    auto aggregation = data->Attr("subtotal");
    auto display = data->Attr("showDataAs");
    if (field < 0 || size_t(field) >= fields.size() ||
        (!aggregation.empty() && aggregation != "sum" && aggregation != "count" && aggregation != "countNums" &&
         aggregation != "average" && aggregation != "min" && aggregation != "max") ||
        (!display.empty() && display != "normal" && display != "percentOfRow" &&
         display != "percentOfCol" && display != "percentOfTotal")) return false;
    measures.push_back({size_t(field), std::move(aggregation), std::move(display)});
    measure_fields.insert(field);
  }
  if (measures.empty()) return false;
  Axis rows, cols;
  if (!ReadAxis(table, "rowFields", "rowItems", fields, measures.size(), rows) ||
      !ReadAxis(table, "colFields", "colItems", fields, measures.size(), cols) ||
      (!rows.measures.empty() && !cols.measures.empty()) ||
      (measures.size() > 1 && rows.measures.empty() && cols.measures.empty())) return false;
  auto* location = table->First(S, "location");
  const int dr = Index(location, "firstDataRow"), dc = Index(location, "firstDataCol");
  if (dr < 0 || dc < 0 || dr + int64_t(rows.displayed.size()) != report.result.last.row - report.result.first.row + 1 ||
      dc + int64_t(cols.displayed.size()) != report.result.last.column - report.result.first.column + 1 ||
      uint64_t(dr + rows.displayed.size()) * (dc + cols.displayed.size()) > kMaxDocumentBlocks) return false;
  std::vector<std::set<int>> hidden(columns.size());
  std::map<int, int> selected_pages;
  if (rows.field >= 0) hidden[rows.field] = rows.excluded;
  if (cols.field >= 0) hidden[cols.field] = cols.excluded;
  if (auto* pages = table->First(S, "pageFields")) for (auto* page : pages->All(S, "pageField")) {
    int f = Index(page, "fld");
    if (f < 0 || size_t(f) >= fields.size()) return false;
    auto* list = fields[f]->First(S, "items");
    if (!list) return false;
    auto items = list->All(S, "item");
    const int selected = Index(page, "item");
    if (selected >= 0 && size_t(selected) >= items.size()) return false;
    if (selected >= 0) selected_pages[f] = Index(items[selected], "x");
    for (size_t i = 0; i < items.size(); ++i)
      if ((selected >= 0 && i != size_t(selected)) || items[i]->Attr("h") == "1" || items[i]->Attr("h") == "true")
        hidden[f].insert(Index(items[i], "x"));
  }
  Relationships links;
  if (!model.package->ReadLinks(cache_path, links)) return false;
  const auto* record_link = Related(links, "pivotCacheRecords");
  if (!record_link) return false;
  auto* record_part = model.package->Part(record_link->target);
  if (!record_part || !record_part->Is(S, "pivotCacheRecords")) return false;
  auto records = record_part->All(S, "r");
  const size_t source_rows = range->cells.last.row - range->cells.first.row;
  if (source_rows > kMaxDocumentBlocks / columns.size()) return false;
  bool cache_changed = records.size() != source_rows;
  if (cache_changed) {
    size_t seen = 0;
    std::erase_if(record_part->children, [&](const auto& child) {
      return child->Is(S, "r") && seen++ >= source_rows;
    });
    if (source_rows < records.size()) records.resize(source_rows);
    cache->SetAttr("recordCount", base::NumberToString(source_rows));
    record_part->SetAttr("count", base::NumberToString(source_rows));
  }

  std::vector<std::map<SheetOperand, int>> shared(columns.size());
  std::vector<std::map<std::string, int>> shared_errors(columns.size());
  std::vector<std::map<int, std::string>> error_labels(columns.size());
  std::vector<std::vector<SheetOperand>> labels(columns.size());
  struct DirectField {
    double minimum = std::numeric_limits<double>::infinity(), maximum = -minimum;
    bool blanks = false, integers_only = true, has_text = false, has_bool = false, has_error = false;
  };
  std::map<size_t, DirectField> direct;
  std::vector<Node*> first_record;
  if (!records.empty()) for (const auto& item : records.front()->children)
    if (!item->name.starts_with('#')) first_record.push_back(item.get());
  if (!first_record.empty() && first_record.size() != columns.size()) return false;
  for (size_t f = 0; f < columns.size(); ++f) {
    auto* items = columns[f]->First(S, "sharedItems");
    if (!items || columns[f]->First(S, "fieldGroup") || !columns[f]->Attr("formula").empty()) return false;
    int index = 0;
    for (const auto& item : items->children) {
      if (item->name.starts_with('#') || item->Is(S, "extLst")) continue;
      if (item->Is(S, "e")) {
        const auto error = item->Attr("v");
        shared_errors[f].try_emplace(error, index);
        error_labels[f].emplace(index++, error);
        labels[f].emplace_back();
        continue;
      }
      auto value = CacheItem(item.get(), model.doc->date1904);
      if (!value) return false;
      shared[f].try_emplace(*value, index++);
      labels[f].push_back(*value);
    }
    if (measure_fields.contains(f) && labels[f].empty() &&
        (first_record.empty() || !first_record[f]->Is(S, "x"))) {
      if (rows.field == int(f) || cols.field == int(f) || selected_pages.contains(f) ||
          items->Attr("containsDate") == "1" || items->Attr("containsDate") == "true") return false;
      direct.try_emplace(f);
    }
  }
  auto* extensions = record_part->First(S, "extLst");
  while (records.size() < source_rows) {
    auto* row = record_part->Add("r", extensions);
    for (size_t f = 0; f < columns.size(); ++f) row->Add(direct.contains(f) ? "m" : "x");
    records.push_back(row);
  }
  using Group = std::pair<int, int>;
  struct Summary {
    long double value = 0;
    size_t count = 0;
    std::string error;
  };
  std::vector<std::map<Group, Summary>> summaries(measures.size());
  std::set<size_t> extended;
  for (size_t r = 0; r < records.size(); ++r) {
    std::vector<SheetOperand> values(columns.size());
    std::vector<std::string> errors(columns.size());
    CellRange data_row = range->cells;
    data_row.first.row = data_row.last.row = range->cells.first.row + 1 + r;
    bool ok = model.doc->VisitSheetCells(range->sheet, data_row, [&](const Block& cell) {
      auto& value = values[cell.column - data_row.first.column];
      auto scalar = model.doc->ScalarValue(cell, model.doc->CalculatedValue(cell));
      if (!scalar) return !cell.HasStoredFormula() && !model.doc->EnteredFormula(cell) && !cell.sheet_formula;
      auto operand = scalar->Operand();
      if (!operand) {
        const auto* error = std::get_if<std::string>(&scalar->value);
        if (!error) return false;
        errors[cell.column - data_row.first.column] = *error;
        return true;
      }
      value = std::move(*operand);
      return true;
    });
    if (!ok) return false;
    int row_key = -1, col_key = -1;
    bool visible = true;
    std::vector<Node*> record;
    for (const auto& item : records[r]->children)
      if (!item->name.starts_with('#')) record.push_back(item.get());
    if (record.size() != columns.size()) return false;
    for (size_t f = 0; f < columns.size(); ++f) {
      auto* item = record[f];
      if (auto it = direct.find(f); it != direct.end()) {
        auto& stats = it->second;
        if (item->Is(S, "d")) return false;
        auto old = CacheItem(item, model.doc->date1904);
        const bool was_error = item->Is(S, "e");
        if (!old && !was_error) return false;
        auto* number = std::get_if<double>(&values[f]);
        auto* text = std::get_if<std::u16string>(&values[f]);
        auto* flag = std::get_if<bool>(&values[f]);
        if (!errors[f].empty()) stats.has_error = true;
        else if (number) {
          stats.integers_only &= std::trunc(*number) == *number;
          stats.minimum = std::min(stats.minimum, *number);
          stats.maximum = std::max(stats.maximum, *number);
        } else if (text) stats.has_text = true;
        else if (flag) stats.has_bool = true;
        else stats.blanks = true;
        const bool changed = errors[f].empty() ? was_error || *old != values[f] :
                             !was_error || item->Attr("v") != errors[f];
        if (changed) {
          item->name = item->name.substr(0, item->name.find(':') + 1) + (!errors[f].empty() ? "e" : number ? "n" : text ? "s" : flag ? "b" : "m");
          if (!errors[f].empty()) item->SetAttr("v", errors[f]);
          else if (number) item->SetAttr("v", base::NumberToString(*number));
          else if (text) item->SetAttr("v", EncodeSheetString(*text));
          else if (flag) item->SetAttr("v", *flag ? "1" : "0");
          else std::erase_if(item->attrs, [](const Attribute& a) { return a.name == "v"; });
          cache_changed = true;
        }
      } else {
        if (!item->Is(S, "x")) return false;
        auto* members = columns[f]->First(S, "sharedItems");
        int key;
        if (!errors[f].empty()) {
          auto [it, added] = shared_errors[f].try_emplace(errors[f], labels[f].size());
          key = it->second;
          if (added) {
            members->Add("e", members->First(S, "extLst"))->SetAttr("v", errors[f]);
            error_labels[f].emplace(key, errors[f]);
            labels[f].emplace_back();
            extended.insert(f);
            cache_changed = true;
          }
        } else {
          auto [it, added] = shared[f].try_emplace(values[f], labels[f].size());
          key = it->second;
          if (added) {
            if (!AppendCacheItem(members, values[f], model.doc->date1904)) return false;
            labels[f].push_back(values[f]);
            extended.insert(f);
            cache_changed = true;
          }
        }
        if (Index(item, "v") != key) {
          item->SetAttr("v", base::NumberToString(key));
          cache_changed = true;
        }
        if (int(f) == rows.field) row_key = key;
        if (int(f) == cols.field) col_key = key;
        visible &= !hidden[f].contains(key) && (!selected_pages.contains(f) || key == selected_pages.at(f));
      }
    }
    if (!visible) continue;
    if (rows.field >= 0) rows.observed.insert(row_key);
    if (cols.field >= 0) cols.observed.insert(col_key);
    const std::set<Group> totals{{row_key, col_key}, {row_key, -1}, {-1, col_key}, {-1, -1}};
    for (size_t i = 0; i < measures.size(); ++i) {
      const auto& [measure, aggregation, display] = measures[i];
      const auto& measure_error = errors[measure];
      const auto* number = std::get_if<double>(&values[measure]);
      const bool count = aggregation == "count" || aggregation == "countNums";
      for (const auto& key : totals) {
        if (!number && !count && measure_error.empty()) continue;
        auto& group = summaries[i][key];
        if (!measure_error.empty() && !count) {
          if (group.error.empty()) group.error = measure_error;
          continue;
        }
        if (count) {
          group.value += aggregation == "count" ? !measure_error.empty() || !std::holds_alternative<std::monostate>(values[measure]) : number != nullptr;
        } else if (aggregation == "max") group.value = group.count ? std::max<long double>(group.value, *number) : *number;
        else if (aggregation == "min") group.value = group.count ? std::min<long double>(group.value, *number) : *number;
        else group.value += *number;
        ++group.count;
      }
    }
  }
  for (size_t f : extended) UpdateCacheTypes(columns[f]->First(S, "sharedItems"), labels[f].size());
  // A shared cache can have more members than a report that uses it. Bring the
  // field lists up to date even when another field currently hides the new row.
  for (size_t f = 0; f < fields.size(); ++f) {
    auto* members = fields[f]->First(S, "items");
    if (!members || labels[f].empty()) continue;
    std::set<int> known;
    Node* subtotal = nullptr;
    bool trailing_subtotals = true;
    auto items = members->All(S, "item");
    for (auto* item : items) {
      int key = Index(item, "x");
      if (key >= 0) {
        if (size_t(key) >= labels[f].size()) return false;
        known.insert(key);
        if (subtotal) trailing_subtotals = false;
      } else if (!subtotal) subtotal = item;
    }
    if (known.size() == labels[f].size()) continue;
    // Report indices referring to category items remain stable when subtotal
    // entries trail the category list, as required by this simple report layout.
    if (!trailing_subtotals) return false;
    size_t count = items.size();
    for (size_t i = 0; i < labels[f].size(); ++i) if (!known.contains(i)) {
      members->Add("item", subtotal)->SetAttr("x", base::NumberToString(i));
      ++count;
    }
    members->SetAttr("count", base::NumberToString(count));
    model.modified.insert(report.part);
  }
  const auto old_rows = rows.displayed, old_cols = cols.displayed;
  if ((rows.field >= 0 && !UpdateAxis(table, fields[rows.field], "rowItems", rows)) ||
      (cols.field >= 0 && !UpdateAxis(table, fields[cols.field], "colItems", cols))) return false;
  if (rows.displayed != old_rows || cols.displayed != old_cols) {
    CellRange result{report.result.first, {report.result.first.row + dr + int(rows.displayed.size()) - 1,
                                           report.result.first.column + dc + int(cols.displayed.size()) - 1}};
    if (!result.IsValid() || uint64_t(dr + rows.displayed.size()) * (dc + cols.displayed.size()) > kMaxDocumentBlocks)
      return false;
    auto project = [&](const std::vector<int>& old, const Axis& axis, int prefix,
                      const std::vector<std::vector<SheetOperand>>& values) {
      if (old == axis.displayed) {
        std::vector<Model::PivotTrack> unchanged;
        for (size_t i = 0; i < prefix + old.size(); ++i) unchanged.push_back({int(i), {}});
        return unchanged;
      }
      std::map<int, int> positions;
      for (size_t i = 0; i < old.size(); ++i) positions[old[i]] = prefix + i;
      std::vector<Model::PivotTrack> tracks;
      for (int i = 0; i < prefix; ++i) tracks.push_back({i, {}});
      for (int key : axis.displayed) {
        auto it = positions.find(key);
        if (it != positions.end()) tracks.push_back({it->second, {}});
        else {
          auto error = error_labels[axis.field].find(key);
          tracks.push_back({prefix, values[axis.field][key], error == error_labels[axis.field].end() ? "" : error->second});
        }
      }
      return tracks;
    };
    if (!model.ResizePivot(sheet, report.result, result, dr, dc, project(old_rows, rows, dr, labels),
                           project(old_cols, cols, dc, labels))) return false;
    location->SetAttr("ref", result.first.Name() + ":" + result.last.Name());
    model.modified.insert(report.part);
    report.result = result;
  }
  if (cache_changed) for (const auto& [f, stats] : direct) {
    const auto& [minimum, maximum, blanks, integers_only, has_text, has_bool, has_error] = stats;
    auto* measure_items = columns[f]->First(S, "sharedItems");
    const bool mixed = int(has_text) + has_bool + has_error + std::isfinite(minimum) > 1;
    measure_items->SetAttr("containsMixedTypes", mixed ? "1" : "0");
    measure_items->SetAttr("containsString", has_text ? "1" : "0");
    measure_items->SetAttr("containsSemiMixedTypes", has_text || has_bool || has_error || blanks ? "1" : "0");
    measure_items->SetAttr("containsNonDate", has_text || has_bool || has_error || std::isfinite(minimum) ? "1" : "0");
    measure_items->SetAttr("containsNumber", std::isfinite(minimum) ? "1" : "0");
    measure_items->SetAttr("containsInteger", std::isfinite(minimum) && integers_only ? "1" : "0");
    measure_items->SetAttr("containsBlank", blanks ? "1" : "0");
    if (std::isfinite(minimum)) {
      measure_items->SetAttr("minValue", base::NumberToString(minimum));
      measure_items->SetAttr("maxValue", base::NumberToString(maximum));
    } else std::erase_if(measure_items->attrs, [](const Attribute& a) { return a.name == "minValue" || a.name == "maxValue"; });
  }
  if (cache_changed) {
    model.modified.insert(cache_path);
    model.modified.insert(record_link->target);
  }
  for (size_t r = 0; r < rows.displayed.size(); ++r) {
    for (size_t c = 0; c < cols.displayed.size(); ++c) {
      const size_t index = rows.measures.empty() ? (cols.measures.empty() ? 0 : cols.measures[c]) : rows.measures[r];
      const auto& groups = summaries[index];
      const auto& display = measures[index].display;
      auto aggregate = [&](const Summary& group) {
        return measures[index].aggregation == "average" ? group.value / group.count : group.value;
      };
      auto entry = groups.find({rows.displayed[r], cols.displayed[c]});
      CellAddress address{report.result.first.row + dr + int(r), report.result.first.column + dc + int(c)};
      std::optional<double> value;
      std::string error;
      if (entry != groups.end()) error = entry->second.error;
      if (entry != groups.end() && error.empty()) {
        auto result = aggregate(entry->second);
        if (!display.empty() && display != "normal") {
          Group total{display == "percentOfRow" ? rows.displayed[r] : -1,
                      display == "percentOfCol" ? cols.displayed[c] : -1};
          auto denominator = groups.find(total);
          if (denominator == groups.end()) error = "#DIV/0!";
          else if (!denominator->second.error.empty()) error = denominator->second.error;
          else if (const auto divisor = aggregate(denominator->second)) result /= divisor;
          else error = "#DIV/0!";
        }
        if (error.empty()) value = static_cast<double>(result);
        if (value && !std::isfinite(*value)) return false;
      }
      if (!model.WritePivotValue(sheet, address, value, error)) return false;
    }
  }
  return true;
}

}  // namespace

bool Model::ReadPivotTables(const std::string& path, WorksheetStyles& styles) {
  Relationships relations;
  if (!package->ReadLinks(path, relations)) return false;
  for (const auto& [id, rel] : relations) {
    if (!rel.Is("pivotTable")) continue;
    auto* table = package->Part(rel.target);
    if (!table || !table->Is(S, "pivotTableDefinition")) continue;
    auto area = CellRange::Parse(Attr(table->First(S, "location"), "ref"));
    if (area) styles.pivots.push_back({rel.target, *area});
  }
  return true;
}

bool Model::RefreshPivotTables(Node* workbook) {
  auto* list = workbook->First(S, "pivotCaches");
  if (!list) return false;
  std::map<std::string, std::string> definitions;
  for (auto* cache : list->All(S, "pivotCache")) {
    auto rel = links.find(cache->Attr("id", Ns::kOfficeRel));
    if (rel != links.end() && rel->second.Is("pivotCacheDefinition"))
      definitions.emplace(cache->Attr("cacheId"), rel->second.target);
  }
  for (size_t sheet = 0; sheet < worksheets.size(); ++sheet) {
    auto& styles = doc->worksheet_styles[sheet];
    for (auto& table : styles.pivots) {
      if (styles.protected_contents || doc->sheet_locked[sheet]) return false;
      auto* part = package->Part(table.part);
      auto cache = definitions.find(Attr(part, "cacheId"));
      if (cache == definitions.end() || !RefreshTable(*this, sheet, table, package->Part(cache->second), cache->second))
        return false;
    }
  }
  return true;
}

}  // namespace ooxml
}  // namespace croffice
