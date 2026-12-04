#include "crOffice/engine/model.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <chrono>
#include <limits>

#include "base/i18n/case_conversion.h"
#include "base/i18n/string_compare.h"
#include "third_party/icu/source/i18n/unicode/coll.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"

namespace croffice {

bool WorksheetStyles::PivotTable::ReferencedBy(const CellRange& area) const {
  if (result.first.row <= area.last.row && result.last.row >= area.first.row &&
      result.first.column <= area.last.column && result.last.column >= area.first.column) return true;
  return std::ranges::any_of(page_fields, [&](const auto& page) {
    const auto button = page.button.range.first;
    return area.Contains(button) || area.Contains({button.row, button.column - 1});
  });
}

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

struct CalculatedField {
  std::vector<SheetCommand::Argument> formula;
  std::set<size_t> inputs;
};

std::optional<CalculatedField> ParsePivotFormula(std::string_view code, const std::map<std::u16string, size_t>& names,
                                               const OfficeDocument& doc, size_t sheet, std::u16string_view field = {},
                                               base::span<const int> order = {}, int output = -1) {
  if (code.starts_with('=')) code.remove_prefix(1);
  std::string expression;
  CalculatedField result;
  while (!(code = base::TrimWhitespaceASCII(code, base::TRIM_LEADING)).empty()) {
    if (std::string_view("+-*/()%").contains(code.front())) {
      expression += code.front();
      code.remove_prefix(1);
      continue;
    }
    std::string token;
    const bool quoted = code.starts_with('\'');
    if (quoted) {
      code.remove_prefix(1);
      for (;;) {
        auto end = code.find('\'');
        if (end == code.npos) return {};
        token.append(code.substr(0, end));
        code.remove_prefix(end + 1);
        if (!code.starts_with('\'')) break;
        token += '\'';
        code.remove_prefix(1);
      }
    } else {
      auto end = code.find_first_of(field.empty() ? "+-*/()% \t\r\n" : "+-*/()%[ \t\r\n");
      token = code.substr(0, end);
      code.remove_prefix(token.size());
    }
    if (!field.empty()) code = base::TrimWhitespaceASCII(code, base::TRIM_LEADING);
    std::optional<size_t> member;
    auto name = base::i18n::FoldCase(base::UTF8ToUTF16(token));
    if (!field.empty() && code.starts_with('[')) {
      const auto end = code.find(']');
      if (name != field || end == code.npos || end <= 1) return {};
      auto item = base::TrimWhitespaceASCII(code.substr(1, end - 1), base::TRIM_ALL);
      code.remove_prefix(end + 1);
      const bool relative = item.starts_with('+') || item.starts_with('-');
      int position;
      if (base::StringToInt(item.starts_with('+') ? item.substr(1) : item, &position)) {
        int64_t index = int64_t(position) - 1;
        if (relative) {
          auto current = std::ranges::find(order, output);
          if (current == order.end()) return {};
          index = int64_t(current - order.begin()) + position;
        }
        if (index < 0 || size_t(index) >= order.size()) return {};
        member = order[size_t(index)];
      } else {
        std::string label(item);
        if (item.size() >= 2 && item.front() == '\'' && item.back() == '\'') {
          label = item.substr(1, item.size() - 2);
          base::ReplaceSubstringsAfterOffset(&label, 0, "''", "'");
        }
        auto it = names.find(base::i18n::FoldCase(base::UTF8ToUTF16(label)));
        if (it == names.end()) return {};
        member = it->second;
      }
    } else if (auto it = names.find(name); it != names.end() && (field.empty() || quoted || !ParseSheetNumber(token))) {
      member = it->second;
    }
    if (member) {
      expression += CellAddress{1, static_cast<int>(*member)}.Name();
      result.inputs.insert(*member);
    } else if (ParseSheetNumber(token)) expression += token;
    else return {};
    expression += ' ';
  }
  auto parsed = ParseCellArithmetic(expression, doc, sheet);
  if (!parsed) return {};
  for (const auto& arg : parsed->arguments)
    if (!std::holds_alternative<double>(arg) && !std::holds_alternative<SheetCommand::Operator>(arg) &&
        !std::holds_alternative<SheetCommand::RangeArgument>(arg)) return {};
  result.formula = std::move(parsed->arguments);
  return result;
}

// A sum of contributions from different source members is valid when the
// expression is linear in those members and has no standalone constant term.
bool CanDistributeItemFormula(const CalculatedField& formula) {
  if (formula.inputs.size() == 1) return true;
  struct Term { bool varying; double constant; };
  std::vector<Term> stack;
  using Op = SheetCommand::Operator;
  for (const auto& token : formula.formula) {
    if (std::holds_alternative<SheetCommand::RangeArgument>(token)) stack.push_back({true, 0});
    else if (auto* n = std::get_if<double>(&token)) stack.push_back({false, *n});
    else {
      auto op = std::get<Op>(token);
      if (stack.empty()) return false;
      if (op == Op::kNegate || op == Op::kPercent) {
        stack.back().constant *= op == Op::kNegate ? -1. : .01;
        continue;
      }
      Term right = stack.back();
      stack.pop_back();
      if (stack.empty()) return false;
      auto& left = stack.back();
      if (op == Op::kAdd) left.constant += right.constant;
      else if (op == Op::kSubtract) left.constant -= right.constant;
      else if (op == Op::kMultiply && !(left.varying && right.varying)) left.constant *= right.constant;
      else if (op == Op::kDivide && !right.varying && right.constant) left.constant /= right.constant;
      else return false;
      left.varying |= right.varying;
      if (!std::isfinite(left.constant)) return false;
    }
  }
  return stack.size() == 1 && stack.back().constant == 0;
}

double BinCoordinate(double delta, double interval) {
  const double position = delta / interval;
  const double nearest = std::round(position);
  const double tolerance = 8 * std::numeric_limits<double>::epsilon() * std::max(1., std::abs(position));
  return std::abs(nearest - position) <= tolerance ? nearest : position;
}

struct RangeGroup {
  size_t source;
  enum class Unit { kMonth, kQuarter, kYear, kDays, kCalendarDay, kHour, kMinute, kSecond, kRange } unit;
  double start, end;
  int first_year;
  std::vector<SheetOperand> labels;
  double interval = 1;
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
  // Explicit subtotal rows use distinct child keys below kHeader. Keep a
  // separate default summary for header rows and percentage denominators.
  static constexpr std::array<std::string_view, 11> functions = {
      "sum", "count", "average", "max", "min", "product", "countNums", "stdDev", "stdDevp", "var", "varp"};
  static int CustomChild(size_t index) { return kHeader - 1 - static_cast<int>(index); }
  static std::string_view Function(int child) { return functions[kHeader - 1 - child]; }
  std::set<int> custom_children;
  std::set<int> hidden, collapsed;
  std::map<std::pair<int, int>, int> keys;
  std::vector<std::pair<int, int>> members;
  int Key(int parent, int child) {
    auto [it, added] = keys.try_emplace({parent, child}, members.size());
    if (added) members.emplace_back(parent, child);
    return it->second;
  }
};

// The same city or store can occur under different parents. Intern each path
// using its parent and cache member, retaining the report's sibling order.
struct MultiLevelRows {
  struct Member {
    int level, parent, value;
    std::vector<int> children;
    bool header = false, subtotal = false, subtotal_first = false, observed = false, original = false;
  };
  static constexpr int kMaxLevels = 4;
  using Path = std::array<int, kMaxLevels>;
  std::vector<int> fields;
  int Depth() const { return static_cast<int>(fields.size()); }
  std::array<std::set<int>, kMaxLevels> hidden, collapsed;
  std::array<std::string, kMaxLevels - 1> subtotal_types;
  std::set<int> subtotal_item_fields;
  std::array<bool, kMaxLevels - 1> default_subtotals{};
  std::map<std::pair<int, int>, int> keys;
  std::vector<Member> members;
  std::vector<int> roots;
  int Key(int parent, int value, int level) {
    auto [it, added] = keys.try_emplace({parent, value}, members.size());
    if (added) {
      members.push_back({level, parent, value});
      (parent < 0 ? roots : members[parent].children).push_back(it->second);
    }
    return it->second;
  }
  static int Subtotal(int key) { return -2 - key; }
  static int MemberKey(int row) { return row < -1 ? -2 - row : row; }
};

struct Axis {
  std::optional<MultiLevelRows> multi_level;
  std::optional<RowHierarchy> hierarchy;
  int field = -1, value_slot = -1;
  std::set<int> excluded, observed;
  bool filtered = false;
  // One shared-item index per displayed row or column. -1 denotes the grand total.
  std::vector<int> displayed;
  // One dataField index per track when the axis includes the Values field (-2).
  std::vector<size_t> measures;
};

// ST_ItemType and ST_DataConsolidateFunction use different names for these subtotals.
std::string_view SubtotalItemType(std::string_view aggregation) {
  if (aggregation == "average") return "avg";
  if (aggregation == "count") return "countA";
  if (aggregation == "countNums") return "count";
  if (aggregation == "varp") return "varP";
  if (aggregation == "stdDevp") return "stdDevP";
  return aggregation;
}

bool ReadMultiLevelRows(Node* order, const std::vector<Node*>& entries,
                        const std::vector<Node*>& fields, std::string_view aggregation, Axis& rows) {
  if (!order) return false;
  auto& tree = rows.multi_level.emplace();
  std::array<std::vector<Node*>, MultiLevelRows::kMaxLevels> items;
  std::set<int> dimensions;
  for (size_t level = 0; level < entries.size(); ++level) {
    const int field = Index(entries[level], "x");
    if (field < 0 || size_t(field) >= fields.size() || !dimensions.insert(field).second) return false;
    tree.fields.push_back(field);
    auto* list = fields[field]->First(S, "items");
    if (!list) return false;
    items[level] = list->All(S, "item");
    if (level + 1 < entries.size()) {
      auto option = fields[field]->Attr("defaultSubtotal");
      tree.default_subtotals[level] = option != "false" && option != "0";
    }
    for (auto* item : items[level]) {
      const int value = Index(item, "x");
      if (item->Attr("h") == "true" || item->Attr("h") == "1") tree.hidden[level].insert(value);
      if (item->Attr("sd") == "false" || item->Attr("sd") == "0") tree.collapsed[level].insert(value);
    }
  }
  rows.field = tree.fields.front();
  std::vector<int> path;
  for (auto* line : order->All(S, "i")) {
    const int repeat = Index(line, "r", 0);
    if (repeat < 0 || size_t(repeat) > path.size()) return false;
    path.resize(repeat);
    for (auto* x : line->All(S, "x")) path.push_back(Index(x, "v", 0));
    const auto type = line->Attr("t");
    if (type == "grand") { rows.displayed.push_back(-1); continue; }
    const bool subtotal = type == SubtotalItemType(aggregation) || type == "default";
    if ((!type.empty() && type != "data" && !subtotal) || path.empty() || path.size() > entries.size()) return false;
    int key = -1;
    for (size_t level = 0; level < path.size(); ++level) {
      // Office uses 1048832 when the field has no item at this position.
      if (path[level] == 1048832) {
        if (!std::ranges::all_of(base::span(path).subspan(level), [](int item) { return item == 1048832; })) return false;
        break;
      }
      if (size_t(path[level]) >= items[level].size()) return false;
      auto* item = items[level][path[level]];
      const int member = Index(item, "x");
      if (member < 0) {
        if (!subtotal || level + 1 != path.size()) return false;
        tree.subtotal_item_fields.insert(tree.fields[level]);
        break;
      }
      key = tree.Key(key, member, level);
      tree.members[key].original = true;
    }
    if (key < 0) return false;
    auto& member = tree.members[key];
    if (subtotal) {
      if (member.level + 1 >= tree.Depth() || member.subtotal) return false;
      auto& kind = tree.subtotal_types[member.level];
      if (!kind.empty() && kind != type) return false;
      kind = type;
      member.subtotal = true;
      member.subtotal_first = member.children.empty();
    } else member.header = true;
    rows.displayed.push_back(subtotal ? tree.Subtotal(key) : key);
  }
  return !rows.displayed.empty();
}

bool ReadAxis(Node* table, std::string_view fields_name, std::string_view items_name,
              const std::vector<Node*>& fields, size_t measure_count, std::string_view aggregation, Axis& axis) {
  auto* declaration = table->First(S, fields_name);
  if (!declaration) {
    axis.displayed.push_back(-1);
    return true;
  }
  auto entries = declaration->All(S, "field");
  if (fields_name == "rowFields" && entries.size() >= 3 && entries.size() <= MultiLevelRows::kMaxLevels &&
      std::ranges::all_of(entries, [](Node* field) { return Index(field, "x") >= 0; }))
    return ReadMultiLevelRows(table->First(S, items_name), entries, fields, aggregation, axis);
  if (entries.empty() || entries.size() > 2) return false;
  if (fields_name == "rowFields" && entries.size() == 2 &&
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
    int previous_parent = -1;
    std::set<std::pair<int, int>> seen_subtotals;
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
      const auto custom = std::ranges::find(RowHierarchy::functions, type, SubtotalItemType);
      const bool subtotal = type == "default" || custom != RowHierarchy::functions.end();
      if ((!type.empty() && type != "data" && !subtotal) || path.empty() ||
          path.size() > 2 || size_t(path[0]) >= parents.size()) return false;
      int parent = Index(parents[path[0]], "x");
      int child = subtotal ? RowHierarchy::kSubtotal : RowHierarchy::kHeader;
      if (subtotal) {
        if (parent < 0 && parents[path[0]]->Attr("t") == type) parent = previous_parent;
        if (custom != RowHierarchy::functions.end()) {
          child = RowHierarchy::CustomChild(custom - RowHierarchy::functions.begin());
          hierarchy.custom_children.insert(child);
        }
        if (!seen_subtotals.emplace(parent, child).second) return false;
        hierarchy.subtotal_parents.insert(parent);
      }
      if (parent < 0) return false;
      previous_parent = parent;
      if (!subtotal && path.size() == 2 && path[1] != 1048832) {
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
    std::vector<int> children, leading_subtotals, trailing_subtotals;
    bool header = false;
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
    else if (child < 0) {
      (group.children.empty() ? group.leading_subtotals : group.trailing_subtotals).push_back(child);
    } else {
      group.children.push_back(key);
      old_members.insert(key);
    }
  }
  for (int parent : parents) {
    const auto& source = groups.at(parent);
    if (!layout || !source.children.empty())
      layout.emplace(GroupRows{{}, source.leading_subtotals, source.trailing_subtotals, source.header});
    if (!source.children.empty()) break;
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
    for (int child : group.leading_subtotals) next.push_back(hierarchy.Key(parent, child));
    if (!hierarchy.collapsed.contains(parent)) for (int key : group.children)
      if (rows.observed.contains(key) || show_all(fields[hierarchy.inner_field])) next.push_back(key);
    for (int child : group.trailing_subtotals) next.push_back(hierarchy.Key(parent, child));
    if (!group.leading_subtotals.empty() || !group.trailing_subtotals.empty()) hierarchy.subtotal_parents.insert(parent);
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
    if (child == RowHierarchy::kSubtotal) item->SetAttr("t", "default");
    if (child < RowHierarchy::kHeader) item->SetAttr("t", std::string(SubtotalItemType(RowHierarchy::Function(child))));
    if (child >= 0) {
      if (!inner.contains(child)) return false;
      item->Add("x")->SetAttr("v", base::NumberToString(inner.at(child)));
    }
  }
  order->SetAttr("count", base::NumberToString(next.size()));
  rows.displayed = std::move(next);
  return true;
}

bool UpdateMultiLevelRows(Node* table, const std::vector<Node*>& fields, Axis& rows, bool reindex) {
  auto& tree = *rows.multi_level;
  std::array<bool, MultiLevelRows::kMaxLevels> show_all{};
  struct Layout { bool header, subtotal, subtotal_first; };
  std::array<std::optional<Layout>, MultiLevelRows::kMaxLevels - 1> layouts;
  for (int level = 0; level < tree.Depth(); ++level) {
    const auto option = fields[tree.fields[level]]->Attr("showAll");
    show_all[level] = option == "true" || option == "1";
  }
  for (const auto& member : tree.members) {
    if (member.level + 1 < tree.Depth() && (member.header || member.subtotal) && !member.children.empty() &&
        !tree.collapsed[member.level].contains(member.value) && !layouts[member.level])
      layouts[member.level] = Layout{member.header, member.subtotal, member.subtotal_first};
  }
  std::vector<int> next;
  auto emit = [&](auto& self, int key) -> void {
    auto& member = tree.members[key];
    const int level = member.level;
    if (tree.hidden[level].contains(member.value) || (!member.observed && !show_all[level])) return;
    if (level + 1 == tree.Depth()) { next.push_back(key); return; }
    const bool collapsed = tree.collapsed[level].contains(member.value);
    if (!member.original && member.observed && !member.children.empty()) {
      // Tabular layouts may deliberately have neither a header nor a subtotal.
      if (const auto& layout = layouts[level]) {
        member.header = layout->header;
        member.subtotal = layout->subtotal;
        member.subtotal_first = layout->subtotal_first;
      }
    }
    if (member.header || (collapsed && !member.subtotal)) next.push_back(key);
    if (member.subtotal && member.subtotal_first) next.push_back(tree.Subtotal(key));
    if (!collapsed) for (int child : member.children) self(self, child);
    if (member.subtotal && !member.subtotal_first) next.push_back(tree.Subtotal(key));
  };
  for (int root : tree.roots) emit(emit, root);
  if (std::ranges::contains(rows.displayed, -1)) next.push_back(-1);
  if (next == rows.displayed && !reindex) return true;
  if (next.empty() || next.size() > kMaxDocumentBlocks) return false;
  std::array<std::map<int, int>, MultiLevelRows::kMaxLevels> positions;
  for (int level = 0; level < tree.Depth(); ++level) {
    auto items = fields[tree.fields[level]]->First(S, "items")->All(S, "item");
    for (size_t i = 0; i < items.size(); ++i) positions[level].emplace(Index(items[i], "x"), i);
  }
  auto* order = table->First(S, "rowItems");
  for (auto* line : order->All(S, "i")) order->Take(line);
  std::vector<int> previous;
  for (int row : next) {
    auto* line = order->Add("i");
    if (row == -1) { line->SetAttr("t", "grand"); line->Add("x"); previous.clear(); continue; }
    const int key = tree.MemberKey(row);
    if (row < -1) line->SetAttr("t", tree.subtotal_types[tree.members[key].level]);
    std::vector<int> path;
    for (int k = key; k >= 0; k = tree.members[k].parent) {
      const auto& m = tree.members[k];
      auto it = positions[m.level].find(m.value);
      if (it == positions[m.level].end()) return false;
      path.push_back(it->second);
    }
    std::ranges::reverse(path);
    size_t repeat = 0;
    while (repeat + 1 < path.size() && repeat < previous.size() && previous[repeat] == path[repeat]) ++repeat;
    if (repeat) line->SetAttr("r", base::NumberToString(repeat));
    for (size_t i = repeat; i < path.size(); ++i) line->Add("x")->SetAttr("v", base::NumberToString(path[i]));
    previous = std::move(path);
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
    if (key >= 0 && (axis.observed.contains(key) || (show_all && !axis.filtered)) && present.insert(key).second) keys.push_back(key);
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
      cache->Attr("enableRefresh") == "0" || cache->Attr("enableRefresh") == "false") return false;
  auto range = SourceRange(*model.doc, source->First(S, "worksheetSource"));
  if (!range || range->sheet >= model.doc->worksheet_styles.size()) return false;
  auto fields = pivot_fields->All(S, "pivotField");
  auto columns = cache_fields->All(S, "cacheField");
  const size_t source_width = range->cells.Width();
  if (fields.size() != columns.size() || source_width > columns.size() || columns.size() > 256) return false;
  if (size_t(range->cells.Height() - 1) > kMaxDocumentBlocks / columns.size()) return false;
  std::map<size_t, std::pair<double, double>> source_limits;
  struct ManualGroup {
    size_t source;
    Node* properties;
    Node* items;
    std::vector<int> mapping;
    std::vector<SheetOperand> labels;
    std::map<int, std::string> errors;
  };
  std::map<size_t, ManualGroup> manual_groups;
  std::set<size_t> grouped_sources;
  std::map<size_t, RangeGroup> range_groups;
  std::map<size_t, CalculatedField> calculated;
  for (size_t f = 0; f < columns.size(); ++f) {
    auto* field = columns[f];
    const bool derived = field->Attr("databaseField") == "0" || field->Attr("databaseField") == "false";
    if (derived != (f >= source_width)) return false;
    if (auto code = field->Attr("formula"); !code.empty()) {
      if (!derived || field->First(S, "fieldGroup")) return false;
      std::map<std::u16string, size_t> names;
      for (size_t i = 0; i < source_width; ++i)
        names.emplace(base::i18n::FoldCase(base::UTF8ToUTF16(columns[i]->Attr("name"))), i);
      auto formula = ParsePivotFormula(code, names, *model.doc, range->sheet);
      if (!formula) return false;
      calculated.emplace(f, std::move(*formula));
      continue;
    }
    auto* group = field->First(S, "fieldGroup");
    if (!group && !derived) continue;
    const int base_field = Index(group, "base");
    auto* props = First(group, S, "rangePr");
    auto* items = First(group, S, "groupItems");
    if (!derived && !props && !items && !First(group, S, "discretePr") && Index(group, "par") >= 0) continue;
    if (auto* discrete = First(group, S, "discretePr")) {
      if (props || !items || !derived || base_field < 0 || size_t(base_field) >= source_width) return false;
      ManualGroup manual{size_t(base_field), discrete, items, {}, {}, {}};
      for (const auto& member : items->children) {
        if (member->name.starts_with('#')) continue;
        if (member->Is(S, "e")) {
          manual.errors.emplace(manual.labels.size(), member->Attr("v"));
          manual.labels.emplace_back();
          continue;
        }
        auto value = CacheItem(member.get(), model.doc->date1904);
        if (!value) return false;
        manual.labels.push_back(std::move(*value));
      }
      for (auto* member : discrete->All(S, "x")) {
        const int index = Index(member, "v");
        if (index < 0 || size_t(index) >= manual.labels.size()) return false;
        manual.mapping.push_back(index);
      }
      grouped_sources.insert(base_field);
      manual_groups.emplace(f, std::move(manual));
      continue;
    }
    if (!props || !items || base_field < 0 || size_t(base_field) >= source_width ||
        (!derived && f != size_t(base_field)))
      return false;
    const auto group_by = props->Attr("groupBy");
    const bool numeric = group_by.empty() || group_by == "range";
    const bool days = group_by == "days";
    const auto step_attr = props->Attr("groupInterval");
    const auto step = step_attr.empty() ? std::optional(1.) : ParseSheetNumber(step_attr);
    if (!step || !std::isfinite(*step) || *step <= 0 || (days ? std::trunc(*step) != *step : !numeric && *step != 1)) return false;
    RangeGroup::Unit unit;
    if (group_by == "months") unit = RangeGroup::Unit::kMonth;
    else if (group_by == "quarters") unit = RangeGroup::Unit::kQuarter;
    else if (group_by == "years") unit = RangeGroup::Unit::kYear;
    else if (group_by == "hours") unit = RangeGroup::Unit::kHour;
    else if (group_by == "minutes") unit = RangeGroup::Unit::kMinute;
    else if (group_by == "seconds") unit = RangeGroup::Unit::kSecond;
    else if (days) unit = RangeGroup::Unit::kDays;
    else if (numeric) unit = RangeGroup::Unit::kRange;
    else return false;
    auto start = numeric ? ParseSheetNumber(props->Attr("startNum")) : ExcelDateSerial(props->Attr("startDate"), model.doc->date1904);
    auto end = numeric ? ParseSheetNumber(props->Attr("endNum")) : ExcelDateSerial(props->Attr("endDate"), model.doc->date1904);
    if (!start || !end || *end < *start || (!numeric && (*start < 0 || *end >= 2958466))) return false;
    if (days) {
      *start = std::floor(*start);
      *end = std::floor(*end);
    }
    const bool use_start = props->Attr("autoStart") != "0" && props->Attr("autoStart") != "false";
    const bool use_end = props->Attr("autoEnd") != "0" && props->Attr("autoEnd") != "false";
    std::vector<Node*> members;
    for (const auto& item : items->children) {
      if (item->name.starts_with('#')) continue;
      if (!item->Is(S, "s") && !item->Is(S, "n") && !(days && item->Is(S, "d"))) return false;
      members.push_back(item.get());
    }
    if (members.size() < 3 || members.size() > kMaxDocumentBlocks) return false;
    const int old_year = numeric ? 0 : int(ExcelCalendarDate(*start, model.doc->date1904).year());
    const int old_last = numeric ? 0 : int(ExcelCalendarDate(*end, model.doc->date1904).year());
    const int buckets = static_cast<int>(members.size() - 2);
    if (numeric) {
      const double steps = BinCoordinate(*end - *start, *step);
      if (!std::isfinite(steps) || steps > buckets || steps < buckets - 1.) return false;
    } else if (days) {
      // Excel can store a fixed set of 366 month/day labels (including February
      // 29), shared by all years in a calendar hierarchy.
      const auto span = 1 + std::floor((*end - *start) / *step);
      if (*step == 1 && buckets == 366 && (Index(group, "par") >= 0 || span != buckets))
        unit = RangeGroup::Unit::kCalendarDay;
      else if (buckets != span) return false;
    } else if (buckets != (unit == RangeGroup::Unit::kYear ? old_last - old_year + 1 :
                           unit == RangeGroup::Unit::kHour ? 24 :
                           unit == RangeGroup::Unit::kMinute || unit == RangeGroup::Unit::kSecond ? 60 :
                           unit == RangeGroup::Unit::kQuarter ? 4 : 12)) return false;
    int prepend = 0, append = 0;
    if ((use_start || use_end) && range->cells.Height() > 1) {
      auto [limits, inserted] = source_limits.try_emplace(base_field, std::numeric_limits<double>::infinity(),
                                                        -std::numeric_limits<double>::infinity());
      if (inserted) {
        auto dates = range->cells;
        ++dates.first.row;
        dates.first.column = dates.last.column = dates.first.column + base_field;
        if (!model.doc->VisitSheetCells(range->sheet, dates, [&](const Block& cell) {
              auto scalar = model.doc->ScalarValue(cell, model.doc->CalculatedValue(cell));
              auto value = scalar ? scalar->Number() : std::nullopt;
              if (!value || !std::isfinite(*value)) return false;
              limits->second.first = std::min(limits->second.first, *value);
              limits->second.second = std::max(limits->second.second, *value);
              return true;
            })) return false;
      }
      auto expand = [&](double& boundary, double value, bool lower) {
        if (days) {
          value = std::floor(value);
          if (value == boundary) return true;
          // Extend in whole buckets at the start so the original group indices
          // retain their meaning. A later date can still fit in the last bucket.
          if (unit == RangeGroup::Unit::kDays && lower) {
            const double count = std::ceil((boundary - value) / *step);
            if (count > kMaxDocumentBlocks - members.size()) return false;
            prepend = static_cast<int>(count);
            value = std::fma(-count, *step, boundary);
          } else if (unit == RangeGroup::Unit::kDays) {
            const double count = 1 + std::floor((value - *start) / *step) - buckets - prepend;
            if (count < 0 || count > kMaxDocumentBlocks - members.size()) return false;
            append = static_cast<int>(count);
          }
        }
        std::string label;
        if (numeric) {
          const double extra = std::ceil(BinCoordinate(std::abs(value - boundary), *step));
          if (!std::isfinite(extra) || extra > kMaxDocumentBlocks - members.size()) return false;
          (lower ? prepend : append) = static_cast<int>(extra);
          value = std::fma(lower ? -extra : extra, *step, boundary);
          if (!std::isfinite(value)) return false;
          label = base::NumberToString(value);
          props->SetAttr(lower ? "startNum" : "endNum", label);
        } else {
          auto iso = ExcelTimestamp(value, model.doc->date1904);
          if (!iso) return false;
          props->SetAttr(lower ? "startDate" : "endDate", *iso);
          label = (unit == RangeGroup::Unit::kHour || unit == RangeGroup::Unit::kMinute ||
                   unit == RangeGroup::Unit::kSecond) ? *iso : iso->substr(0, 10);
        }
        auto* endpoint = lower ? members.front() : members.back();
        const char sign = lower ? '<' : '>';
        if (!days || endpoint->Attr("v").starts_with(sign))
          endpoint->SetAttr("v", std::string(1, sign) + label);
        boundary = value;
        model.modified.insert(cache_path);
        return true;
      };
      if (use_start && limits->second.first < *start && !expand(*start, limits->second.first, true)) return false;
      if (use_end && limits->second.second > *end && !expand(*end, limits->second.second, false)) return false;
    }
    const int year = numeric ? 0 : int(ExcelCalendarDate(*start, model.doc->date1904).year());
    if (unit == RangeGroup::Unit::kYear) {
      prepend = old_year - year;
      append = int(ExcelCalendarDate(*end, model.doc->date1904).year()) - old_last;
    }
    if (prepend || append) {
      if (members.size() + prepend + append > kMaxDocumentBlocks) return false;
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
          const int key = old + prepend + (size_t(old + 1) == members.size() ? append : 0);
          if (key != old) {
            member->SetAttr("x", base::NumberToString(key));
            model.modified.insert(linked.part);
          }
        }
      }
      const auto type = members[1]->Local();
      auto add_bucket = [&](int index, Node* before) {
        if (days) {
          const double first = std::fma(double(index), *step, *start);
          auto from = ExcelTimestamp(first, model.doc->date1904);
          const double limit = use_end ? (model.doc->date1904 ? 2957003. : 2958465.) : *end;
          auto to = ExcelTimestamp(std::min(limit, first + *step - 1), model.doc->date1904);
          if (!from || !to) return false;
          if (type == "d") items->Add("d", before)->SetAttr("v", *from);
          else if (type == "n") items->Add("n", before)->SetAttr("v", base::NumberToString(first));
          else {
            auto label = from->substr(0, 10);
            if (*step > 1) label += " - " + to->substr(0, 10);
            items->Add("s", before)->SetAttr("v", label);
          }
        } else if (!numeric) items->Add(type, before)->SetAttr("v", base::NumberToString(year + index));
        else {
          const double low = std::fma(double(index), *step, *start);
          const bool integers = std::trunc(*step) == *step && std::trunc(low) == low;
          const double high = std::min(*end, low + *step - (integers ? 1. : 0.));
          items->Add("s", before)->SetAttr("v", base::NumberToString(low) + "-" + base::NumberToString(high));
        }
        return true;
      };
      for (int i = 0; i < prepend; ++i) if (!add_bucket(i, members[1])) return false;
      for (int i = 0; i < append; ++i) if (!add_bucket(prepend + buckets + i, members.back())) return false;
      members.clear();
      for (const auto& item : items->children) if (!item->name.starts_with('#')) members.push_back(item.get());
      items->SetAttr("count", base::NumberToString(members.size()));
      model.modified.insert(cache_path);
    }
    RangeGroup dates{size_t(base_field), unit, *start, *end, year, {}, *step};
    for (auto* member : members) {
      auto label = CacheItem(member, model.doc->date1904);
      if (!label) return false;
      dates.labels.push_back(std::move(*label));
    }
    range_groups.emplace(f, std::move(dates));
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
    if (auto* extensions = data->First(S, "extLst")) {
      for (auto* extension : extensions->All(S, "ext")) {
        auto* extended = extension->First(Ns::kSheet2010, "dataField");
        auto mode = Attr(extended, "pivotShowAs");
        if (!mode.empty()) display = std::move(mode);
      }
    }
    if (field < 0 || size_t(field) >= fields.size() ||
        (!aggregation.empty() && aggregation != "sum" && aggregation != "count" && aggregation != "countNums" &&
         aggregation != "average" && aggregation != "min" && aggregation != "max" &&
         aggregation != "product" && !variance(aggregation)) ||
        (!display.empty() && display != "normal" && display != "percentOfRow" &&
         display != "percentOfCol" && display != "percentOfTotal" && display != "runTotal" && display != "difference" &&
         display != "percent" && display != "percentDiff" && display != "index" &&
         display != "rankAscending" && display != "rankDescending" && display != "percentOfParentRow" &&
         display != "percentOfParentCol" && display != "percentOfRunningTotal" && display != "percentOfParent")) return false;
    measures.push_back({size_t(field), std::move(aggregation), std::move(display), Index(data, "baseField", 0), Index(data, "baseItem", 0)});
    measure_fields.insert(field);
  }
  if (measures.empty() || std::ranges::any_of(measures, [&](const Measure& m) {
        return m.field >= source_width && (!calculated.contains(m.field) ||
                                          (!m.aggregation.empty() && m.aggregation != "sum"));
      })) return false;
  Axis rows, cols;
  const auto row_aggregation = measures.front().aggregation.empty() ? "sum" : measures.front().aggregation;
  if (!ReadAxis(table, "rowFields", "rowItems", fields, measures.size(), row_aggregation, rows) ||
      !ReadAxis(table, "colFields", "colItems", fields, measures.size(), row_aggregation, cols) ||
      (rows.multi_level && std::ranges::any_of(measures, [&](const Measure& m) {
        if (!m.display.empty() && m.display != "normal" && m.display != "percentOfTotal" && m.display != "percentOfCol" && m.display != "percentOfRow" && m.display != "percentOfParentRow" &&
            !((m.display == "runTotal" || m.display == "percentOfRunningTotal") && std::ranges::contains(rows.multi_level->fields, m.base_field))) return true;
        const auto subtotal = SubtotalItemType(m.aggregation.empty() ? std::string_view("sum") : std::string_view(m.aggregation));
        return std::ranges::any_of(rows.multi_level->subtotal_types, [&](const auto& type) {
          return !type.empty() && type != "default" && type != subtotal;
        });
      })) ||
      (!rows.measures.empty() && !cols.measures.empty()) ||
      (measures.size() > 1 && rows.measures.empty() && cols.measures.empty())) return false;
  struct CaptionFilter {
    int field;
    std::string comparison;
    std::u16string first, second;
    bool Matches(std::u16string_view value, const icu::Collator* collator) const {
      if (comparison == "captionBeginsWith") return value.starts_with(first);
      if (comparison == "captionNotBeginsWith") return !value.starts_with(first);
      if (comparison == "captionEndsWith") return value.ends_with(first);
      if (comparison == "captionNotEndsWith") return !value.ends_with(first);
      if (comparison == "captionContains") return value.contains(first);
      if (comparison == "captionNotContains") return !value.contains(first);
      auto compare = [&](std::u16string_view criterion) {
        return collator ? static_cast<int>(base::i18n::CompareString16WithCollator(*collator, value, criterion)) :
                          value.compare(criterion);
      };
      const int order = compare(first);
      if (comparison == "captionEqual") return order == 0;
      if (comparison == "captionNotEqual") return order != 0;
      if (comparison == "captionLessThan") return order < 0;
      if (comparison == "captionLessThanOrEqual") return order <= 0;
      if (comparison == "captionGreaterThan") return order > 0;
      if (comparison == "captionGreaterThanOrEqual") return order >= 0;
      if (comparison == "captionBetween") return order >= 0 && compare(second) <= 0;
      return order < 0 || compare(second) > 0;
    }
    std::map<int, std::u16string> captions;
  };
  struct Summary {
    long double value = 0, mean = 0;
    size_t count = 0;
    std::string error;
  };
  struct ValueFilter {
    int field;
    size_t source;
    std::string aggregation;
    std::string comparison;
    double first = 0, second = 0;
    double rank_limit = 0;
    bool bottom = false;
    Node* ranking = nullptr;
    std::map<int, Summary> totals;
  };
  std::vector<CaptionFilter> captions;
  std::unique_ptr<icu::Collator> caption_collator;
  std::optional<ValueFilter> value_filter;
  if (auto* filters = table->First(S, "filters")) {
    if (rows.hierarchy || rows.multi_level || table->Attr("subtotalHiddenItems") == "1" ||
        table->Attr("subtotalHiddenItems") == "true") return false;
    for (auto* filter : filters->All(S, "filter")) {
      const int field = Index(filter, "fld");
      if (field < 0 || (field != rows.field && field != cols.field) || range_groups.contains(field) ||
          !filter->Attr("mpFld").empty() || !filter->Attr("iMeasureHier").empty()) return false;
      (field == rows.field ? rows : cols).filtered = true;
      const auto type = filter->Attr("type");
      if (type.starts_with("caption")) {
        constexpr std::string_view supported[] = {"captionEqual", "captionNotEqual", "captionBeginsWith", "captionNotBeginsWith",
            "captionEndsWith", "captionNotEndsWith", "captionContains", "captionNotContains", "captionLessThan", "captionLessThanOrEqual",
            "captionGreaterThan", "captionGreaterThanOrEqual", "captionBetween", "captionNotBetween"};
        if (!std::ranges::contains(supported, type)) return false;
        if (!caption_collator) {
          UErrorCode status = U_ZERO_ERROR;
          caption_collator.reset(icu::Collator::createInstance(status));
          if (caption_collator) caption_collator->setStrength(icu::Collator::SECONDARY);
        }
        auto& caption = captions.emplace_back(field, type, base::i18n::FoldCase(DecodeSheetString(filter->Attr("stringValue1"))),
            base::i18n::FoldCase(DecodeSheetString(filter->Attr("stringValue2"))));
        if (auto* items = fields[field]->First(S, "items")) for (auto* item : items->All(S, "item")) {
          if (!item->Attr("n").empty()) caption.captions.emplace(Index(item, "x"), DecodeSheetString(item->Attr("n")));
        }
      } else if ((type == "count" || type == "sum" || type == "percent" || type.starts_with("value")) && !value_filter) {
        const int i = Index(filter, "iMeasure");
        auto* column = First(First(filter, S, "autoFilter"), S, "filterColumn");
        auto* custom = First(column, S, "customFilters");
        if (i < 0 || size_t(i) >= measures.size() || measures[i].field >= source_width) return false;
        const auto& aggregation = measures[i].aggregation;
        if (type == "count" || type == "sum" || type == "percent") {
          auto* top = First(column, S, "top10");
          auto n = ParseSheetNumber(Attr(top, "val"));
          if (!n || !std::isfinite(*n) || *n <= 0 || (type == "percent" && *n > 100) ||
              (type == "count" && (*n > INT_MAX || *n != std::trunc(*n) ||
                                    Attr(top, "percent") == "1" || Attr(top, "percent") == "true"))) return false;
          auto& ranking = value_filter.emplace(field, measures[i].field, std::string(aggregation), type);
          ranking.rank_limit = *n;
          ranking.ranking = top;
          ranking.bottom = top->Attr("top") == "0" || top->Attr("top") == "false";
          continue;
        }
        if (!custom) return false;
        std::string comparison = type.substr(5);
        if (comparison.empty()) return false;
        comparison.front() = base::ToLowerASCII(comparison.front());
        constexpr std::array<std::string_view, 8> comparisons = {"equal", "notEqual", "lessThan", "lessThanOrEqual",
            "greaterThan", "greaterThanOrEqual", "between", "notBetween"};
        if (!std::ranges::contains(comparisons, comparison)) return false;
        const bool outside = comparison == "notBetween";
        const bool interval = outside || comparison == "between";
        const auto criteria = custom->All(S, "customFilter");
        const bool conjunction = custom->Attr("and") == "1" || custom->Attr("and") == "true";
        if (criteria.size() != (interval ? 2u : 1u) || (interval && conjunction == outside)) return false;
        std::optional<double> first, second;
        for (auto* criterion : criteria) {
          auto limit = ParseSheetNumber(criterion->Attr("val"));
          if (!limit || !std::isfinite(*limit)) return false;
          auto op = criterion->Attr("operator");
          if (op.empty()) op = "equal";
          if (op == (interval ? (outside ? "lessThan" : "greaterThanOrEqual") : comparison)) first = limit;
          else if (interval && op == (outside ? "greaterThan" : "lessThanOrEqual")) second = limit;
          else return false;
        }
        if (!first || (interval && !second)) return false;
        value_filter.emplace(field, measures[i].field, std::string(aggregation), std::move(comparison), *first, second.value_or(0));
      } else return false;
    }
  }
  auto* location = table->First(S, "location");
  const int dr = Index(location, "firstDataRow"), dc = Index(location, "firstDataCol");
  if (dr < 0 || dc < 0 || dr + int64_t(rows.displayed.size()) != report.result.last.row - report.result.first.row + 1 ||
      dc + int64_t(cols.displayed.size()) != report.result.last.column - report.result.first.column + 1 ||
      uint64_t(dr + rows.displayed.size()) * (dc + cols.displayed.size()) > kMaxDocumentBlocks) return false;
  std::vector<std::set<int>> hidden(columns.size());
  std::map<int, int> selected_pages;
  if (rows.field >= 0) hidden[rows.field] = rows.excluded;
  if (rows.hierarchy) hidden[rows.hierarchy->inner_field] = rows.hierarchy->hidden;
  if (rows.multi_level) for (int level = 0; level < rows.multi_level->Depth(); ++level)
    hidden[rows.multi_level->fields[level]] = rows.multi_level->hidden[level];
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
  auto row_dimension = [&](int field) {
    return field == rows.field || (rows.hierarchy && rows.hierarchy->inner_field == field) ||
           (rows.multi_level && std::ranges::contains(rows.multi_level->fields, field));
  };
  auto unused = [&](size_t f) {
    return transient && !manual_groups.contains(f) && !grouped_sources.contains(f) && !row_dimension(f) && cols.field != int(f) && !measure_fields.contains(f) &&
           !selected_pages.contains(f) && hidden[f].empty();
  };
  std::set<size_t> operands;
  for (const auto& measure : measures) if (auto it = calculated.find(measure.field); it != calculated.end())
    operands.insert(it->second.inputs.begin(), it->second.inputs.end());
  for (const auto& [f, formula] : calculated)
    if (row_dimension(f) || cols.field == int(f) || selected_pages.contains(f) || !hidden[f].empty()) return false;
  for (size_t f = 0; f < columns.size(); ++f) {
    if (f >= source_width || unused(f)) continue;
    auto* items = columns[f]->First(S, "sharedItems");
    const bool inline_values = (measure_fields.contains(f) || operands.contains(f)) &&
        (first_record.empty() || !first_record[f]->Is(S, "x"));
    if (!items && (transient || inline_values)) {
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
    if (inline_values && labels[f].empty() && !grouped_sources.contains(f)) {
      if (row_dimension(f) || cols.field == int(f) || selected_pages.contains(f) ||
          items->Attr("containsDate") == "1" || items->Attr("containsDate") == "true") return false;
      direct.try_emplace(f);
    }
  }
  for (const auto& [field, group] : manual_groups)
    if (group.mapping.size() != labels[group.source].size()) return false;
  struct ItemFormula { int member; CalculatedField calculation; };
  std::vector<ItemFormula> item_formulas;
  std::map<int, std::vector<size_t>> formulas_by_member;
  int item_field = -1;
  if (auto* list = cache->First(S, "calculatedItems")) {
    if (rows.hierarchy || rows.multi_level || !range_groups.empty() || !manual_groups.empty() || !calculated.empty() ||
        value_filter || !captions.empty() || std::ranges::any_of(measures, [](const auto& m) {
          return !m.aggregation.empty() && m.aggregation != "sum";
        })) return false;
    std::map<std::u16string, size_t> names;
    std::set<int> outputs;
    std::vector<int> order;
    std::vector<Node*> report_items;
    std::u16string qualifier;
    size_t formula_work = 0;
    for (auto* item : list->All(S, "calculatedItem")) {
      int field = Index(item, "field");
      if (field < 0 || (field != rows.field && field != cols.field) || (item_field >= 0 && item_field != field) ||
          !hidden[field].empty() || labels[field].size() > 16384) return false;
      if (item_field < 0) {
        item_field = field;
        auto* members = fields[field]->First(S, "items");
        if (!members) return false;
        report_items = members->All(S, "item");
        qualifier = base::i18n::FoldCase(base::UTF8ToUTF16(columns[field]->Attr("name")));
        std::set<int> seen;
        for (int key : (item_field == rows.field ? rows : cols).displayed)
          if (key >= 0 && seen.insert(key).second) order.push_back(key);
        for (size_t i = 0; i < labels[field].size(); ++i) {
          auto* name = std::get_if<std::u16string>(&labels[field][i]);
          if (name && !names.emplace(base::i18n::FoldCase(*name), i).second) return false;
        }
      }
      auto* area = item->First(S, "pivotArea");
      auto* refs = First(area, S, "references");
      if (!refs || refs->All(S, "reference").size() != 1 || !area->Attr("offset").empty()) return false;
      auto* ref = refs->First(S, "reference");
      if (Index(ref, "field") != field || ref->All(S, "x").size() != 1 ||
          ref->Attr("byPosition") == "1" || ref->Attr("byPosition") == "true") return false;
      int key = Index(ref->First(S, "x"), "v", 0);
      if (key < 0) return false;
      if (area->Attr("cacheIndex") != "1" && area->Attr("cacheIndex") != "true") {
        if (size_t(key) >= report_items.size()) return false;
        key = Index(report_items[key], "x");
      }
      if (key < 0 || size_t(key) >= labels[field].size() || !outputs.insert(key).second) return false;
      auto formula = ParsePivotFormula(item->Attr("formula"), names, *model.doc, range->sheet, qualifier, order, key);
      if (!formula || formula->inputs.empty() || !CanDistributeItemFormula(*formula)) return false;
      formula_work += formula->formula.size();
      if (formula_work > kMaxDocumentBlocks) return false;
      for (size_t input : formula->inputs) formulas_by_member[input].push_back(item_formulas.size());
      item_formulas.push_back({key, std::move(*formula)});
    }
    for (int output : outputs) if (formulas_by_member.contains(output)) return false;
  }
  auto* extensions = First(record_part, S, "extLst");
  while (record_part && records.size() < source_rows) {
    auto* row = record_part->Add("r", extensions);
    for (size_t f = 0; f < record_width; ++f) row->Add(direct.contains(f) || calculated.contains(f) ? "m" : "x");
    records.push_back(row);
  }
  using Group = std::pair<int, int>;
  std::vector<std::map<Group, Summary>> summaries(measures.size());
  std::map<Group, std::map<size_t, Summary>> field_sums;
  struct FilterRow {
    int row, column;
    std::vector<SheetOperand> values;
    std::vector<std::string> errors;
  };
  std::vector<FilterRow> pending;
  auto add_value = [&](Summary& group, std::string_view aggregation, const SheetOperand& operand, const std::string& error) {
    const auto* number = std::get_if<double>(&operand);
    if (aggregation == "count" || aggregation == "countNums") {
      group.value += aggregation == "count" ? !error.empty() || !std::holds_alternative<std::monostate>(operand) : number != nullptr;
    } else if (!error.empty()) {
      if (group.error.empty()) group.error = error;
      return;
    } else if (!number) return;
    else if (aggregation == "max") group.value = group.count ? std::max<long double>(group.value, *number) : *number;
    else if (aggregation == "min") group.value = group.count ? std::min<long double>(group.value, *number) : *number;
    else if (aggregation == "product") group.value = group.count ? group.value * *number : *number;
    else if (variance(aggregation)) {
      const long double delta = *number - group.mean;
      group.mean += delta / (group.count + 1);
      group.value += delta * (*number - group.mean);
    } else group.value += *number;
    ++group.count;
  };
  auto finish_value = [&](Summary& group, std::string_view aggregation) {
    if (!group.error.empty()) return;
    if (variance(aggregation) || aggregation == "average") {
      const size_t sample = aggregation == "var" || aggregation == "stdDev";
      if (group.count <= sample) { group.error = "#DIV/0!"; return; }
      group.value /= group.count - sample;
      if (aggregation.starts_with("stdDev")) group.value = std::sqrt(group.value);
    }
    if (!std::isfinite(static_cast<double>(group.value))) group.error = "#NUM!";
  };
  auto group_function = [&](int row_key, const Measure& measure) -> std::string_view {
    if (rows.hierarchy && row_key >= 0) {
      int child = rows.hierarchy->members[row_key].second;
      if (child < RowHierarchy::kHeader) return RowHierarchy::Function(child);
    }
    return measure.aggregation;
  };
  auto accumulate = [&](int row_key, int col_key, int child_key, const MultiLevelRows::Path& path,
                        const std::vector<SheetOperand>& values, const std::vector<std::string>& errors) {
    int subtotal_key = -1;
    if (rows.multi_level) {
      auto& tree = *rows.multi_level;
      int key = -1;
      for (int level = 0; level < tree.Depth(); ++level) {
        if (path[level] < 0) return false;
        key = tree.Key(key, path[level], level);
        tree.members[key].observed = true;
        row_key = key;
      }
    }
    if (rows.hierarchy) {
      subtotal_key = rows.hierarchy->Key(row_key, -1);
      row_key = rows.hierarchy->Key(row_key, child_key);
    }
    if (rows.field >= 0) rows.observed.insert(row_key);
    if (cols.field >= 0) cols.observed.insert(col_key);
    std::set<Group> totals{{row_key, col_key}, {row_key, -1}, {subtotal_key, col_key},
                           {subtotal_key, -1}, {-1, col_key}, {-1, -1}};
    if (rows.hierarchy) {
      const int parent = rows.hierarchy->members[row_key].first;
      for (int child : rows.hierarchy->custom_children) {
        const int key = rows.hierarchy->Key(parent, child);
        totals.emplace(key, col_key);
        totals.emplace(key, -1);
      }
    }
    if (rows.multi_level) {
      const auto& members = rows.multi_level->members;
      for (int ancestor = members[row_key].parent; ancestor >= 0; ancestor = members[ancestor].parent) {
        totals.emplace(ancestor, col_key);
        totals.emplace(ancestor, -1);
      }
    }
    for (size_t input : operands) {
      for (const auto& key : totals) {
        auto& sum = field_sums[key][input];
        if (sum.error.empty()) sum.error = errors[input];
        if (const auto* n = std::get_if<double>(&values[input])) sum.value += *n;
      }
    }
    for (size_t i = 0; i < measures.size(); ++i) {
      const auto measure = measures[i].field;
      if (calculated.contains(measure)) {
        for (const auto& key : totals) ++summaries[i][key].count;
        continue;
      }
      for (const auto& key : totals) {
        auto aggregation = group_function(key.first, measures[i]);
        if (errors[measure].empty() && !std::holds_alternative<double>(values[measure]) &&
            aggregation != "count" && aggregation != "countNums" && aggregation != "average" && !variance(aggregation)) continue;
        add_value(summaries[i][key], aggregation, values[measure], errors[measure]);
      }
    }
    return true;
  };
  std::set<size_t> extended;
  size_t evaluated_tokens = 0;
  std::vector<int> source_members(manual_groups.empty() ? 0 : source_width, -1);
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
    MultiLevelRows::Path path;
    path.fill(-1);
    int row_key = -1, child_key = -1, col_key = -1;
    bool visible = true;
    std::vector<Node*> record;
    if (record_part) {
      for (const auto& item : records[r]->children)
        if (!item->name.starts_with('#')) record.push_back(item.get());
      if (record.size() != record_width) return false;
    }
    for (size_t f = 0; f < columns.size(); ++f) {
      if (unused(f) || calculated.contains(f)) continue;
      auto* item = record_part && f < record_width ? record[f] : nullptr;
      auto group = range_groups.find(f);
      auto select_member = [&](int key) {
        if (int(f) == rows.field) row_key = key;
        if (rows.multi_level) for (int level = 0; level < rows.multi_level->Depth(); ++level)
          if (rows.multi_level->fields[level] == int(f)) path[level] = key;
        if (rows.hierarchy && int(f) == rows.hierarchy->inner_field) child_key = key;
        if (int(f) == cols.field) col_key = key;
        visible &= !hidden[f].contains(key) && (!selected_pages.contains(f) || key == selected_pages.at(f));
      };
      if (auto found = manual_groups.find(f); found != manual_groups.end()) {
        auto& manual = found->second;
        const auto base_column = manual.source;
        const int member = source_members[base_column];
        if (member < 0 || size_t(member) > manual.mapping.size()) return false;
        if (size_t(member) == manual.mapping.size()) {
          const int key = manual.labels.size();
          if (!errors[base_column].empty()) {
            manual.items->Add("e")->SetAttr("v", errors[base_column]);
            manual.errors.emplace(key, errors[base_column]);
          } else if (!AppendCacheItem(manual.items, values[base_column], model.doc->date1904)) return false;
          manual.labels.push_back(values[base_column]);
          manual.mapping.push_back(key);
          manual.properties->Add("x")->SetAttr("v", base::NumberToString(key));
          manual.properties->SetAttr("count", base::NumberToString(manual.mapping.size()));
          manual.items->SetAttr("count", base::NumberToString(manual.labels.size()));
          cache_changed = true;
        }
        const int key = manual.mapping[member];
        values[f] = manual.labels[key];
        if (auto error = manual.errors.find(key); error != manual.errors.end()) errors[f] = error->second;
        select_member(key);
        if (item && !item->Is(S, "x")) return false;
        if (item && Index(item, "v") != key) {
          item->SetAttr("v", base::NumberToString(key));
          cache_changed = true;
        }
        continue;
      }
      if (group != range_groups.end()) {
        const auto& dates = group->second;
        const double* serial = std::get_if<double>(&values[dates.source]);
        if (!serial || !std::isfinite(*serial)) return false;
        int key;
        const bool calendar_day = dates.unit == RangeGroup::Unit::kCalendarDay;
        const double position = (calendar_day || dates.unit == RangeGroup::Unit::kDays) ? std::floor(*serial) : *serial;
        if (position < dates.start) key = 0;
        else if (position > dates.end) key = static_cast<int>(dates.labels.size()) - 1;
        else if (calendar_day) {
          using namespace std::chrono;
          const auto date = ExcelCalendarDate(position, model.doc->date1904);
          const sys_days leap_day(year(2000) / date.month() / date.day());
          key = !model.doc->date1904 && position == 60 ? 60 : 1 + (leap_day - sys_days(year(2000)/1/1)).count();
        } else if (dates.unit == RangeGroup::Unit::kHour || dates.unit == RangeGroup::Unit::kMinute ||
                   dates.unit == RangeGroup::Unit::kSecond) {
          // Recover the clock component without losing a second to serial-date roundoff.
          const double clock = (position - std::floor(position)) * 86400.;
          const double roundoff = (std::nextafter(position, position + 1.) - position) * 43200.;
          const int seconds = std::min(86399, base::ClampFloor(std::nextafter(clock + roundoff, clock + 1.)));
          key = 1 + (dates.unit == RangeGroup::Unit::kHour ? seconds / 3600 :
                     dates.unit == RangeGroup::Unit::kMinute ? seconds / 60 % 60 : seconds % 60);
        } else if (dates.unit == RangeGroup::Unit::kRange || dates.unit == RangeGroup::Unit::kDays) {
          const double offset = BinCoordinate(position - dates.start, dates.interval);
          key = 1 + std::min(base::ClampFloor(offset), static_cast<int>(dates.labels.size()) - 3);
        } else {
          const auto date = ExcelCalendarDate(*serial, model.doc->date1904);
          const int month = int(unsigned(date.month()));
          key = dates.unit == RangeGroup::Unit::kYear ? int(date.year()) - dates.first_year + 1 :
                dates.unit == RangeGroup::Unit::kQuarter ? (month - 1) / 3 + 1 : month;
        }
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
        if (f < source_members.size()) source_members[f] = key;
        if (group == range_groups.end()) select_member(key);
      }
    }
    if (!visible) continue;
    for (const auto& filter : captions) {
      const int member = filter.field == rows.field ? row_key : col_key;
      auto alias = filter.captions.find(member);
      const auto& operand = values[filter.field];
      std::u16string caption;
      if (alias != filter.captions.end()) caption = alias->second;
      else if (auto* text = std::get_if<std::u16string>(&operand)) caption = *text;
      else if (auto* number = std::get_if<double>(&operand)) caption = base::NumberToString16(*number);
      else if (auto* flag = std::get_if<bool>(&operand)) caption = *flag ? u"TRUE" : u"FALSE";
      else caption = base::UTF8ToUTF16(errors[filter.field]);
      if (!filter.Matches(base::i18n::FoldCase(caption), caption_collator.get())) { visible = false; break; }
    }
    if (!visible) continue;
    if (value_filter) {
      const int member = value_filter->field == rows.field ? row_key : col_key;
      auto& total = value_filter->totals[member];
      const auto f = value_filter->source;
      add_value(total, value_filter->aggregation, values[f], errors[f]);
      pending.push_back({row_key, col_key, std::move(values), std::move(errors)});
    } else {
      if (!accumulate(row_key, col_key, child_key, path, values, errors)) return false;
      const int member = item_field == rows.field ? row_key : col_key;
      auto related = formulas_by_member.find(member);
      if (related == formulas_by_member.end()) continue;
      for (size_t index : related->second) {
        const auto& item = item_formulas[index];
        evaluated_tokens += item.calculation.formula.size() * measure_fields.size();
        if (evaluated_tokens > 8 * kMaxDocumentBlocks) return false;
        auto derived_values = values;
        auto derived_errors = errors;
        for (auto field : measure_fields) {
          if (!errors[field].empty()) continue;
          const auto* number = std::get_if<double>(&values[field]);
          if (!number) continue;
          std::vector<SheetOperand> stack;
          for (const auto& token : item.calculation.formula) {
            if (const auto* ref = std::get_if<SheetCommand::RangeArgument>(&token))
              stack.emplace_back(ref->cells.first.column == member ? *number : 0.);
            else if (const auto* constant = std::get_if<double>(&token)) stack.emplace_back(*constant);
            else {
              derived_errors[field] = ApplySheetOperator(std::get<SheetCommand::Operator>(token), stack);
              if (!derived_errors[field].empty()) break;
            }
          }
          if (derived_errors[field].empty()) {
            if (stack.size() != 1 || !std::holds_alternative<double>(stack.front())) return false;
            derived_values[field] = std::move(stack.front());
          }
        }
        if (!accumulate(item_field == rows.field ? item.member : row_key,
                        item_field == cols.field ? item.member : col_key, -1, {}, derived_values, derived_errors)) return false;
      }
    }
  }
  // The threshold applies to the member total, before computing the visible grand total.
  std::optional<long double> cutoff;
  if (value_filter) {
    for (auto& [member, total] : value_filter->totals) finish_value(total, value_filter->aggregation);
  }
  if (value_filter && value_filter->ranking) {
    std::vector<long double> values;
    for (const auto& [member, total] : value_filter->totals)
      if (total.error.empty()) values.push_back(total.value);
    if (!values.empty()) {
      auto order = [&](long double a, long double b) { return value_filter->bottom ? a < b : a > b; };
      if (value_filter->comparison == "count") {
        auto nth = values.begin() + std::min(values.size(), size_t(value_filter->rank_limit)) - 1;
        std::nth_element(values.begin(), nth, values.end(), order);
        cutoff = *nth;
      } else {
        std::sort(values.begin(), values.end(), order);
        long double target = value_filter->rank_limit;
        if (value_filter->comparison == "percent")
          target *= std::accumulate(values.begin(), values.end(), 0.L) / 100;
        long double running = 0;
        for (long double value : values) {
          cutoff = value;
          running += value;
          if (running >= target) break;
        }
      }
      value_filter->ranking->SetAttr("filterVal", base::NumberToString(double(*cutoff)));
    } else std::erase_if(value_filter->ranking->attrs, [](const auto& attr) {
      return attr.uri.empty() && attr.name == "filterVal";
    });
  }
  for (const auto& row : pending) {
    const int member = value_filter->field == rows.field ? row.row : row.column;
    const auto& total = value_filter->totals.at(member);
    if (!total.error.empty()) continue;
    const long double value = total.value;
    const bool selected = value_filter->ranking ?
        cutoff && (value_filter->bottom ? value <= *cutoff : value >= *cutoff) :
        CompareCellNumber(value_filter->comparison, value, value_filter->first, value_filter->second, false);
    if (selected && !accumulate(row.row, row.column, -1, {}, row.values, row.errors)) return false;
  }
  for (size_t f : extended) UpdateCacheTypes(columns[f]->First(S, "sharedItems"), labels[f].size());
  // Report-item indices refer to groupItems. Cache records for source fields
  // still reference the original dates in sharedItems.
  for (auto& [f, group] : range_groups) {
    labels[f] = std::move(group.labels);
    error_labels[f].clear();
  }
  for (auto& [field, group] : manual_groups) {
    labels[field] = std::move(group.labels);
    error_labels[field] = std::move(group.errors);
  }
  bool reindex_subtotals = false;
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
    if (rows.multi_level && rows.multi_level->subtotal_item_fields.contains(f)) reindex_subtotals = true;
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
  if (rows.multi_level && !UpdateMultiLevelRows(table, fields, rows, reindex_subtotals)) return false;
  if (rows.hierarchy && !UpdateRowHierarchy(table, fields, rows)) return false;
  if ((rows.field >= 0 && !rows.hierarchy && !rows.multi_level && !UpdateAxis(table, fields[rows.field], "rowItems", rows)) ||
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
      MultiLevelRows::Path label_columns{};
      std::array<bool, MultiLevelRows::kMaxLevels> repeat_labels{};
      if (axis.multi_level) {
        const int depth = axis.multi_level->Depth();
        if (header_depth < 1 || header_depth > depth) return std::vector<Model::PivotTrack>();
        for (int level = 0; level < depth; ++level) {
          auto* field = fields[axis.multi_level->fields[level]];
          if (level + 1 < depth) {
            const auto compact = field->Attr("compact"), outline = field->Attr("outline");
            const bool separate = header_depth == depth || compact == "0" || compact == "false" ||
                                  outline == "0" || outline == "false";
            label_columns[level + 1] = std::min(label_columns[level] + int(separate), header_depth - 1);
          }
          if (auto* list = field->First(S, "extLst")) for (auto* ext : list->All(S, "ext")) {
            auto fill = Attr(ext->First(Ns::kSheet2010, "pivotField"), "fillDownLabels");
            repeat_labels[level] = fill == "1" || fill == "true";
          }
        }
      }
      auto label_members = [&](const std::vector<int>& lines, size_t i) {
        MultiLevelRows::Path values, previous;
        values.fill(-1);
        previous.fill(-1);
        const auto& tree = *axis.multi_level;
        if (i) for (int k = tree.MemberKey(lines[i-1]); k >= 0; k = tree.members[k].parent)
          previous[tree.members[k].level] = k;
        for (int k = tree.MemberKey(lines[i]); k >= 0; k = tree.members[k].parent) {
          const int level = tree.members[k].level, col = label_columns[level];
          if (values[col] < 0 && (k == tree.MemberKey(lines[i]) || previous[level] != k || repeat_labels[level]))
            values[col] = k;
        }
        return values;
      };
      for (size_t i = 0; i < old.size(); ++i) {
        const size_t measure = measures.empty() ? 0 : measures[i];
        positions.try_emplace({old[i], measure}, prefix + i);
        if (axis.multi_level && old[i] != -1) {
          const auto& tree = *axis.multi_level;
          const int level = tree.members[tree.MemberKey(old[i])].level;
          row_templates.try_emplace(level * 2 + (old[i] < -1), prefix + i);
        }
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
        if (axis.multi_level && key != -1) {
          const auto& tree = *axis.multi_level;
          const int member = tree.MemberKey(key);
          const int level = tree.members[member].level;
          auto source = row_templates.find(level * 2 + (key < -1));
          if (source == row_templates.end()) source = row_templates.find(level * 2);
          if (source == row_templates.end()) source = row_templates.begin();
          if (it == positions.end() && source == row_templates.end()) return std::vector<Model::PivotTrack>();
          const int original = it != positions.end() ? it->second : source->second;
          Model::PivotTrack track{original, {}, {}, 1, level == 0 ? member : tree.members[member].parent};
          auto old_labels = label_members(old, original - prefix);
          auto new_labels = label_members(axis.displayed, i);
          for (int c = 0; c < header_depth; ++c) {
            if (old_labels[c] == new_labels[c]) continue;
            if (new_labels[c] < 0) {
              track.row_labels.emplace(c, std::pair{SheetOperand(std::monostate{}), std::string()});
              continue;
            }
            const auto& m = tree.members[new_labels[c]];
            const int field = tree.fields[m.level];
            track.row_labels.emplace(c, std::pair{labels[field][m.value], error_labels[field][m.value]});
          }
          tracks.push_back(std::move(track));
        } else if (axis.hierarchy && key >= 0) {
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
      if (auto it = calculated.find(measure.field); it != calculated.end()) {
        std::vector<SheetOperand> stack;
        for (const auto& arg : it->second.formula) {
          if (const auto* ref = std::get_if<SheetCommand::RangeArgument>(&arg)) {
            const auto& sum = field_sums.at(key).at(ref->cells.first.column);
            group.error = sum.error;
            stack.emplace_back(static_cast<double>(sum.value));
          } else if (const auto* n = std::get_if<double>(&arg)) stack.emplace_back(*n);
          else group.error = ApplySheetOperator(std::get<SheetCommand::Operator>(arg), stack);
          if (!group.error.empty()) break;
        }
        if (!group.error.empty()) continue;
        if (stack.size() != 1 || !std::holds_alternative<double>(stack.back())) return false;
        group.value = std::get<double>(stack.back());
        if (!std::isfinite(static_cast<double>(group.value))) group.error = "#NUM!";
      } else finish_value(group, group_function(key.first, measure));
    }
    const bool running_percent = measure.display == "percentOfRunningTotal";
    const bool running = measure.display == "runTotal" || running_percent;
    const bool percent = measure.display == "percent";
    const bool percent_diff = measure.display == "percentDiff";
    const bool rank = measure.display == "rankAscending" || measure.display == "rankDescending";
    if (measure.display == "percentOfParent") {
      if (measure.base_field < 0) return false;
      if (measure.base_field == cols.field) measure.display = "percentOfParentCol";
      else if (rows.hierarchy && measure.base_field == rows.field) measure.display = "percentOfRootRow";
      else if (measure.base_field == rows.field || (rows.hierarchy && measure.base_field == rows.hierarchy->inner_field))
        measure.display = "percentOfParentRow";
      else return false;
    }
    if (!running && !percent && !percent_diff && !rank && measure.display != "difference") continue;
    if (rows.multi_level && running) {
      const auto& tree = *rows.multi_level;
      const auto field = std::ranges::find(tree.fields, measure.base_field);
      if (field == tree.fields.end()) return false;
      const int level = field - tree.fields.begin();
      using Partition = std::array<int, MultiLevelRows::kMaxLevels + 1>;
      std::map<int, Partition> partitions;
      std::map<Partition, Summary> cumulative;
      auto& groups = summaries[i];
      std::set<int> visible_columns;
      for (size_t c = 0; c < cols.displayed.size(); ++c)
        if (cols.measures.empty() || cols.measures[c] == i) visible_columns.insert(cols.displayed[c]);
      for (int displayed : rows.displayed) {
        const int key = tree.MemberKey(displayed);
        if (key < 0 || tree.members[key].level < level || partitions.contains(key)) continue;
        int base = key;
        Partition partition;
        partition.fill(-1);
        while (tree.members[base].level > level) {
          const auto& child = tree.members[base];
          partition[child.level] = child.value;
          base = child.parent;
        }
        partition[0] = tree.members[base].parent;
        partitions.emplace(key, partition);
        for (int column : visible_columns) {
          partition.back() = column;
          auto& total = cumulative[partition];
          auto here = groups.find({key, column});
          if (here != groups.end()) {
            if (!here->second.error.empty()) total.error = here->second.error;
            else total.value += here->second.value;
            total.count = 1;
          }
          if (total.count) groups[{key, column}] = total;
        }
      }
      if (running_percent) for (auto& [group, value] : groups) {
        auto position = partitions.find(group.first);
        if (position == partitions.end()) {
          if (value.error.empty()) {
            if (value.value == 0) value.error = "#DIV/0!";
            else value.value = 1;
          }
          continue;
        }
        auto partition = position->second;
        partition.back() = group.second;
        auto total = cumulative.find(partition);
        if (total == cumulative.end()) continue;
        if (!total->second.error.empty()) value.error = total->second.error;
        else if (!total->second.value) value.error = "#DIV/0!";
        else value.value /= total->second.value;
      }
      measure.display = "normal";
      continue;
    }
    const bool inner = rows.hierarchy && measure.base_field == rows.hierarchy->inner_field;
    const bool by_row = measure.base_field == rows.field || inner;
    const Axis& axis = by_row ? rows : cols;
    if (measure.base_field < 0 || (axis.field != measure.base_field && !inner) ||
        (axis.hierarchy && !rank && !running_percent)) return false;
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
    if (!rank && !running && measure.base_item != previous && measure.base_item != next) {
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
      if (rank || running_percent) {
        std::map<int, std::vector<int>> partitions;
        std::set<int> seen;
        for (int member : members) {
          int partition = -1;
          if (axis.hierarchy) {
            const auto [parent, child] = axis.hierarchy->members[member];
            if (inner && child < 0) continue;
            if (child == RowHierarchy::kHeader) {
              auto subtotal = axis.hierarchy->keys.find({parent, RowHierarchy::kSubtotal});
              if (subtotal == axis.hierarchy->keys.end()) continue;
              member = subtotal->second;
            }
            partition = inner ? parent : child == RowHierarchy::kHeader ? RowHierarchy::kSubtotal : child;
          }
          if (seen.insert(member).second) partitions[partition].push_back(member);
        }
        for (const auto& [partition, tracks] : partitions) {
          std::vector<std::pair<long double, int>> items;
          Summary cumulative;
          for (int member : tracks) {
            auto here = raw.find(key(member));
            if (here != raw.end()) {
              const auto& summary = here->second;
              if (rank) {
                if (!summary.error.empty()) output.emplace(here->first, summary);
                else items.emplace_back(summary.value, member);
              } else {
                if (!summary.error.empty()) cumulative.error = summary.error;
                cumulative.value += summary.value;
                cumulative.count = 1;
              }
            }
            if (running_percent && cumulative.count) output.emplace(key(member), cumulative);
          }
          if (running_percent) {
            if (!cumulative.count) continue;
            auto divide = [&](Summary& value) {
              if (!cumulative.error.empty()) value.error = cumulative.error;
              else if (!cumulative.value) value.error = "#DIV/0!";
              else value.value /= cumulative.value;
            };
            for (int member : tracks) {
              auto it = output.find(key(member));
              if (it != output.end()) divide(it->second);
            }
            if (!axis.hierarchy || inner || partition == RowHierarchy::kSubtotal) {
              int total = -1;
              if (inner) {
                auto subtotal = axis.hierarchy->keys.find({partition, RowHierarchy::kSubtotal});
                if (subtotal == axis.hierarchy->keys.end()) continue;
                total = subtotal->second;
              }
              auto value = cumulative;
              divide(value);
              output.emplace(key(total), std::move(value));
            }
            continue;
          }
          std::sort(items.begin(), items.end(), [&](const auto& a, const auto& b) {
            return measure.display == "rankAscending" ? a.first < b.first : a.first > b.first;
          });
          size_t position = 0;
          for (size_t n = 0; n < items.size(); ++n) {
            if (!n || items[n].first != items[n-1].first) position = n + 1;
            auto& result = output[key(items[n].second)];
            result.count = 1;
            result.value = position;
          }
        }
        continue;
      }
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
      if (rows.multi_level && row_group != -1) {
        const auto& tree = *rows.multi_level;
        const int key = tree.MemberKey(row_group);
        const auto& m = tree.members[key];
        heading_only = row_group >= 0 && m.level + 1 < tree.Depth() && !tree.collapsed[m.level].contains(m.value) &&
                       (m.subtotal || !tree.default_subtotals[m.level]);
        row_group = key;
      }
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
          if (display == "percentOfParentCol") total = {row_group, -1};
          if (display == "percentOfParentRow" || display == "percentOfRootRow") {
            total = {-1, cols.displayed[c]};
            if (display == "percentOfParentRow" && rows.multi_level && row_group >= 0)
              total.first = rows.multi_level->members[row_group].parent;
            if (display == "percentOfParentRow" && rows.hierarchy && row_group >= 0) {
              const auto [parent, child] = rows.hierarchy->members[row_group];
              if (child >= 0) total.first = rows.hierarchy->Key(parent, RowHierarchy::kSubtotal);
            }
          }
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

// Row and column items describe positions in the displayed report. Their x
// values index pivotField/items, whose x in turn indexes the cache field.
void ReadPivotResults(Model& model, Node* table, WorksheetStyles::PivotTable& report) {
  Relationships relations;
  if (!model.package->ReadLinks(report.part, relations)) return;
  auto* rel = Related(relations, "pivotCacheDefinition");
  auto* columns = rel ? First(model.package->Part(rel->target), S, "cacheFields") : nullptr;
  auto* fields = table->First(S, "pivotFields");
  auto* data = table->First(S, "dataFields");
  auto* loc = table->First(S, "location");
  if (!columns || !fields) return;
  const auto sources = columns->All(S, "cacheField"), definitions = fields->All(S, "pivotField");
  auto read_fields = [&](const char* group, const char* element, const char* attr, std::string_view role) {
    auto* list = table->First(S, group);
    if (!list) return;
    for (auto* entry : list->All(S, element)) {
      const int index = Index(entry, attr);
      if (size_t(index) >= sources.size() || size_t(index) >= definitions.size()) continue;
      auto source = DecodeSheetString(sources[index]->Attr("name"));
      auto label = DecodeSheetString(entry->Attr(role == "filter" ? "cap" : "name"));
      if (label.empty()) label = DecodeSheetString(definitions[index]->Attr("name"));
      if (label.empty()) label = source;
      std::string aggregation;
      if (role == "value") {
        aggregation = entry->Attr("subtotal");
        if (aggregation.empty()) aggregation = "sum";
      }
      report.fields.push_back({index, std::string(role), std::move(aggregation), std::move(label), std::move(source)});
    }
  };
  read_fields("rowFields", "field", "x", "row");
  read_fields("colFields", "field", "x", "column");
  read_fields("dataFields", "dataField", "fld", "value");
  read_fields("pageFields", "pageField", "fld", "filter");
  if (!data || !loc) return;
  int row = Index(loc, "firstDataRow"), col = Index(loc, "firstDataCol");
  if (row < 0 || row >= report.result.Height() || col < 0 || col >= report.result.Width()) return;
  report.data_origin = {report.result.first.row + row, report.result.first.column + col};
  auto name = [](Node* node, std::string_view key) {
    return base::i18n::FoldCase(DecodeSheetString(Attr(node, key)));
  };
  std::map<int, std::set<int>> visible;
  for (size_t f = 0; f < std::min(sources.size(), definitions.size()); ++f) {
    for (auto* node : {sources[f], definitions[f]})
      if (auto label = name(node, "name"); !label.empty()) report.field_names.emplace(std::move(label), f);
    auto* items = definitions[f]->First(S, "items");
    if (!items) continue;
    auto* shared = First(sources[f]->First(S, "fieldGroup"), S, "groupItems");
    if (!shared) shared = sources[f]->First(S, "sharedItems");
    if (!shared) continue;
    std::vector<Node*> values;
    for (const auto& value : shared->children)
      if (Namespace(value->uri) == S && !value->Is(S, "extLst")) values.push_back(value.get());
    int position = 0;
    for (auto* item : items->All(S, "item")) {
      const int pos = position++, index = Index(item, "x");
      if (size_t(index) >= values.size() || item->Attr("h") == "1" || item->Attr("h") == "true") continue;
      visible[f].insert(pos);
      auto& names = report.member_names[f];
      names.emplace(name(values[index], "v"), pos);
      if (auto caption = name(item, "n"); !caption.empty()) names.emplace(std::move(caption), pos);
      if (auto scalar = CacheItem(values[index], model.doc->date1904)) {
        if (auto* number = std::get_if<double>(&*scalar)) names.emplace(base::NumberToString16(*number), pos);
        if (auto* flag = std::get_if<bool>(&*scalar)) names.emplace(*flag ? u"true" : u"false", pos);
      }
    }
  }
  int measure = 0;
  for (auto* field : data->All(S, "dataField")) {
    const int index = Index(field, "fld");
    if (size_t(index) < sources.size()) report.measures.emplace(name(sources[index], "name"), measure);
    if (auto label = name(field, "name"); !label.empty()) report.measures[std::move(label)] = measure;
    ++measure;
  }
  auto read_axis = [&](std::string_view declaration, std::string_view order, int limit, auto& axis) {
    auto* dims = table->First(S, declaration);
    if (!dims) { axis.lines.emplace_back(); return; }
    auto* list = table->First(S, order);
    if (!list) return;
    std::vector<int> slots, path;
    for (auto* field : dims->All(S, "field")) {
      int f = Index(field, "x");
      if (f != -2 && size_t(f) >= definitions.size()) return;
      slots.push_back(f);
      if (f >= 0) axis.fields.insert(f);
    }
    for (auto* line : list->All(S, "i")) {
      if (axis.lines.size() >= size_t(limit)) break;
      auto& entry = axis.lines.emplace_back();
      int repeat = Index(line, "r", 0);
      if (size_t(repeat) > path.size()) { axis.lines.clear(); return; }
      path.resize(repeat);
      for (auto* member : line->All(S, "x")) path.push_back(Index(member, "v", 0));
      const auto type = line->Attr("t");
      entry.visible = type != "blank";
      for (size_t i = 0; i < slots.size(); ++i) {
        int f = slots[i];
        if (f == -2) {
          entry.measure = Index(line, "i", i < path.size() ? path[i] : 0);
        } else if (type != "grand" && i < path.size()) {
          if (visible[f].contains(path[i])) entry.members.emplace(f, path[i]);
          else if (type.empty() || type == "data") entry.visible = false;
        }
      }
      if ((type.empty() || type == "data") && path.size() < slots.size()) entry.visible = false;
    }
  };
  read_axis("rowFields", "rowItems", report.result.Height() - row, report.row_axis);
  read_axis("colFields", "colItems", report.result.Width() - col, report.column_axis);
}

void ReadPageFilters(Model& model, Node* table, WorksheetStyles::PivotTable& report) {
  auto* pages = table->First(S, "pageFields");
  if (!pages) return;
  auto* loc = table->First(S, "location");
  int rows = Index(loc, "rowPageCount"), cols = Index(loc, "colPageCount");
  auto fields = pages->All(S, "pageField");
  const bool has_layout = rows > 0 && cols > 0 && int64_t(rows) * cols >= int64_t(fields.size()) &&
      rows + int64_t(1) < report.result.first.row && cols <= (16384 - report.result.first.column + 1) / 3 + 1;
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
    CellAddress address{};
    if (has_layout) {
      address = {report.result.first.row - rows - 1 + int(across ? n / cols : n % rows),
                 report.result.first.column + 1 + 3 * int(across ? n % cols : n / rows)};
    }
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
            label = OfficeDocument::FormatNumberCode(*number, custom == model.doc->number_formats.end() ? "d-mmm" : custom->second,
                                                    model.doc->date1904).value_or(label);
        }
      }
      page.items.push_back({pos, std::move(label), (selected < 0 || selected == pos) &&
                           item->Attr("h") != "1" && item->Attr("h") != "true"});
    }
    if (page.items.empty()) continue;
    if (has_layout && CellRange{address, address}.IsValid()) {
      report.page_fields.push_back(std::move(page));
    } else {
      auto& selected_labels = report.unplaced_filter_selections[f];
      for (auto& item : page.items)
        if (item.selected) selected_labels.push_back(std::move(item.label));
    }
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
    pivot.name = DecodeSheetString(table->Attr("name"));
    ReadPageFilters(*this, table, pivot);
    ReadPivotResults(*this, table, pivot);
    if (table->Attr("fieldPrintTitles") == "1" || table->Attr("fieldPrintTitles") == "true") {
      auto* location = table->First(S, "location");
      pivot.title_rows = std::clamp(Index(location, "firstDataRow"), 0, area->Height());
      pivot.title_columns = std::clamp(Index(location, "firstDataCol"), 0, area->Width());
    }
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
