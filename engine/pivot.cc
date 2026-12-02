#include "crOffice/engine/model.h"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <limits>

#include "base/i18n/case_conversion.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"

namespace croffice {

bool WorksheetStyles::InPivot(CellAddress address) const {
  return std::ranges::any_of(pivots, [&](const auto& table) { return table.result.Contains(address) ||
      std::ranges::any_of(table.page_fields, [&](const auto& page) { return (page.button.range.Contains(address) || page.button.range.first == CellAddress{address.row, address.column + 1}); }); });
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

struct DateGroup {
  size_t source;
  enum class Unit { kMonth, kQuarter, kYear } unit;
  double start, end;
  int first_year;
  std::vector<SheetOperand> labels;
};

bool AppendCacheItem(Node* members, const SheetOperand& value, bool date1904) {
  Node* ext = members->First(S, "extLst");
  if (auto* text = std::get_if<std::u16string>(&value)) {
    members->Add("s", ext)->SetAttr("v", EncodeSheetString(*text));
  } else if (auto* number = std::get_if<double>(&value)) {
    if (members->Attr("containsDate") == "1" || members->Attr("containsDate") == "true") {
      auto iso = ExcelTimestamp(*number, date1904);
      if (!iso) return false;
      members->Add("d", ext)->SetAttr("v", *iso);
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

// A row hierarchy uses cache member pairs. A missing child denotes the
// parent-level summary, while the axis-wide grand total keeps its own key.
struct RowHierarchy {
  static constexpr int kHeader = -2, kSubtotal = -1;
  int inner_field = -1;
  bool default_subtotal = true;
  std::set<int> subtotal_parents;
  std::string subtotal_type;
  std::set<int> hidden, collapsed;
  std::map<std::pair<int, int>, int> keys;
  std::vector<std::pair<int, int>> members;
  int Key(int parent, int child) {
    auto [it, added] = keys.try_emplace({parent, child}, members.size());
    if (added) members.emplace_back(parent, child);
    return it->second;
  }
};

struct Axis {
  std::optional<RowHierarchy> hierarchy;
  int field = -1, value_slot = -1;
  std::set<int> excluded, observed;
  // One shared-item index per displayed row or column. -1 denotes the grand total.
  std::vector<int> displayed;
  // One dataField index per track when the axis includes the Values field (-2).
  std::vector<size_t> measures;
};

bool ReadAxis(Node* table, std::string_view fields_name, std::string_view items_name,
              const std::vector<Node*>& fields, size_t measure_count, std::string_view aggregation, Axis& axis) {
  auto* declaration = table->First(S, fields_name);
  if (!declaration) {
    axis.displayed.push_back(-1);
    return true;
  }
  auto entries = declaration->All(S, "field");
  if (entries.empty() || entries.size() > 2) return false;
  if (fields_name == "rowFields" && measure_count == 1 && entries.size() == 2 &&
      Index(entries[0], "x") >= 0 && Index(entries[1], "x") >= 0) {
    auto& hierarchy = axis.hierarchy.emplace();
    axis.field = Index(entries[0], "x");
    hierarchy.inner_field = Index(entries[1], "x");
    if (axis.field == hierarchy.inner_field || size_t(axis.field) >= fields.size() ||
        size_t(hierarchy.inner_field) >= fields.size()) return false;
    auto field_items = [&](int index, std::set<int>& hidden) {
      auto* list = fields[index]->First(S, "items");
      auto items = list ? list->All(S, "item") : std::vector<Node*>();
      for (auto* item : items) {
        auto key = Index(item, "x");
        if (item->Attr("h") == "1" || item->Attr("h") == "true") hidden.insert(key);
        if (index == axis.field && (item->Attr("sd") == "0" || item->Attr("sd") == "false"))
          hierarchy.collapsed.insert(key);
      }
      return items;
    };
    auto setting = fields[axis.field]->Attr("defaultSubtotal");
    hierarchy.default_subtotal = setting != "0" && setting != "false";
    auto parents = field_items(axis.field, axis.excluded);
    auto children = field_items(hierarchy.inner_field, hierarchy.hidden);
    auto* order = table->First(S, items_name);
    if (!order || parents.empty() || children.empty()) return false;
    std::vector<int> path;
    for (auto* line : order->All(S, "i")) {
      const auto type = line->Attr("t");
      const int repeat = Index(line, "r", 0);
      if (repeat < 0 || size_t(repeat) > path.size()) return false;
      path.resize(repeat);
      for (auto* x : line->All(S, "x")) path.push_back(Index(x, "v", 0));
      if (type == "grand") {
        axis.displayed.push_back(-1);
        continue;
      }
      // ST_ItemType uses an uppercase P for the population functions.
      const bool subtotal = type == "default" || (!type.empty() && type == aggregation) ||
          (type == "varP" && aggregation == "varp") || (type == "stdDevP" && aggregation == "stdDevp");
      if ((!type.empty() && type != "data" && !subtotal) || path.empty() ||
          path.size() > 2 || size_t(path[0]) >= parents.size()) return false;
      int parent = Index(parents[path[0]], "x");
      int child = subtotal ? RowHierarchy::kSubtotal : RowHierarchy::kHeader;
      if (subtotal) {
        if (!hierarchy.subtotal_parents.insert(parent).second ||
            (!hierarchy.subtotal_type.empty() && hierarchy.subtotal_type != type)) return false;
        hierarchy.subtotal_type = type;
      }
      if (parent < 0) return false;
      if (!subtotal && path.size() == 2) {
        if (size_t(path[1]) >= children.size() || (child = Index(children[path[1]], "x")) < 0) return false;
      }
      axis.displayed.push_back(hierarchy.Key(parent, child));
    }
    return !axis.displayed.empty();
  }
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
  axis.value_slot = value_slot;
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

// Rebuild the two row dimensions in report order. Existing members retain
// their order and subtotal placement, including collapsed parent groups.
bool UpdateRowHierarchy(Node* table, const std::vector<Node*>& fields, Axis& rows) {
  auto& hierarchy = *rows.hierarchy;
  struct GroupRows {
    std::vector<int> children;
    bool header = false, subtotal = false, subtotal_first = false;
  };
  std::map<int, GroupRows> groups;
  std::vector<int> parents;
  auto group_for = [&](int parent) -> GroupRows& {
    auto [it, added] = groups.try_emplace(parent);
    if (added) parents.push_back(parent);
    return it->second;
  };
  bool grand = false;
  std::set<int> old_members;
  std::optional<GroupRows> layout;
  for (int key : rows.displayed) {
    if (key < 0) { grand = true; continue; }
    auto [parent, child] = hierarchy.members[key];
    auto& group = group_for(parent);
    if (child == RowHierarchy::kHeader) group.header = true;
    else if (child == RowHierarchy::kSubtotal) {
      group.subtotal = true;
      group.subtotal_first = group.children.empty();
    } else {
      group.children.push_back(key);
      old_members.insert(key);
    }
  }
  for (int parent : parents) if (!groups[parent].children.empty()) {
    const auto& source = groups[parent];
    layout.emplace(GroupRows{{}, source.header, source.subtotal, source.subtotal_first});
    break;
  }
  auto show_all = [](Node* field) {
    return field->Attr("showAll") == "1" || field->Attr("showAll") == "true";
  };
  std::set<int> observed_parents;
  for (int key : rows.observed) {
    auto [parent, child] = hierarchy.members[key];
    observed_parents.insert(parent);
    bool new_parent = !groups.contains(parent);
    auto& group = group_for(parent);
    if (new_parent && layout) group = *layout;
    if (child >= 0 && !old_members.contains(key)) group.children.push_back(key);
  }
  std::vector<int> next;
  for (int parent : parents) {
    if (!observed_parents.contains(parent) && !show_all(fields[rows.field])) continue;
    const auto& group = groups.at(parent);
    if (group.header) next.push_back(hierarchy.Key(parent, RowHierarchy::kHeader));
    if (group.subtotal && group.subtotal_first) next.push_back(hierarchy.Key(parent, RowHierarchy::kSubtotal));
    if (!hierarchy.collapsed.contains(parent)) for (int key : group.children)
      if (rows.observed.contains(key) || show_all(fields[hierarchy.inner_field])) next.push_back(key);
    if (group.subtotal && !group.subtotal_first) next.push_back(hierarchy.Key(parent, RowHierarchy::kSubtotal));
    if (group.subtotal) hierarchy.subtotal_parents.insert(parent);
  }
  if (grand) next.push_back(-1);
  if (next == rows.displayed) return true;
  if (next.empty()) return false;
  auto positions = [&](int field) {
    std::map<int, int> indices;
    int index = 0;
    for (auto* item : fields[field]->First(S, "items")->All(S, "item")) {
      const int key = Index(item, "x");
      if (key >= 0) indices.emplace(key, index);
      ++index;
    }
    return indices;
  };
  const auto outer = positions(rows.field), inner = positions(hierarchy.inner_field);
  auto* order = table->First(S, "rowItems");
  for (auto* item : order->All(S, "i")) order->Take(item);
  for (int key : next) {
    auto* item = order->Add("i");
    auto* x = item->Add("x");
    if (key < 0) { item->SetAttr("t", "grand"); continue; }
    auto [parent, child] = hierarchy.members[key];
    if (!outer.contains(parent)) return false;
    x->SetAttr("v", base::NumberToString(outer.at(parent)));
    if (child == RowHierarchy::kSubtotal) item->SetAttr("t", hierarchy.subtotal_type);
    if (child >= 0) {
      if (!inner.contains(child)) return false;
      item->Add("x")->SetAttr("v", base::NumberToString(inner.at(child)));
    }
  }
  order->SetAttr("count", base::NumberToString(next.size()));
  rows.displayed = std::move(next);
  return true;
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
  const bool show_all = field->Attr("showAll") == "1" || field->Attr("showAll") == "true";
  std::vector<int> keys;
  std::set<int> present;
  for (int key : axis.displayed)
    if (key >= 0 && (axis.observed.contains(key) || show_all) && present.insert(key).second) keys.push_back(key);
  for (int key : axis.observed) if (present.insert(key).second) keys.push_back(key);
  if (std::ranges::contains(axis.displayed, -1)) keys.push_back(-1);
  if (keys.empty()) return false;
  for (int key : keys) if (key >= 0 && !positions.contains(key)) return false;

  std::vector<int> next;
  std::vector<size_t> measures;
  if (axis.measures.empty()) {
    next = keys;
  } else {
    std::set<int> old_keys(axis.displayed.begin(), axis.displayed.end());
    if (old_keys.size() == keys.size() && std::ranges::all_of(keys, [&](int key) { return old_keys.contains(key); }))
      return true;
    std::vector<size_t> order_of_measures;
    std::set<size_t> seen, totals;
    for (size_t i = 0; i < axis.measures.size(); ++i) {
      const auto measure = axis.measures[i];
      if (seen.insert(measure).second) order_of_measures.push_back(measure);
      if (axis.displayed[i] < 0) totals.insert(measure);
    }
    if (keys.size() > kMaxDocumentBlocks / order_of_measures.size()) return false;
    auto append = [&](int key, size_t measure) {
      if (key < 0 && !totals.contains(measure)) return;
      next.push_back(key);
      measures.push_back(measure);
    };
    if (axis.value_slot == 0) {
      for (auto measure : order_of_measures) for (int key : keys) append(key, measure);
    } else {
      for (int key : keys) for (auto measure : order_of_measures) append(key, measure);
    }
  }
  if (axis.displayed == next && axis.measures == measures) return true;

  for (auto* line : order->All(S, "i")) order->Take(line);
  for (size_t i = 0; i < next.size(); ++i) {
    const int key = next[i];
    auto* line = order->Add("i");
    if (key < 0) line->SetAttr("t", "grand");
    auto add_measure = [&] {
      auto index = base::NumberToString(measures[i]);
      line->SetAttr("i", index);
      line->Add("x")->SetAttr("v", index);
    };
    if (axis.value_slot == 0) add_measure();
    auto* item = line->Add("x");
    if (key >= 0) item->SetAttr("v", base::NumberToString(positions.at(key)));
    if (axis.value_slot == 1) add_measure();
  }
  axis.measures = std::move(measures);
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
  const size_t source_width = range->cells.Width();
  if (fields.size() != columns.size() || source_width > columns.size() || columns.size() > 256) return false;
  if (size_t(range->cells.Height() - 1) > kMaxDocumentBlocks / columns.size()) return false;
  std::map<size_t, std::pair<double, double>> date_limits;
  std::map<size_t, DateGroup> date_groups;
  for (size_t f = 0; f < columns.size(); ++f) {
    auto* field = columns[f];
    const bool derived = field->Attr("databaseField") == "0" || field->Attr("databaseField") == "false";
    if (derived != (f >= source_width) || !field->Attr("formula").empty()) return false;
    auto* group = field->First(S, "fieldGroup");
    if (!group && !derived) continue;
    const int base_field = Index(group, "base");
    auto* props = First(group, S, "rangePr");
    auto* items = First(group, S, "groupItems");
    if (!derived && !props && !items && !First(group, S, "discretePr") && Index(group, "par") >= 0) continue;
    if (!props || !items || base_field < 0 || size_t(base_field) >= source_width ||
        (!derived && f != size_t(base_field)) || First(group, S, "discretePr") ||
        (!props->Attr("groupInterval").empty() && ParseSheetNumber(props->Attr("groupInterval")) != 1.))
      return false;
    const auto group_by = props->Attr("groupBy");
    DateGroup::Unit unit;
    if (group_by == "months") unit = DateGroup::Unit::kMonth;
    else if (group_by == "quarters") unit = DateGroup::Unit::kQuarter;
    else if (group_by == "years") unit = DateGroup::Unit::kYear;
    else return false;
    auto start = ExcelDateSerial(props->Attr("startDate"), model.doc->date1904);
    auto end = ExcelDateSerial(props->Attr("endDate"), model.doc->date1904);
    if (!start || !end || *start < 0 || *end < *start || *end >= 2958466) return false;
    const bool use_start = props->Attr("autoStart") != "0" && props->Attr("autoStart") != "false";
    const bool use_end = props->Attr("autoEnd") != "0" && props->Attr("autoEnd") != "false";
    std::vector<Node*> members;
    for (const auto& item : items->children) {
      if (item->name.starts_with('#')) continue;
      if (!item->Is(S, "s") && !item->Is(S, "n")) return false;
      members.push_back(item.get());
    }
    if (members.size() < 3) return false;
    const int old_year = int(ExcelCalendarDate(*start, model.doc->date1904).year());
    const int old_last = int(ExcelCalendarDate(*end, model.doc->date1904).year());
    const int buckets = unit == DateGroup::Unit::kYear ? old_last - old_year + 1 :
                        unit == DateGroup::Unit::kQuarter ? 4 : 12;
    if (members.size() != size_t(2 + buckets)) return false;
    if ((use_start || use_end) && range->cells.Height() > 1) {
      auto [limits, inserted] = date_limits.try_emplace(base_field, std::numeric_limits<double>::infinity(),
                                                        -std::numeric_limits<double>::infinity());
      if (inserted) {
        auto dates = range->cells;
        ++dates.first.row;
        dates.first.column = dates.last.column = dates.first.column + base_field;
        if (!model.doc->VisitSheetCells(range->sheet, dates, [&](const Block& cell) {
              auto scalar = model.doc->ScalarValue(cell, model.doc->CalculatedValue(cell));
              auto value = scalar ? scalar->Number() : std::nullopt;
              if (!value || *value < 0 || *value >= (model.doc->date1904 ? 2957004 : 2958466)) return false;
              limits->second.first = std::min(limits->second.first, *value);
              limits->second.second = std::max(limits->second.second, *value);
              return true;
            })) return false;
      }
      auto expand = [&](double& boundary, double value, bool lower) {
        auto iso = ExcelTimestamp(value, model.doc->date1904);
        if (!iso) return false;
        props->SetAttr(lower ? "startDate" : "endDate", *iso);
        (lower ? members.front() : members.back())->SetAttr("v", (lower ? "<" : ">") + iso->substr(0, 10));
        boundary = value;
        model.modified.insert(cache_path);
        return true;
      };
      if (use_start && limits->second.first < *start && !expand(*start, limits->second.first, true)) return false;
      if (use_end && limits->second.second > *end && !expand(*end, limits->second.second, false)) return false;
    }
    const int year = int(ExcelCalendarDate(*start, model.doc->date1904).year());
    const int last = int(ExcelCalendarDate(*end, model.doc->date1904).year());
    if (unit == DateGroup::Unit::kYear && (year < old_year || last > old_last)) {
      // Report axes index pivotField/items, which in turn index groupItems.
      // Retain each report item's position and remap its cache member.
      for (const auto& styles : model.doc->worksheet_styles) for (const auto& linked : styles.pivots) {
        auto* pivot = model.package->Part(linked.part);
        if (!pivot || pivot->Attr("cacheId") != table->Attr("cacheId")) continue;
        auto* definitions = pivot->First(S, "pivotFields");
        if (!definitions) return false;
        const auto defs = definitions->All(S, "pivotField");
        if (f >= defs.size()) return false;
        if (auto* list = defs[f]->First(S, "items")) for (auto* member : list->All(S, "item")) {
          const int old = Index(member, "x");
          if (old <= 0) continue;
          if (size_t(old) >= members.size()) return false;
          const int key = old + old_year - year + (size_t(old + 1) == members.size() ? last - old_last : 0);
          if (key != old) {
            member->SetAttr("x", base::NumberToString(key));
            model.modified.insert(linked.part);
          }
        }
      }
      const auto type = members[1]->Local();
      for (int n = year; n < old_year; ++n) items->Add(type, members[1])->SetAttr("v", base::NumberToString(n));
      for (int n = old_last + 1; n <= last; ++n) items->Add(type, members.back())->SetAttr("v", base::NumberToString(n));
      members.clear();
      for (const auto& item : items->children) if (!item->name.starts_with('#')) members.push_back(item.get());
      items->SetAttr("count", base::NumberToString(members.size()));
      model.modified.insert(cache_path);
    }
    DateGroup dates{size_t(base_field), unit, *start, *end, year, {}};
    for (auto* member : members) {
      auto label = CacheItem(member, model.doc->date1904);
      if (!label) return false;
      dates.labels.push_back(std::move(*label));
    }
    date_groups.emplace(f, std::move(dates));
  }
  auto variance = [](std::string_view aggregation) {
    return aggregation == "var" || aggregation == "varp" || aggregation == "stdDev" || aggregation == "stdDevp";
  };
  struct Measure { size_t field; std::string aggregation, display; int base_field, base_item; };
  std::vector<Measure> measures;
  std::set<size_t> measure_fields;
  for (auto* data : data_fields->All(S, "dataField")) {
    const int field = Index(data, "fld");
    auto aggregation = data->Attr("subtotal");
    auto display = data->Attr("showDataAs");
    if (field < 0 || size_t(field) >= fields.size() ||
        (!aggregation.empty() && aggregation != "sum" && aggregation != "count" && aggregation != "countNums" &&
         aggregation != "average" && aggregation != "min" && aggregation != "max" &&
         aggregation != "product" && !variance(aggregation)) ||
        (!display.empty() && display != "normal" && display != "percentOfRow" &&
         display != "percentOfCol" && display != "percentOfTotal" && display != "runTotal" && display != "difference" &&
         display != "percent" && display != "percentDiff" && display != "index")) return false;
    measures.push_back({size_t(field), std::move(aggregation), std::move(display), Index(data, "baseField", 0), Index(data, "baseItem", 0)});
    measure_fields.insert(field);
  }
  if (measures.empty() || std::ranges::any_of(measures, [source_width](const Measure& m) {
        return m.field >= source_width;
      })) return false;
  Axis rows, cols;
  const auto row_aggregation = measures.front().aggregation.empty() ? "sum" : measures.front().aggregation;
  if (!ReadAxis(table, "rowFields", "rowItems", fields, measures.size(), row_aggregation, rows) ||
      !ReadAxis(table, "colFields", "colItems", fields, measures.size(), row_aggregation, cols) ||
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
  if (rows.hierarchy) hidden[rows.hierarchy->inner_field] = rows.hierarchy->hidden;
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
  const auto save_data = cache->Attr("saveData");
  const bool transient = save_data == "0" || save_data == "false";
  if (!record_link && !transient) return false;
  auto* stored_records = record_link ? model.package->Part(record_link->target) : nullptr;
  if (record_link && (!stored_records || !stored_records->Is(S, "pivotCacheRecords"))) return false;
  if (transient && stored_records) {
    const auto removed = std::erase_if(stored_records->children, [](const auto& child) { return child->Is(S, "r"); });
    if (removed || stored_records->Attr("count") != "0") {
      stored_records->SetAttr("count", "0");
      model.modified.insert(record_link->target);
    }
  }
  auto* record_part = transient ? nullptr : stored_records;
  auto records = record_part ? record_part->All(S, "r") : std::vector<Node*>();
  const size_t source_rows = range->cells.last.row - range->cells.first.row;
  if (source_rows > kMaxDocumentBlocks / std::max(columns.size(), measures.size())) return false;
  bool cache_changed = transient || records.size() != source_rows;
  if (cache_changed && record_part) {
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
  const size_t record_width = first_record.empty() ? source_width : first_record.size();
  if (record_width != source_width && record_width != columns.size()) return false;
  auto unused = [&](size_t f) {
    return transient && (!rows.hierarchy || rows.hierarchy->inner_field != int(f)) && rows.field != int(f) && cols.field != int(f) && !measure_fields.contains(f) &&
           !selected_pages.contains(f) && hidden[f].empty();
  };
  for (size_t f = 0; f < columns.size(); ++f) {
    if (f >= source_width || unused(f)) continue;
    auto* items = columns[f]->First(S, "sharedItems");
    if (!items && transient) {
      auto* before = columns[f]->First(S, "fieldGroup");
      items = columns[f]->Add("sharedItems", before ? before : columns[f]->First(S, "extLst"));
      cache_changed = true;
    }
    if (!items) return false;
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
      if ((rows.hierarchy && rows.hierarchy->inner_field == int(f)) || rows.field == int(f) || cols.field == int(f) || selected_pages.contains(f) ||
          items->Attr("containsDate") == "1" || items->Attr("containsDate") == "true") return false;
      direct.try_emplace(f);
    }
  }
  auto* extensions = First(record_part, S, "extLst");
  while (record_part && records.size() < source_rows) {
    auto* row = record_part->Add("r", extensions);
    for (size_t f = 0; f < record_width; ++f) row->Add(direct.contains(f) ? "m" : "x");
    records.push_back(row);
  }
  using Group = std::pair<int, int>;
  struct Summary {
    long double value = 0, mean = 0;
    size_t count = 0;
    std::string error;
  };
  std::vector<std::map<Group, Summary>> summaries(measures.size());
  std::set<size_t> extended;
  for (size_t r = 0; r < source_rows; ++r) {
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
    int row_key = -1, child_key = -1, col_key = -1;
    bool visible = true;
    std::vector<Node*> record;
    if (record_part) {
      for (const auto& item : records[r]->children)
        if (!item->name.starts_with('#')) record.push_back(item.get());
      if (record.size() != record_width) return false;
    }
    for (size_t f = 0; f < columns.size(); ++f) {
      if (unused(f)) continue;
      auto* item = record_part && f < record_width ? record[f] : nullptr;
      auto group = date_groups.find(f);
      auto select_member = [&](int key) {
        if (int(f) == rows.field) row_key = key;
        if (rows.hierarchy && int(f) == rows.hierarchy->inner_field) child_key = key;
        if (int(f) == cols.field) col_key = key;
        visible &= !hidden[f].contains(key) && (!selected_pages.contains(f) || key == selected_pages.at(f));
      };
      if (group != date_groups.end()) {
        const auto& dates = group->second;
        const double* serial = std::get_if<double>(&values[dates.source]);
        if (!serial || !std::isfinite(*serial) || *serial < 0 || *serial >= 2958466) return false;
        const auto date = ExcelCalendarDate(*serial, model.doc->date1904);
        const int month = int(unsigned(date.month()));
        int key = dates.unit == DateGroup::Unit::kYear ? int(date.year()) - dates.first_year + 1 :
                  dates.unit == DateGroup::Unit::kQuarter ? (month - 1) / 3 + 1 : month;
        if (*serial < dates.start) key = 0;
        if (*serial > dates.end) key = static_cast<int>(dates.labels.size()) - 1;
        select_member(key);
        if (f >= source_width) {
          if (item && !item->Is(S, "x")) return false;
          if (item && Index(item, "v") != key) {
            item->SetAttr("v", base::NumberToString(key));
            cache_changed = true;
          }
          continue;
        }
      }
      if (auto info = direct.find(f); info != direct.end()) {
        auto& stats = info->second;
        if (item && item->Is(S, "d")) return false;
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
        if (!item) continue;
        auto old = CacheItem(item, model.doc->date1904);
        const bool was_error = item->Is(S, "e");
        if (!old && !was_error) return false;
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
        if (item && !item->Is(S, "x")) return false;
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
        if (item && Index(item, "v") != key) {
          item->SetAttr("v", base::NumberToString(key));
          cache_changed = true;
        }
        if (group == date_groups.end()) select_member(key);
      }
    }
    if (!visible) continue;
    int subtotal_key = -1;
    if (rows.hierarchy) {
      subtotal_key = rows.hierarchy->Key(row_key, -1);
      row_key = rows.hierarchy->Key(row_key, child_key);
    }
    if (rows.field >= 0) rows.observed.insert(row_key);
    if (cols.field >= 0) cols.observed.insert(col_key);
    const std::set<Group> totals{{row_key, col_key}, {row_key, -1}, {subtotal_key, col_key},
                                 {subtotal_key, -1}, {-1, col_key}, {-1, -1}};
    for (size_t i = 0; i < measures.size(); ++i) {
      const auto measure = measures[i].field;
      const auto& aggregation = measures[i].aggregation;
      const auto& measure_error = errors[measure];
      const auto* number = std::get_if<double>(&values[measure]);
      const bool count = aggregation == "count" || aggregation == "countNums";
      const bool moments = variance(aggregation);
      for (const auto& key : totals) {
        if (!number && !count && !moments && measure_error.empty()) continue;
        auto& group = summaries[i][key];
        if (!measure_error.empty() && !count) {
          if (group.error.empty()) group.error = measure_error;
          continue;
        }
        if (count) {
          group.value += aggregation == "count" ? !measure_error.empty() || !std::holds_alternative<std::monostate>(values[measure]) : number != nullptr;
        } else if (aggregation == "max") group.value = group.count ? std::max<long double>(group.value, *number) : *number;
        else if (aggregation == "min") group.value = group.count ? std::min<long double>(group.value, *number) : *number;
        else if (aggregation == "product") group.value = group.count ? group.value * *number : *number;
        else if (moments) {
          if (!number) continue;
          const long double delta = *number - group.mean;
          group.mean += delta / (group.count + 1);
          group.value += delta * (*number - group.mean);
        } else group.value += *number;
        ++group.count;
      }
    }
  }
  for (size_t f : extended) UpdateCacheTypes(columns[f]->First(S, "sharedItems"), labels[f].size());
  // Report-item indices refer to groupItems. Cache records for source fields
  // still reference the original dates in sharedItems.
  for (auto& [f, group] : date_groups) {
    labels[f] = std::move(group.labels);
    error_labels[f].clear();
  }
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
  const auto row_measures = rows.measures, col_measures = cols.measures;
  const auto old_rows = rows.displayed, old_cols = cols.displayed;
  if (rows.hierarchy && !UpdateRowHierarchy(table, fields, rows)) return false;
  if ((rows.field >= 0 && !rows.hierarchy && !UpdateAxis(table, fields[rows.field], "rowItems", rows)) ||
      (cols.field >= 0 && !UpdateAxis(table, fields[cols.field], "colItems", cols))) return false;
  if (rows.displayed != old_rows || cols.displayed != old_cols) {
    CellRange result{report.result.first, {report.result.first.row + dr + int(rows.displayed.size()) - 1,
                                           report.result.first.column + dc + int(cols.displayed.size()) - 1}};
    if (!result.IsValid() || uint64_t(dr + rows.displayed.size()) * (dc + cols.displayed.size()) > kMaxDocumentBlocks)
      return false;
    auto project = [&](const std::vector<int>& old, const std::vector<size_t>& measures,
                       const Axis& axis, int prefix, int header_depth) {
      std::map<std::pair<int, size_t>, int> positions;
      std::map<size_t, int> templates;
      std::map<int, int> row_templates;
      for (size_t i = 0; i < old.size(); ++i) {
        const size_t measure = measures.empty() ? 0 : measures[i];
        positions.try_emplace({old[i], measure}, prefix + i);
        if (axis.hierarchy && old[i] >= 0) {
          int child = axis.hierarchy->members[old[i]].second;
          row_templates.try_emplace(std::min(0, child), prefix + i);
        }
        if (old[i] >= 0) templates.try_emplace(measure, prefix + i);
      }
      for (size_t i = 0; i < old.size(); ++i)
        templates.try_emplace(measures.empty() ? 0 : measures[i], prefix + i);
      std::vector<Model::PivotTrack> tracks;
      for (int i = 0; i < prefix; ++i) tracks.push_back({i, {}});
      for (size_t i = 0; i < axis.displayed.size(); ++i) {
        const int key = axis.displayed[i];
        const size_t measure = axis.measures.empty() ? 0 : axis.measures[i];
        const int group = axis.hierarchy && key >= 0 ? axis.hierarchy->members[key].first :
                          axis.value_slot == 0 ? int(measure) : key;
        auto it = positions.find({key, measure});
        if (axis.hierarchy && key >= 0) {
          auto [parent, child] = axis.hierarchy->members[key];
          auto source = row_templates.find(std::min(0, child));
          if (source == row_templates.end()) return std::vector<Model::PivotTrack>();
          bool existing = it != positions.end();
          Model::PivotTrack track{existing ? it->second : source->second, {}, {}, 1, parent};
          int field = child >= 0 ? axis.hierarchy->inner_field : axis.field;
          int member = child >= 0 ? child : parent;
          if (!existing) {
            track.label = labels[field][member];
            track.error = error_labels[field][member];
            if (child < 0 && header_depth >= 2) track.label_offset = 2;
          }
          if (header_depth >= 2 && child >= 0) {
            bool first = i == 0 || axis.displayed[i-1] < 0 || axis.hierarchy->members[axis.displayed[i-1]].first != parent;
            bool was_first = existing && (it->second == prefix || old[it->second-prefix-1] < 0 ||
                axis.hierarchy->members[old[it->second-prefix-1]].first != parent);
            if (!existing || first != was_first) {
              track.parent_label = first ? labels[axis.field][parent] : SheetOperand(std::monostate{});
              if (first) track.parent_error = error_labels[axis.field][parent];
            }
          }
          tracks.push_back(std::move(track));
        } else if (it != positions.end()) {
          tracks.push_back({it->second, {}, {}, 1, group});
        } else {
          const auto source = templates.find(measure);
          if (source == templates.end() || key < 0) return std::vector<Model::PivotTrack>();
          auto error = error_labels[axis.field].find(key);
          const int offset = axis.value_slot == 1 && header_depth >= 2 ? 2 : 1;
          tracks.push_back({source->second, labels[axis.field][key],
              error == error_labels[axis.field].end() ? "" : error->second, offset, group});
        }
      }
      return tracks;
    };
    const auto projected_rows = project(old_rows, row_measures, rows, dr, dc);
    const auto projected_cols = project(old_cols, col_measures, cols, dc, dr);
    if (projected_rows.empty() || projected_cols.empty() ||
        !model.ResizePivot(sheet, report.result, result, dr, dc, projected_rows, projected_cols)) return false;
    location->SetAttr("ref", result.first.Name() + ":" + result.last.Name());
    model.modified.insert(report.part);
    report.result = result;
    if (report.style) model.doc->worksheet_styles[sheet].tables[*report.style].range = result;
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
    if (record_part) model.modified.insert(record_link->target);
    else cache->SetAttr("recordCount", base::NumberToString(source_rows));
  }
  // Transform the ordinary aggregates in visible member order, after filtering
  // and layout updates. Each measure has its own base axis and item.
  for (size_t i = 0; i < measures.size(); ++i) {
    auto& measure = measures[i];
    // Finalize every group once, so subtotals and Show Values As use the same aggregate.
    for (auto& [key, group] : summaries[i]) {
      if (!group.error.empty()) continue;
      if (variance(measure.aggregation)) {
        const bool sample = measure.aggregation == "var" || measure.aggregation == "stdDev";
        if (group.count <= static_cast<size_t>(sample)) {
          group.error = "#DIV/0!";
          continue;
        }
        group.value /= group.count - sample;
        if (measure.aggregation.starts_with("stdDev")) group.value = std::sqrt(group.value);
      } else if (measure.aggregation == "average") group.value /= group.count;
      if (!std::isfinite(static_cast<double>(group.value))) group.error = "#NUM!";
    }
    const bool running = measure.display == "runTotal";
    const bool percent = measure.display == "percent";
    const bool percent_diff = measure.display == "percentDiff";
    if (!running && !percent && !percent_diff && measure.display != "difference") continue;
    const bool by_row = measure.base_field == rows.field;
    const Axis& axis = by_row ? rows : cols;
    if (measure.base_field < 0 || axis.field != measure.base_field || axis.hierarchy) return false;
    const Axis& other = by_row ? cols : rows;
    auto visible_keys = [&](const Axis& source) {
      std::vector<int> keys;
      std::set<int> seen;
      for (size_t n = 0; n < source.displayed.size(); ++n) {
        int k = source.displayed[n];
        if ((source.measures.empty() || source.measures[n] == i) && seen.insert(k).second) keys.push_back(k);
      }
      return keys;
    };
    auto members = visible_keys(axis);
    std::erase(members, -1);
    constexpr int previous = 1048828, next = 1048829;
    int base_key = -1;
    if (!running && measure.base_item != previous && measure.base_item != next) {
      auto* list = fields[axis.field]->First(S, "items");
      if (!list) return false;
      auto items = list->All(S, "item");
      if (measure.base_item < 0 || size_t(measure.base_item) >= items.size()) return false;
      base_key = Index(items[measure.base_item], "x");
      if (base_key < 0) return false;
    }
    auto raw = std::move(summaries[i]);
    auto& output = summaries[i];
    for (int opposite : visible_keys(other)) {
      auto key = [&](int member) { return by_row ? Group{member, opposite} : Group{opposite, member}; };
      Summary cumulative;
      for (size_t n = 0; n < members.size(); ++n) {
        auto here = raw.find(key(members[n]));
        if (running) {
          if (here != raw.end()) {
            if (!here->second.error.empty()) cumulative.error = here->second.error;
            else cumulative.value += here->second.value;
            cumulative.count = 1;
          }
          if (cumulative.count) output.emplace(key(members[n]), cumulative);
          continue;
        }
        if (here == raw.end() || (measure.base_item == previous && !n) ||
            (measure.base_item == next && n + 1 == members.size())) continue;
        int base = measure.base_item == previous ? members[n-1] : measure.base_item == next ? members[n+1] : base_key;
        auto before = raw.find(key(base));
        if ((!percent && members[n] == base) || before == raw.end()) continue;
        Summary result;
        result.count = 1;
        result.error = here->second.error.empty() ? before->second.error : here->second.error;
        if (result.error.empty()) {
          const auto divisor = before->second.value;
          result.value = here->second.value;
          if (!percent) result.value -= divisor;
          if (percent || percent_diff) {
            if (!divisor) result.error = "#DIV/0!";
            else result.value /= divisor;
          }
        }
        output.emplace(key(members[n]), std::move(result));
      }
      if (running && cumulative.count) output.emplace(key(-1), cumulative);
    }
    measure.display = "normal";
  }
  for (size_t r = 0; r < rows.displayed.size(); ++r) {
    for (size_t c = 0; c < cols.displayed.size(); ++c) {
      const size_t index = rows.measures.empty() ? (cols.measures.empty() ? 0 : cols.measures[c]) : rows.measures[r];
      const auto& groups = summaries[index];
      const auto& display = measures[index].display;
      int row_group = rows.displayed[r];
      bool heading_only = false;
      if (rows.hierarchy && row_group >= 0) {
        auto [parent, child] = rows.hierarchy->members[row_group];
        if (child == RowHierarchy::kHeader) {
          heading_only = !rows.hierarchy->collapsed.contains(parent) &&
                         (!rows.hierarchy->default_subtotal || rows.hierarchy->subtotal_parents.contains(parent));
          row_group = rows.hierarchy->Key(parent, RowHierarchy::kSubtotal);
        }
      }
      auto entry = heading_only ? groups.end() : groups.find({row_group, cols.displayed[c]});
      CellAddress address{report.result.first.row + dr + int(r), report.result.first.column + dc + int(c)};
      std::optional<double> value;
      std::string error;
      if (entry != groups.end()) error = entry->second.error;
      if (entry != groups.end() && error.empty()) {
        auto result = entry->second.value;
        if (display == "index") {
          const auto row_total = groups.find({row_group, -1});
          const auto column_total = groups.find({-1, cols.displayed[c]});
          const auto grand_total = groups.find({-1, -1});
          for (const auto& total : {row_total, column_total, grand_total}) {
            if (total == groups.end()) { error = "#DIV/0!"; break; }
            if (!total->second.error.empty()) { error = total->second.error; break; }
          }
          if (error.empty()) {
            const auto row_value = row_total->second.value;
            const auto column_value = column_total->second.value;
            if (!row_value || !column_value) error = "#DIV/0!";
            else result = (result / row_value) * (grand_total->second.value / column_value);
          }
        } else if (!display.empty() && display != "normal") {
          Group total{display == "percentOfRow" ? row_group : -1,
                      display == "percentOfCol" ? cols.displayed[c] : -1};
          auto denominator = groups.find(total);
          if (denominator == groups.end()) error = "#DIV/0!";
          else if (!denominator->second.error.empty()) error = denominator->second.error;
          else if (const auto divisor = denominator->second.value) result /= divisor;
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

void ReadPageFilters(Model& model, Node* table, WorksheetStyles::PivotTable& report) {
  auto* pages = table->First(S, "pageFields");
  if (!pages) return;
  auto* loc = table->First(S, "location");
  int rows = Index(loc, "rowPageCount"), cols = Index(loc, "colPageCount");
  auto fields = pages->All(S, "pageField");
  if (rows <= 0 || cols <= 0 || int64_t(rows) * cols < int64_t(fields.size()) ||
      rows + int64_t(1) >= report.result.first.row || cols > (16384 - report.result.first.column + 1) / 3 + 1) return;
  Relationships relations;
  if (!model.package->ReadLinks(report.part, relations)) return;
  const auto* cache = Related(relations, "pivotCacheDefinition");
  auto* columns = cache ? First(model.package->Part(cache->target), S, "cacheFields") : nullptr;
  auto* definitions = table->First(S, "pivotFields");
  if (!columns || !definitions) return;
  const auto defs = definitions->All(S, "pivotField"), sources = columns->All(S, "cacheField");
  const bool across = table->Attr("pageOverThenDown") == "1" || table->Attr("pageOverThenDown") == "true";
  for (size_t n = 0; n < fields.size(); ++n) {
    const int f = Index(fields[n], "fld");
    if (f < 0 || size_t(f) >= defs.size() || size_t(f) >= sources.size()) continue;
    auto* items = defs[f]->First(S, "items");
    auto* shared = First(sources[f]->First(S, "fieldGroup"), S, "groupItems");
    if (!shared) shared = sources[f]->First(S, "sharedItems");
    if (!items || !shared) continue;
    CellAddress address{report.result.first.row - rows - 1 + int(across ? n / cols : n % rows),
                        report.result.first.column + 1 + 3 * int(across ? n % cols : n / rows)};
    if (!CellRange{address, address}.IsValid()) continue;
    WorksheetStyles::PivotTable::PageField page{f, {{address, address}, report.part}};
    std::vector<Node*> members;
    for (const auto& member : shared->children)
      if (Namespace(member->uri) == S && !member->Is(S, "extLst")) members.push_back(member.get());
    int position = 0;
    auto selected = Index(fields[n], "item");
    for (auto* item : items->All(S, "item")) {
      const int index = Index(item, "x"), pos = position++;
      if (index < 0) continue;
      if (size_t(index) >= members.size() || page.items.size() == 10000) { page.items.clear(); break; }
      auto label = DecodeSheetString(item->Attr("n"));
      if (label.empty()) {
        label = DecodeSheetString(members[index]->Attr("v"));
        if (members[index]->Is(S, "d")) {
          auto number = ExcelDateSerial(members[index]->Attr("v"), model.doc->date1904);
          int fmt = Index(defs[f], "numFmtId", 0);
          auto custom = model.doc->number_formats.find(fmt);
          if (number && (custom != model.doc->number_formats.end() || fmt == 16))
            label = OfficeDocument::FormatChartTick(*number, custom == model.doc->number_formats.end() ? "d-mmm" : custom->second,
                                                    model.doc->date1904).value_or(label);
        }
      }
      page.items.push_back({pos, std::move(label), (selected < 0 || selected == pos) &&
                           item->Attr("h") != "1" && item->Attr("h") != "true"});
    }
    if (!page.items.empty()) report.page_fields.push_back(std::move(page));
  }
}

bool Model::ReadPivotTables(const std::string& path, WorksheetStyles& styles) {
  Relationships relations;
  if (!package->ReadLinks(path, relations)) return false;
  for (const auto& [id, rel] : relations) {
    if (!rel.Is("pivotTable")) continue;
    auto* table = package->Part(rel.target);
    if (!table || !table->Is(S, "pivotTableDefinition")) continue;
    auto area = CellRange::Parse(Attr(table->First(S, "location"), "ref"));
    if (!area) continue;
    auto& pivot = styles.pivots.emplace_back(WorksheetStyles::PivotTable{rel.target, *area});
    ReadPageFilters(*this, table, pivot);
    if (table->Attr("itemPrintTitles") != "1" && table->Attr("itemPrintTitles") != "true") continue;
    auto* location = table->First(S, "location");
    auto* items = table->First(S, "rowItems");
    auto* row_fields = table->First(S, "rowFields");
    auto* fields = table->First(S, "pivotFields");
    if (!items || !fields || !row_fields) continue;
    const auto defs = fields->All(S, "pivotField");
    int col = area->first.column;
    const int data_row_offset = Index(location, "firstDataRow");
    const int data_col_offset = Index(location, "firstDataCol");
    if (data_row_offset < 0 || data_row_offset > area->last.row - area->first.row ||
        data_col_offset <= 0 || data_col_offset > area->last.column - col + 1) continue;
    int row = area->first.row + data_row_offset;
    const int data_col = col + data_col_offset;
    const auto row_axes = row_fields->All(S, "field");
    const bool separate_columns = row_axes.size() == size_t(data_col_offset);
    for (auto* field : row_axes) {
      if (col >= data_col) break;
      const int index = Index(field, "x");
      pivot.printed_labels.push_back({col, {}});
      if (separate_columns || index < 0 || size_t(index) >= defs.size() || defs[index]->Attr("compact") == "0" ||
          defs[index]->Attr("compact") == "false" || defs[index]->Attr("outline") == "0" ||
          defs[index]->Attr("outline") == "false") ++col;
    }
    for (auto* item : items->All(S, "i")) {
      if (row > area->last.row) break;
      const int repeat = Index(item, "r", 0);
      const auto type = item->Attr("t");
      if (type.empty() || type == "data") {
        int field = repeat;
        for (const auto& member : item->children) {
          if (!member->Is(S, "x")) continue;
          if (field < 0 || size_t(field) >= pivot.printed_labels.size()) break;
          pivot.printed_labels[field++].spans.emplace_back(row, row);
        }
        for (int i = 0; i < repeat && size_t(i) < pivot.printed_labels.size(); ++i) {
          auto& spans = pivot.printed_labels[i].spans;
          if (!spans.empty() && spans.back().second == row - 1) spans.back().second = row;
        }
      }
      ++row;
    }
    for (auto& field : pivot.printed_labels)
      std::erase_if(field.spans, [](auto span) { return span.first == span.second; });
    std::erase_if(pivot.printed_labels, [](const auto& field) { return field.spans.empty(); });
  }
  return true;
}

bool Model::RefreshPivotTables(Node* workbook, const DocumentEdits& edits) {
  auto* list = workbook->First(S, "pivotCaches");
  if (!list) return false;
  std::map<std::string, std::string> definitions;
  for (auto* cache : list->All(S, "pivotCache")) {
    auto rel = links.find(cache->Attr("id", Ns::kOfficeRel));
    if (rel != links.end() && rel->second.Is("pivotCacheDefinition"))
      definitions.emplace(cache->Attr("cacheId"), rel->second.target);
  }
  bool found = false;
  for (size_t sheet = 0; sheet < worksheets.size(); ++sheet) {
    auto& styles = doc->worksheet_styles[sheet];
    for (auto& table : styles.pivots) {
      if (!edits.pivot_part.empty() && edits.pivot_part != table.part) continue;
      found = true;
      if (styles.protected_contents || doc->sheet_locked[sheet]) return false;
      auto* part = package->Part(table.part);
      auto cache = definitions.find(Attr(part, "cacheId"));
      if (cache == definitions.end() || !RefreshTable(*this, sheet, table, package->Part(cache->second), cache->second))
        return false;
    }
  }
  return found;
}

}  // namespace ooxml
}  // namespace croffice
