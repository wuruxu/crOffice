#include "crOffice/engine/model.h"
#include "crOffice/engine/chart_xml.h"

#include "base/base64.h"
#include "base/command_line.h"
#include "base/containers/adapters.h"

#include <algorithm>
#include <array>
#include <cmath>
#include "base/strings/stringprintf.h"

#include "ui/gfx/color_utils.h"
#include "ui/gfx/font_list.h"

#include "base/i18n/case_conversion.h"
#include "base/i18n/string_compare.h"
#include "third_party/icu/source/i18n/unicode/coll.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/string_split.h"
#include "base/strings/utf_string_conversions.h"

namespace croffice::ooxml {
bool ResolveSheetQualifier(std::string_view& ref, const OfficeDocument& doc, size_t& sheet) {
  ref = base::TrimWhitespaceASCII(ref, base::TRIM_ALL);
  if (ref.starts_with('=')) ref.remove_prefix(1);
  if (auto bang = ref.rfind('!'); bang != ref.npos) {
    std::string name(ref.substr(0, bang));
    if (name.size() >= 2 && name.front() == '\'' && name.back() == '\'') {
      name = name.substr(1, name.size() - 2);
      base::ReplaceSubstringsAfterOffset(&name, 0, "''", "'");
    }
    auto found = doc.sheet_by_name.find(base::i18n::FoldCase(DecodeSheetString(name)));
    if (found == doc.sheet_by_name.end()) return false;
    sheet = found->second;
    ref.remove_prefix(bang + 1);
  }
  return true;
}

namespace {
std::optional<CellValidation::ListSource> ReferenceRange(std::string_view ref, size_t sheet) {
  auto colon = ref.find(':');
  auto first = CellBoundReference::Parse(ref.substr(0, colon));
  auto last = colon == ref.npos ? first : CellBoundReference::Parse(ref.substr(colon + 1));
  if (!first || !last) return {};
  return CellValidation::ListSource{sheet, *first, *last};
}

std::vector<Node*> RichLeaves(Node* rich) {
  std::vector<Node*> leaves;
  if (rich) {
    for (const auto& child : rich->children) {
      if (child->Is(S, "t")) leaves.push_back(child.get());
      if (child->Is(S, "r")) {
        auto* t = child->First(S, "t");
        if (t) leaves.push_back(t);
      }
    }
  }
  return leaves;
}

// ST_Xstring escapes a UTF-16 code unit; an escaped underscore quotes a
// literal sequence such as "_x000D_".
bool EscapeAt(std::u16string_view text, size_t i, uint32_t& code) {
  if (i + 7 > text.size() || text[i] != '_' || text[i + 1] != 'x' || text[i + 6] != '_') return false;
  code = 0;
  for (size_t j = i + 2; j < i + 6; ++j) {
    char16_t c = text[j];
    if (c >= '0' && c <= '9') code = code * 16 + c - '0';
    else if (c >= 'a' && c <= 'f') code = code * 16 + c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') code = code * 16 + c - 'A' + 10;
    else return false;
  }
  return true;
}
}  // namespace

std::u16string DecodeSheetString(std::string_view value) {
  auto text = base::UTF8ToUTF16(value);
  if (text.find(u"_x") == text.npos) return text;
  std::u16string result;
  result.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    uint32_t code;
    if (EscapeAt(text, i, code)) { result += static_cast<char16_t>(code); i += 6; }
    else result += text[i];
  }
  return result;
}
std::string EncodeSheetString(std::u16string_view text) {
  std::u16string result;
  for (size_t i = 0; i < text.size(); ++i) {
    uint32_t unused;
    if (EscapeAt(text, i, unused)) result += u"_x005F_";
    else if ((text[i] < 32 && text[i] != '\t' && text[i] != '\n') ||
             text[i] == 0xfffe || text[i] == 0xffff) {
      constexpr std::u16string_view hex = u"0123456789ABCDEF";
      result += u"_x";
      for (int shift : {12, 8, 4, 0}) result += hex[(text[i] >> shift) & 15];
      result += u'_';
    }
    else result += text[i];
  }
  return base::UTF16ToUTF8(result);
}

namespace {
bool Address(std::string_view ref, int& row, int& col) {
  auto address = CellAddress::Parse(ref, /*allow_lowercase=*/false);
  if (!address) return false;
  row = address->row;
  col = address->column;
  return true;
}
// Array formulas and data tables may put the formula only in the anchor
// cell. Protect existing cached result cells throughout their declared range.
struct FormulaEdge {
  int row;
  int first_column;
  int last_column;
  int delta;
};

void ProtectRanges(std::vector<FormulaEdge>& edges, std::vector<Block>& blocks, size_t start, bool merged) {
  if (edges.empty()) return;
  std::ranges::sort(edges, {}, &FormulaEdge::row);
  // A range update and a point query each cost at most 15 steps (XFD).
  std::vector<int> counts(16386);
  auto add = [&](int column, int delta) {
    for (int i = column + 1; i < static_cast<int>(counts.size()); i += i & -i) counts[i] += delta;
  };
  auto edge = edges.begin();
  for (size_t i = start; i < blocks.size(); ++i) {
    auto& block = blocks[i];
    while (edge != edges.end() && edge->row <= block.row) {
      add(edge->first_column, edge->delta);
      add(edge->last_column + 1, -edge->delta);
      ++edge;
    }
    int active = 0;
    for (int j = block.column + 1; j > 0; j -= j & -j) active += counts[j];
    if (active) {
      block.editable = false;
      if (merged) block.merge_covered = true;
      else {
        block.error_cache |= block.sheet_value == SheetValue::kError;
        block.date_cache |= block.sheet_value == SheetValue::kDate;
        block.sheet_value = SheetValue::kFormula;
      }
    }
  }
}

bool SheetFlag(Node* node, std::string_view name, bool fallback = false) {
  const auto value = Attr(node, name);
  return value.empty() ? fallback : value == "1" || value == "true";
}

struct RowBorderPadding {
  bool top = false, bottom = false;
  double Points() const { return .75 * (int(top) + int(bottom)); }
  bool operator==(const RowBorderPadding&) const = default;
};

RowBorderPadding DefaultPadding(Node* defaults) {
  return {SheetFlag(defaults, "thickTop"), SheetFlag(defaults, "thickBottom")};
}

RowBorderPadding SavedPadding(Node* row, RowBorderPadding defaults) {
  return {SheetFlag(row, "thickTop", defaults.top), SheetFlag(row, "thickBot", defaults.bottom)};
}

template <typename Lookup>
void IncludeCellBorders(int row, const CellEdges& borders, Lookup&& padding) {
  if (borders[2].eighth_points >= 12) padding(row).top = true;
  if (borders[3].eighth_points >= 12) padding(row).bottom = true;
  if (borders[2].eighth_points >= 18 && row > 1) padding(row - 1).bottom = true;
  if (borders[3].eighth_points >= 18 && row < SheetRowGeometry::kLastRow) padding(row + 1).top = true;
}

std::vector<WorksheetStyles::SortKey> ReadSortKeys(Node* state) {
  std::vector<WorksheetStyles::SortKey> result;
  if (!state) return result;
  const bool by_row = SheetFlag(state, "columnSort");
  int priority = 0;
  for (auto* key : state->All(S, "sortCondition")) {
    ++priority;
    auto range = CellRange::Parse(key->Attr("ref"));
    if (!range) return {};
    auto& sort = result.emplace_back(WorksheetStyles::SortKey{
        by_row ? range->first.row : range->first.column, priority, SheetFlag(key, "descending")});
    sort.by = key->Attr("sortBy");
    sort.custom_list = DecodeSheetString(key->Attr("customList"));
    sort.icon_set = key->Attr("iconSet");
    if (!base::StringToInt(key->Attr("dxfId"), &sort.format)) sort.format = -1;
    if (!base::StringToInt(key->Attr("iconId"), &sort.icon)) sort.icon = -1;
  }
  return result;
}

std::optional<CellIcon::Family> IconFamily(std::string_view name) {
  if (name.empty() || name == "3TrafficLights1") return CellIcon::kLights;
  if (name == "3Arrows") return CellIcon::kArrows;
  if (name == "4Arrows") return CellIcon::kFourArrows;
  if (name == "5Arrows") return CellIcon::kFiveArrows;
  if (name == "4TrafficLights") return CellIcon::kFourLights;
  if (name == "5Quarters") return CellIcon::kQuarters;
  if (name == "3Symbols2") return CellIcon::kSymbols;
  if (name == "3ArrowsGray") return CellIcon::kGrayArrows;
  if (name == "4ArrowsGray") return CellIcon::kFourGrayArrows;
  if (name == "5ArrowsGray") return CellIcon::kFiveGrayArrows;
  if (name == "3Flags") return CellIcon::kFlags;
  if (name == "3TrafficLights2") return CellIcon::kFramedLights;
  if (name == "3Signs") return CellIcon::kSigns;
  if (name == "3Symbols") return CellIcon::kCircledSymbols;
  if (name == "4RedToBlack") return CellIcon::kRedToBlack;
  if (name == "4Rating") return CellIcon::kFourRating;
  if (name == "5Rating") return CellIcon::kFiveRating;
  if (name == "3Stars") return CellIcon::kStars;
  if (name == "3Triangles") return CellIcon::kTriangles;
  if (name == "5Boxes") return CellIcon::kBoxes;
  if (name == "NoIcons") return CellIcon::kNoIcons;
  return {};
}

size_t IconLevels(CellIcon::Family family) {
  if (family == CellIcon::kNoIcons) return 1;
  if (family == CellIcon::kFourArrows || family == CellIcon::kFourGrayArrows || family == CellIcon::kFourLights ||
      family == CellIcon::kRedToBlack || family == CellIcon::kFourRating) return 4;
  return family == CellIcon::kFiveArrows || family == CellIcon::kFiveGrayArrows || family == CellIcon::kQuarters ||
         family == CellIcon::kFiveRating || family == CellIcon::kBoxes ? 5 : 3;
}

bool AddFilterComparison(AutoFilterColumn& rule, std::string_view op, const std::u16string& value) {
  static constexpr std::pair<std::string_view, std::u16string_view> operators[] = {
      {"", u"="}, {"equal", u"="}, {"notEqual", u"<>"}, {"greaterThan", u">"},
      {"greaterThanOrEqual", u">="}, {"lessThan", u"<"}, {"lessThanOrEqual", u"<="}};
  const auto it = std::ranges::find(operators, op, [](const auto& item) { return item.first; });
  if (it == std::end(operators)) return false;
  rule.comparisons.push_back(std::u16string(it->second) + value);
  return true;
}

void ReadFilterVisibility(OfficeDocument& doc, size_t sheet, Node* filter, const std::string& part) {
  if (!filter) return;
  auto range = CellRange::Parse(filter->Attr("ref"));
  if (!range) return;
  if (filter->parent && filter->parent->Is(S, "table") && filter->parent->Attr("totalsRowCount") == "1") {
    if (auto table = CellRange::Parse(filter->parent->Attr("ref")); table && range->last.row == table->last.row)
      --range->last.row;
    if (!range->IsValid()) return;
  }
  auto& saved = doc.worksheet_styles[sheet].filters.emplace_back(WorksheetStyles::Filter{*range, part});
  saved.worksheet_filter = filter->parent && filter->parent->Is(S, "worksheet");
  auto* state = First(filter, S, "sortState");
  if (!state && filter->parent) state = filter->parent->First(S, "sortState");
  if (state && !SheetFlag(state, "columnSort")) {
    saved.sort_keys = ReadSortKeys(state);
    saved.sort_range = CellRange::Parse(state->Attr("ref"));
    saved.sort_method = state->Attr("sortMethod");
    saved.case_sensitive = SheetFlag(state, "caseSensitive");
  }
  else if (filter->parent && filter->parent->Is(S, "table")) {
    auto keys = ReadSortKeys(state);
    auto& rows = doc.worksheet_styles[sheet].sorted_rows;
    rows.insert(rows.end(), keys.begin(), keys.end());
  }
  for (auto* column : filter->All(S, "filterColumn")) {
    int offset;
    if (!base::StringToInt(column->Attr("colId"), &offset) || offset < 0 ||
        offset > range->last.column - range->first.column) continue;
    AutoFilterColumn rule{range->first.column + offset};
    if (!SheetFlag(column, "showButton", true) || SheetFlag(column, "hiddenButton"))
      saved.hidden_buttons.insert(rule.column);
    if (auto* list = column->First(S, "filters")) {
      rule.blanks = SheetFlag(list, "blank");
      for (auto* item : list->All(S, "filter"))
        rule.values.insert(base::i18n::FoldCase(DecodeSheetString(item->Attr("val"))));
      rule.kind = AutoFilterColumn::kValues;
      for (auto* item : list->All(S, "dateGroupItem")) {
        const auto unit = item->Attr("dateTimeGrouping");
        constexpr std::array<std::string_view, 6> names{"year", "month", "day", "hour", "minute", "second"};
        constexpr std::array limits{9999, 12, 31, 23, 59, 59};
        auto precision = std::ranges::find(names, unit);
        const auto calendar = list->Attr("calendarType");
        bool valid = precision != names.end() &&
            (calendar.empty() || calendar == "none" || calendar == "gregorian");
        std::array<int, 6> date;
        date.fill(-1);
        for (size_t i = 0; valid && i <= static_cast<size_t>(precision - names.begin()); ++i) {
          valid = base::StringToInt(item->Attr(names[i]), &date[i]) &&
                  date[i] >= (i < 3 ? 1 : 0) && date[i] <= limits[i];
        }
        if (!valid) {
          rule.kind = AutoFilterColumn::kUnknown;
          break;
        }
        rule.dates.insert(date);
      }
    } else if (auto* custom = column->First(S, "customFilters")) {
      rule.match_all = SheetFlag(custom, "and");
      auto terms = custom->All(S, "customFilter");
      for (auto* item : terms) {
        if (!AddFilterComparison(rule, item->Attr("operator"), DecodeSheetString(item->Attr("val")))) break;
      }
      if (!terms.empty() && rule.comparisons.size() == terms.size()) rule.kind = AutoFilterColumn::kCustom;
    } else if (auto* color = column->First(S, "colorFilter")) {
      size_t id;
      if (base::StringToSizeT(color->Attr("dxfId"), &id) && id < doc.differential_styles.size()) {
        rule.fill_color = SheetFlag(color, "cellColor", true);
        const auto& style = doc.differential_styles[id];
        rule.color = rule.fill_color ? style.fill : style.foreground;
        rule.kind = AutoFilterColumn::kColor;
      }
    } else if (auto* icon = column->First(S, "iconFilter")) {
      rule.icon_family = IconFamily(icon->Attr("iconSet"));
      const auto id = icon->Attr("iconId");
      if (id.empty() || (rule.icon_family && base::StringToInt(id, &rule.icon_id) &&
          rule.icon_id >= 0 && static_cast<size_t>(rule.icon_id) < IconLevels(*rule.icon_family))) rule.kind = AutoFilterColumn::kIcon;
    } else if (auto* dynamic = column->First(S, "dynamicFilter")) {
      const auto type = dynamic->Attr("type");
      auto bound = [&](const char* numeric, const char* iso) {
        auto value = ParseSheetNumber(dynamic->Attr(numeric));
        return value ? value : ExcelDateSerial(dynamic->Attr(iso), doc.date1904);
      };
      rule.dynamic_type = type;
      if (type.starts_with("M") || type.starts_with("Q")) {
        const bool quarter = type.front() == 'Q';
        int index;
        if (base::StringToInt(std::string_view(type).substr(1), &index) &&
            index >= 1 && index <= (quarter ? 4 : 12) && type.substr(1) == base::NumberToString(index)) {
          rule.kind = AutoFilterColumn::kCalendarMonths;
          rule.has_bounds = true;
          rule.calendar_months = quarter ? 7u << (3 * (index - 1)) : 1u << (index - 1);
        }
      } else {
        auto low = bound("val", "valIso");
        rule.has_bounds = low.has_value();
        rule.threshold = low.value_or(0);
        if (type == "aboveAverage") rule.kind = AutoFilterColumn::kAboveAverage;
        else if (type == "belowAverage") rule.kind = AutoFilterColumn::kBelowAverage;
        else {
          constexpr std::array<std::string_view, 16> intervals{"today", "yesterday", "tomorrow",
              "thisWeek", "lastWeek", "nextWeek", "thisMonth", "lastMonth", "nextMonth", "thisQuarter",
              "lastQuarter", "nextQuarter", "thisYear", "lastYear", "nextYear", "yearToDate"};
          auto high = bound("maxVal", "maxValIso");
          if (std::ranges::contains(intervals, type)) {
            rule.has_bounds = low && high && *high > *low;
            rule.kind = AutoFilterColumn::kDynamicInterval;
            rule.upper_bound = high.value_or(0);
          }
        }
      }
    } else if (auto* top = column->First(S, "top10")) {
      rule.top = SheetFlag(top, "top", true);
      rule.percent = SheetFlag(top, "percent");
      auto rank = ParseSheetNumber(top->Attr("val"));
      if (rank && *rank >= 1 && *rank <= 500) {
        rule.kind = AutoFilterColumn::kRank;
        rule.rank = *rank;
        rule.rank_cutoff = ParseSheetNumber(top->Attr("filterVal")).value_or(0.);
      }
    } else if (std::ranges::none_of(column->children, [](const auto& item) {
                 return !item->name.empty() && item->name.front() != '#' && !item->Is(S, "extLst");
               })) continue;
    saved.criteria.emplace(rule.column, std::move(rule));
  }
}

constexpr char kManualRowsExtension[] = "{AF277969-932F-47B2-BCCB-17D2E6217F9F}";
constexpr char kFilterNamespace[] = "urn:croffice:worksheet:filters";

Node* ManualRowExtension(Node* worksheet) {
  auto* list = First(worksheet, S, "extLst");
  if (list) for (auto* ext : list->All(S, "ext"))
    if (ext->Attr("uri") == kManualRowsExtension) return ext;
  return nullptr;
}

void ReadManualRows(Node* worksheet, base::span<const int> hidden, WorksheetStyles& styles) {
  auto* ext = ManualRowExtension(worksheet);
  if (!ext) return;
  for (const auto& node : ext->children) {
    if (node->uri != kFilterNamespace || node->Local() != "manualRows") continue;
    const auto refs = node->Attr("rows");
    for (auto ref : base::SplitStringPiece(refs, " ", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
      auto dash = ref.find('-');
      int first, last;
      if (!base::StringToInt(ref.substr(0, dash), &first)) continue;
      last = first;
      if (dash != ref.npos && !base::StringToInt(ref.substr(dash + 1), &last)) continue;
      if (first < 1 || last < first || last > SheetRowGeometry::kLastRow) continue;
      styles.manual_filter_rows.insert(std::ranges::lower_bound(hidden, first), std::ranges::upper_bound(hidden, last));
    }
  }
}

void WriteManualRows(Node* worksheet, const std::set<int>& manual) {
  auto* ext = ManualRowExtension(worksheet);
  if (manual.empty()) {
    if (ext) {
      auto* list = ext->parent.get();
      list->Take(ext);
      if (list->children.empty()) worksheet->Take(list);
    }
    return;
  }
  if (!ext) {
    auto* list = worksheet->First(S, "extLst");
    if (!list) list = worksheet->Add("extLst");
    ext = list->Add("ext");
    ext->SetAttr("uri", kManualRowsExtension);
  }
  Node* saved = nullptr;
  for (const auto& child : ext->children)
    if (child->uri == kFilterNamespace && child->Local() == "manualRows") saved = child.get();
  if (!saved) {
    saved = ext->Add("manualRows");
    saved->name = "cr:manualRows";
    saved->uri = kFilterNamespace;
    saved->SetAttr("xmlns:cr", kFilterNamespace, "http://www.w3.org/2000/xmlns/");
  }
  std::string rows;
  for (auto it = manual.begin(); it != manual.end();) {
    int first = *it++, last = first;
    while (it != manual.end() && *it == last + 1) last = *it++;
    if (!rows.empty()) rows += ' ';
    rows += base::NumberToString(first);
    if (last != first) rows += "-" + base::NumberToString(last);
  }
  saved->SetAttr("rows", std::move(rows));
}

struct SheetColors;
void ReadSheetRun(Node* t, Run& run, const SheetColors& rgb);

std::optional<double> SheetDescent(Node* node) {
  auto value = ParseSheetNumber(Attr(node, "dyDescent", Ns::kSheetAc));
  return value && *value >= 0 ? std::optional(std::min(*value, 546.)) : std::nullopt;
}

bool CustomRowHeight(Node* row) {
  return SheetFlag(row, "customHeight") || SheetDescent(row).has_value();
}

Node* SheetViewForWindow(Node* views, size_t window, bool create = false) {
  Node* found = nullptr;
  if (!views) return nullptr;
  for (auto* view : views->All(S, "sheetView")) {
    size_t id = 0;
    auto raw = view->Attr("workbookViewId");
    if ((raw.empty() || base::StringToSizeT(raw, &id)) && id == window) found = view;
  }
  if (!found && create) {
    found = views->Add("sheetView", views->First(S, "extLst"));
    found->SetAttr("workbookViewId", base::NumberToString(window));
  }
  return found;
}

void ReadSheetThreads(Package& package, const Relationships& sheet_links, const Relationships& workbook_links,
                      WorksheetStyles& styles) {
  constexpr std::string_view ns = "http://schemas.microsoft.com/office/spreadsheetml/2018/threadedcomments";
  constexpr std::string_view threads = "http://schemas.microsoft.com/office/2017/10/relationships/threadedComment";
  constexpr std::string_view person = "http://schemas.microsoft.com/office/2017/10/relationships/person";
  struct Person { std::u16string name, account; };
  std::map<std::string, Person> people;
  if (!std::ranges::any_of(sheet_links, [&](const auto& entry) { return !entry.second.external && entry.second.type == threads; })) return;
  for (const auto& [rid, rel] : workbook_links) {
    if (rel.external || rel.type != person) continue;
    auto* root = package.Part(rel.target);
    if (root && root->uri == ns) for (const auto& p : root->children)
      if (p->uri == ns && p->Local() == "person")
        people.emplace(base::ToLowerASCII(p->Attr("id")), Person{base::UTF8ToUTF16(p->Attr("displayName")), base::UTF8ToUTF16(p->Attr("userId"))});
  }
  struct Entry { std::optional<CellAddress> cell; std::string id, date; WordComment comment; };
  std::vector<Entry> entries;
  std::map<CellAddress, std::vector<size_t>> roots;
  std::map<std::string, std::vector<size_t>> children;
  std::set<std::string> seen;
  for (const auto& [rid, rel] : sheet_links) {
    if (rel.external || rel.type != threads) continue;
    auto* root = package.Part(rel.target);
    if (!root || root->uri != ns) continue;
    for (const auto& node : root->children) {
      if (node->uri != ns || node->Local() != "threadedComment") continue;
      auto cell = CellAddress::Parse(node->Attr("ref"));
      auto id = base::ToLowerASCII(node->Attr("id"));
      auto parent = base::ToLowerASCII(node->Attr("parentId"));
      if ((!cell && (parent.empty() || !node->Attr("ref").empty())) || id.empty() || !seen.insert(id).second) continue;
      auto date = node->Attr("dT");
      if (date.ends_with('Z')) date.pop_back();
      else if (date.ends_with("+00:00") || date.ends_with("-00:00")) date.resize(date.size() - 6);
      if (date.find('.') != date.npos) {
        while (date.ends_with('0')) date.pop_back();
        if (date.ends_with('.')) date.pop_back();
      }
      Entry entry{cell, id, std::move(date), {}};
      auto author = people.find(base::ToLowerASCII(node->Attr("personId")));
      if (author != people.end()) entry.comment.author = author->second.name;
      for (const auto& t : node->children)
        if (t->uri == ns && t->Local() == "text") entry.comment.text = DecodeSheetString(t->Value());
      for (const auto& list : node->children) if (list->uri == ns && list->Local() == "mentions") {
        for (const auto& mention : list->children) {
          if (mention->uri != ns || mention->Local() != "mention") continue;
          auto person_id = base::ToLowerASCII(mention->Attr("mentionpersonId"));
          auto found = people.find(person_id);
          const auto& text = entry.comment.text;
          size_t start, length;
          if (found == people.end() || !base::StringToSizeT(mention->Attr("startIndex"), &start) ||
              !base::StringToSizeT(mention->Attr("length"), &length) || start >= text.size() || !length ||
              length > text.size() - start || (text[start] >= 0xdc00 && text[start] <= 0xdfff) ||
              (start + length < text.size() && text[start+length] >= 0xdc00 && text[start+length] <= 0xdfff)) continue;
          auto identity = found->second.name;
          if (!identity.empty()) identity += u" · ";
          identity += found->second.account.empty() ? base::UTF8ToUTF16(person_id) : found->second.account;
          entry.comment.mentions.push_back({start, length, mention->Attr("mentionId"), person_id, std::move(identity)});
        }
      }
      std::ranges::stable_sort(entry.comment.mentions, {}, &WordComment::Mention::start);
      entry.comment.resolved = SheetFlag(node.get(), "done");
      if (parent.empty()) roots[*cell].push_back(entries.size());
      else children[parent].push_back(entries.size());
      entries.push_back(std::move(entry));
    }
  }
  auto earlier = [&](size_t a, size_t b) { return entries[a].date < entries[b].date; };
  for (auto& [parent, replies] : children) std::stable_sort(replies.begin(), replies.end(), earlier);
  for (auto& [cell, comments] : roots) {
    std::stable_sort(comments.begin(), comments.end(), earlier);
    auto thread = std::make_shared<WordCommentThread>();
    std::vector<std::pair<size_t, size_t>> pending;
    for (auto i : base::Reversed(comments)) pending.emplace_back(i, 0);
    while (!pending.empty()) {
      auto [i, depth] = pending.back();
      pending.pop_back();
      if (entries[i].cell && *entries[i].cell != cell) continue;
      entries[i].comment.depth = depth;
      thread->push_back(std::move(entries[i].comment));
      auto replies = children.find(entries[i].id);
      if (replies != children.end()) for (auto reply : base::Reversed(replies->second)) pending.emplace_back(reply, depth + 1);
    }
    auto& note = styles.notes[cell];
    note = {};
    note.comment = thread->front();
    note.thread = std::move(thread);
  }
}

void ReadSheetNotes(Package& package, const Relationships& links, Node* worksheet, WorksheetStyles& styles, const SheetColors& rgb) {
  auto* link = Related(links, "comments");
  if (!link) return;
  auto* root = package.Part(link->target);
  auto* list = First(root, S, "commentList");
  if (!list) return;
  std::vector<std::u16string> authors;
  if (auto* names = First(root, S, "authors"))
    for (auto* author : names->All(S, "author")) authors.push_back(DecodeSheetString(author->Value()));
  for (auto* item : list->All(S, "comment")) {
    auto addr = CellAddress::Parse(item->Attr("ref"));
    auto* rich = item->First(S, "text");
    if (!addr || !rich) continue;
    auto& note = styles.notes[*addr].comment;
    size_t id;
    if (base::StringToSizeT(item->Attr("authorId"), &id) && id < authors.size()) note.author = authors[id];
    for (auto* t : RichLeaves(rich)) {
      auto& run = styles.notes[*addr].runs.emplace_back();
      ReadSheetRun(t, run, rgb);
      note.text += run.text;
    }
  }
  auto* drawing = First(worksheet, S, "legacyDrawing");
  if (!drawing) return;
  auto vml = links.find(drawing->Attr("id", Ns::kOfficeRel));
  if (vml == links.end() || !vml->second.Is("vmlDrawing")) return;
  auto* shapes = package.Part(vml->second.target);
  if (!shapes) return;
  for (const auto& shape : shapes->children) {
    if (shape->uri != "urn:schemas-microsoft-com:vml" || shape->Local() != "shape") continue;
    for (const auto& data : shape->children) {
      if (data->uri != "urn:schemas-microsoft-com:office:excel" || data->Local() != "ClientData" ||
          data->Attr("ObjectType") != "Note") continue;
      int row = -1, col = -1;
      std::string horizontal, vertical;
      bool shown = false;
      const auto style = shape->Attr("style");
      for (auto item : base::SplitStringPiece(style, ";", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
        auto parts = base::SplitStringPiece(item, ":", base::TRIM_WHITESPACE, base::SPLIT_WANT_ALL);
        if (parts.size() == 2 && base::EqualsCaseInsensitiveASCII(parts[0], "visibility"))
          shown = base::EqualsCaseInsensitiveASCII(parts[1], "visible");
      }
      std::optional<std::array<int, 8>> anchor;
      for (const auto& node : data->children) {
        if (node->uri != data->uri) continue;
        auto value = node->Value();
        if (node->Local() == "Row") base::StringToInt(value, &row);
        if (node->Local() == "Column") base::StringToInt(value, &col);
        if (node->Local() == "TextHAlign") horizontal = base::ToLowerASCII(value);
        if (node->Local() == "TextVAlign") vertical = base::ToLowerASCII(value);
        if (node->Local() == "Visible") shown = value.empty() || value == "1" || base::EqualsCaseInsensitiveASCII(value, "true");
        if (node->Local() == "Anchor") {
          auto fields = base::SplitStringPiece(value, ",", base::TRIM_WHITESPACE, base::SPLIT_WANT_ALL);
          std::array<int, 8> coords;
          bool valid = fields.size() == coords.size();
          for (size_t i = 0; valid && i < coords.size(); ++i)
            valid = base::StringToInt(fields[i], &coords[i]) && coords[i] >= 0 &&
                coords[i] <= (i % 4 == 0 ? 16383 : i % 4 == 2 ? 1048575 : 32767);
          if (valid) anchor = coords;
        }
      }
      if (row < 0 || row >= 1048576) continue;
      if (auto it = styles.notes.find({row + 1, col}); it != styles.notes.end()) {
        it->second.visible = shown;
        it->second.anchor = anchor;
        it->second.horizontal_alignment = std::move(horizontal);
        it->second.vertical_alignment = std::move(vertical);
      }
    }
  }
}

struct SheetColors {
  raw_ptr<Node> scheme = nullptr;
  raw_ptr<Node> fonts = nullptr;
  std::vector<Node*> palette;
  explicit SheetColors(Model& model) {
    auto* link = Related(model.links, "styles");
    auto* styles = link ? model.package->Part(link->target) : nullptr;
    if (auto* theme = Related(model.links, "theme")) {
      auto* elements = First(model.package->Part(theme->target), A, "themeElements");
      scheme = First(elements, A, "clrScheme");
      fonts = First(elements, A, "fontScheme");
      model.doc->header_body_font = Attr(First(First(fonts, A, "minorFont"), A, "latin"), "typeface");
      model.doc->header_heading_font = Attr(First(First(fonts, A, "majorFont"), A, "latin"), "typeface");
    }
    auto* indexed = First(First(styles, S, "colors"), S, "indexedColors");
    palette = indexed ? indexed->All(S, "rgbColor") : std::vector<Node*>();
  }
  static std::optional<uint32_t> Tinted(std::string_view value, double tint) {
    uint32_t color;
    if ((value.size() != 8 && value.size() != 6) || !base::HexStringToUInt(value, &color)) return {};
    if (tint >= -1 && tint <= 1 && tint != 0) {
      color_utils::HSL hsl;
      color_utils::SkColorToHSL(SK_ColorBLACK | color, &hsl);
      hsl.l = tint < 0 ? hsl.l * (1 + tint) : hsl.l * (1 - tint) + tint;
      color = color_utils::HSLToSkColor(hsl, 255);
    }
    return color & 0xffffff;
  }
  std::optional<uint32_t> Theme(size_t index, double tint = 0) const {
    constexpr std::array slots{"lt1", "dk1", "lt2", "dk2", "accent1", "accent2", "accent3",
                               "accent4", "accent5", "accent6", "hlink", "folHlink"};
    constexpr std::array defaults{"FFFFFF", "000000", "EEECE1", "1F497D", "4F81BD", "C0504D",
                                  "9BBB59", "8064A2", "4BACC6", "F79646", "0000FF", "800080"};
    if (index >= slots.size()) return {};
    auto* color = First(scheme, A, slots[index]);
    auto value = Attr(First(color, A, "srgbClr"), "val");
    if (value.empty()) value = Attr(First(color, A, "sysClr"), "lastClr");
    return Tinted(value.empty() ? std::string_view(defaults[index]) : std::string_view(value), tint);
  }
  static std::optional<SheetThemeColor> Reference(Node* node) {
    int slot;
    if (!node || !base::StringToInt(node->Attr("theme"), &slot) || slot < 0 || slot >= 12) return {};
    return SheetThemeColor{slot, ParseSheetNumber(node->Attr("tint")).value_or(0)};
  }
  void PopulatePalette(SheetThemePalette& colors) const {
    for (int slot = 0; slot < 10; ++slot) {
      const auto base = Theme(slot);
      const std::array<double, 6> tints = base == 0xffffff ? std::array{0., -.05, -.15, -.25, -.35, -.5} :
          base == 0 ? std::array{0., .5, .35, .25, .15, .05} : std::array{0., .8, .6, .4, -.25, -.5};
      for (size_t row = 0; row < tints.size(); ++row)
        colors[row][slot] = {Theme(slot, tints[row]), SheetThemeColor{slot, tints[row]}};
    }
  }
  std::optional<uint32_t> Indexed(size_t index, double tint = 0) const {
    constexpr std::array defaults{
        "000000", "FFFFFF", "FF0000", "00FF00", "0000FF", "FFFF00", "FF00FF", "00FFFF",
        "000000", "FFFFFF", "FF0000", "00FF00", "0000FF", "FFFF00", "FF00FF", "00FFFF",
        "800000", "008000", "000080", "808000", "800080", "008080", "C0C0C0", "808080",
        "9999FF", "993366", "FFFFCC", "CCFFFF", "660066", "FF8080", "0066CC", "CCCCFF",
        "000080", "FF00FF", "FFFF00", "00FFFF", "800080", "800000", "008080", "0000FF",
        "00CCFF", "CCFFFF", "CCFFCC", "FFFF99", "99CCFF", "FF99CC", "CC99FF", "FFCC99",
        "3366FF", "33CCCC", "99CC00", "FFCC00", "FF9900", "FF6600", "666699", "969696",
        "003366", "339966", "003300", "333300", "993300", "993366", "333399", "333333"};
    if (index < palette.size()) return Tinted(palette[index]->Attr("rgb"), tint);
    if (palette.empty() && index < defaults.size()) return Tinted(defaults[index], tint);
    return {};
  }
  std::optional<uint32_t> operator()(Node* n) const {
    if (!n) return {};
    const double tint = ParseSheetNumber(n->Attr("tint")).value_or(0);
    size_t index;
    if (base::StringToSizeT(n->Attr("theme"), &index)) return Theme(index, tint);
    if (base::StringToSizeT(n->Attr("indexed"), &index)) return Indexed(index, tint);
    return Tinted(n->Attr("rgb"), tint);
  }
};

SheetUnderline ReadUnderline(Node* element) {
  const auto value = element->Attr("val");
  if (value == "none") return SheetUnderline::kNone;
  if (value == "double") return SheetUnderline::kDouble;
  if (value == "singleAccounting") return SheetUnderline::kSingleAccounting;
  if (value == "doubleAccounting") return SheetUnderline::kDoubleAccounting;
  return SheetUnderline::kSingle;
}

void ReadSheetRun(Node* t, Run& run, const SheetColors& rgb) {
  run.text = DecodeSheetString(t->Value());
  auto* props = First(t->parent, S, "rPr");
  if (!props) return;
  if (auto* b = props->First(S, "b")) run.sheet_bold = SheetFlag(b, "val", true);
  if (auto* i = props->First(S, "i")) run.sheet_italic = SheetFlag(i, "val", true);
  if (auto* u = props->First(S, "u")) run.sheet_underline = ReadUnderline(u);
  if (auto* strike = props->First(S, "strike")) run.sheet_strike = SheetFlag(strike, "val", true);
  auto align = Attr(props->First(S, "vertAlign"), "val");
  if (align == "superscript") run.baseline = Run::Baseline::kSuperscript;
  if (align == "subscript") run.baseline = Run::Baseline::kSubscript;
  run.family = Attr(props->First(S, "rFont"), "val");
  if (auto pts = ParseSheetNumber(Attr(props->First(S, "sz"), "val")))
    run.size = static_cast<int>(std::clamp(*pts, 1., 409.) * 4 / 3 + .5);
  run.rgb = rgb(props->First(S, "color"));
}

bool BuiltinTableStyle(std::string_view name, SheetTableStyle& table, const SheetColors& colors) {
  using T = SheetTableStyle;
  if (!name.starts_with("TableStyle")) return false;
  name.remove_prefix(10);
  const bool light = name.starts_with("Light"), medium = name.starts_with("Medium");
  if (!light && !medium && !name.starts_with("Dark")) return false;
  int index;
  if (!base::StringToInt(name.substr(light ? 5 : medium ? 6 : 4), &index) ||
      index < 1 || index > (light ? 21 : medium ? 28 : 11)) return false;
  // Each group of seven has a neutral variant and six workbook theme accents.
  // The last three dark styles use pairs of consecutive accents.
  const int group = (index - 1) / 7, variant = (index - 1) % 7;
  const bool dark = !light && !medium;
  const int slot = variant == 0 ? 1 : dark && group == 1 ? 4 + (variant - 1) * 2 : variant + 3;
  const auto ink = colors.Theme(1), paper = colors.Theme(0), accent = colors.Theme(slot);
  const auto pale = variant ? colors.Theme(slot, .8) : colors.Theme(0, -.15);
  const auto band = variant ? colors.Theme(slot, .6) : colors.Theme(0, -.35);
  const auto line = variant ? colors.Theme(slot, .4) : ink;
  auto set = [&](T::Area area, std::optional<uint32_t> fill, std::optional<uint32_t> font, bool bold = false) {
    auto& style = table.elements[area].style;
    style.fill = fill;
    style.foreground = font;
    style.bold = bold ? std::optional(true) : std::nullopt;
  };
  auto border = [&](T::Area area, std::initializer_list<int> sides, std::optional<uint32_t> rgb,
                    CellBorder::Kind kind = CellBorder::kSingle, int weight = 6) {
    if (rgb) for (int side : sides) table.elements[area].edges[side] = {kind, weight, *rgb};
  };
  const auto text = light && group == 0 && variant ? colors.Theme(slot, -.25) : ink;
  set(T::kWhole, {}, text);
  for (auto area : {T::kHeader, T::kTotal, T::kFirstColumn, T::kLastColumn}) set(area, {}, text, true);
  auto stripes = [&](std::optional<uint32_t> fill) {
    for (auto area : {T::kRow1, T::kColumn1}) set(area, fill, {});
  };
  stripes(pale);
  if (light && group == 0) {
    border(T::kWhole, {2, 3}, accent);
    border(T::kHeader, {3}, accent);
    border(T::kTotal, {2}, accent);
  } else if (light && group == 1) {
    set(T::kHeader, accent, paper, true);
    stripes({});
    border(T::kWhole, {0, 1, 2, 3}, accent);
    border(T::kTotal, {2}, accent, CellBorder::kDouble, 18);
    for (auto area : {T::kRow1, T::kRow2}) border(area, {2}, accent);
    for (auto area : {T::kColumn1, T::kColumn2}) border(area, {0}, accent);
  } else if (light) {
    border(T::kWhole, {0, 1, 2, 3, 4, 5}, accent);
    border(T::kHeader, {3}, accent, CellBorder::kThick, 12);
    border(T::kTotal, {2}, accent, CellBorder::kDouble, 18);
  } else if (medium && group == 0) {
    set(T::kHeader, accent, paper, true);
    border(T::kWhole, {0, 1, 2, 3, 4}, line);
    border(T::kTotal, {2}, accent, CellBorder::kDouble, 18);
  } else if (medium && group == 1) {
    set(T::kWhole, pale, ink);
    for (auto area : {T::kHeader, T::kTotal, T::kFirstColumn, T::kLastColumn}) set(area, accent, paper, true);
    stripes(band);
    border(T::kWhole, {4, 5}, paper);
    border(T::kHeader, {3}, paper, CellBorder::kThick, 18);
    border(T::kTotal, {2}, paper, CellBorder::kThick, 18);
  } else if (medium && group == 2) {
    for (auto area : {T::kHeader, T::kFirstColumn, T::kLastColumn}) set(area, accent, paper, true);
    table.elements[T::kTotal].style = {};
    stripes(colors.Theme(0, -.15));
    if (!variant) border(T::kWhole, {0, 1, 4, 5}, ink);
    border(T::kWhole, {2, 3}, ink, CellBorder::kThick, 12);
    border(T::kHeader, {3}, ink, CellBorder::kThick, 12);
    border(T::kTotal, {2}, ink, CellBorder::kDouble, 18);
  } else if (medium) {
    set(T::kWhole, pale, ink);
    stripes(band);
    border(T::kWhole, {0, 1, 2, 3, 4, 5}, line);
    border(T::kTotal, {2}, accent, CellBorder::kThick, 12);
  } else if (group == 0) {
    const auto stripe = colors.Theme(slot, variant ? -.25 : .25);
    set(T::kWhole, variant ? accent : colors.Theme(slot, .45), paper);
    set(T::kHeader, ink, paper, true);
    set(T::kTotal, colors.Theme(slot, variant ? -.5 : .15), paper, true);
    for (auto area : {T::kFirstColumn, T::kLastColumn}) set(area, stripe, paper, true);
    stripes(stripe);
    border(T::kHeader, {3}, paper, CellBorder::kThick, 12);
    border(T::kTotal, {2}, paper, CellBorder::kThick, 12);
    border(T::kFirstColumn, {1}, paper, CellBorder::kThick, 12);
    border(T::kLastColumn, {0}, paper, CellBorder::kThick, 12);
  } else {
    set(T::kWhole, pale, {});
    set(T::kHeader, variant ? colors.Theme(slot + 1) : ink, paper);
    stripes(band);
    border(T::kTotal, {2}, ink, CellBorder::kDouble, 18);
  }
  return true;
}

CellBorder ReadSheetBorder(Node* line, const SheetColors& rgb) {
  auto name = Attr(line, "style");
  CellBorder edge;
  if (name.empty() || name == "none") return edge;
  edge.rgb = rgb(First(line, S, "color")).value_or(0);
  edge.eighth_points = name == "thick" || name == "double" ? 18 :
                       (name.starts_with("medium") || name == "slantDashDot") ? 12 : name == "hair" ? 3 : 6;
  auto lower = base::ToLowerASCII(name);
  edge.kind = name == "double" ? CellBorder::kDouble : name == "dotted" ? CellBorder::kDotted :
              lower.ends_with("dashdotdot") ? CellBorder::kDotDotDash :
              lower.ends_with("dashdot") ? CellBorder::kDotDash :
              lower.ends_with("dashed") ? CellBorder::kDashed : CellBorder::kSingle;
  return edge;
}

std::optional<SheetDiagonal> ReadSheetDiagonal(Node* border, const SheetColors& colors) {
  if (!border || (border->Attr("diagonalUp").empty() && border->Attr("diagonalDown").empty())) return {};
  return SheetDiagonal{ReadSheetBorder(border->First(S, "diagonal"), colors),
                       SheetFlag(border, "diagonalUp"), SheetFlag(border, "diagonalDown")};
}

bool BuiltinPivotStyle(std::string_view name, SheetTableStyle& table, const SheetColors& colors) {
  if (name != "PivotStyleLight16") return false;
  using T = SheetTableStyle;
  const auto line = colors.Theme(4, .39997558519241921);
  for (auto area : {T::kHeader, T::kTotal, T::kPageLabel, T::kPageValue}) {
    auto& element = table.elements[area];
    element.style.fill = colors.Theme(4, .79998168889431442);
    if (line) element.edges[area == T::kTotal ? 2 : 3] = {CellBorder::kSingle, 6, *line};
    if (area == T::kHeader || area == T::kTotal) {
      element.style.bold = true;
      element.style.foreground = colors.Theme(1);
    }
  }
  for (auto area : {T::kRow1, T::kColumn1}) table.elements[area].style.fill = colors.Theme(0, -.14999847407452621);
  if (auto rgb = colors.Theme(0, -.249977111117893)) {
    CellBorder border{CellBorder::kSingle, 6, *rgb};
    table.elements[T::kColumn1].edges[0] = table.elements[T::kColumn1].edges[1] = border;
  }
  return true;
}

void ReadTableAppearance(Model& model, Node* table, WorksheetStyles& styles, const SheetColors& colors,
                         WorksheetStyles::PivotTable* pivot = nullptr) {
  auto range = pivot ? std::optional(pivot->result) : CellRange::Parse(Attr(table, "ref"));
  auto* info = First(table, S, pivot ? "pivotTableStyleInfo" : "tableStyleInfo");
  if (!range) return;
  auto* link = Related(model.links, "styles");
  auto* style_sheet = link ? model.package->Part(link->target) : nullptr;
  auto* definitions = First(style_sheet, S, "tableStyles");
  auto name = Attr(info, "name");
  auto& parsed = styles.tables.emplace_back(SheetTableStyle{*range, table->Attr("headerRowCount") != "0",
      table->Attr("totalsRowCount") == "1", SheetFlag(info, "showRowStripes"), SheetFlag(info, "showColumnStripes"),
      SheetFlag(info, "showFirstColumn"), SheetFlag(info, "showLastColumn")});
  if (pivot) {
    pivot->style = styles.tables.size() - 1;
    auto* location = table->First(S, "location");
    auto trailing_totals = [&](const char* axis) {
      auto* items = table->First(S, axis);
      int count = 0;
      if (items) for (auto* item : items->All(S, "i")) count = item->Attr("t") == "grand" ? count + 1 : 0;
      return count;
    };
    parsed.pivot = SheetTableStyle::PivotLayout{
        Units(Attr(location, "firstDataRow"), 1, 0, 0, range->last.row - range->first.row + 1),
        Units(Attr(location, "firstDataCol"), 1, 0, 0, range->last.column - range->first.column + 1),
        trailing_totals("rowItems"), trailing_totals("colItems")};
    parsed.header = SheetFlag(info, "showColHeaders");
    parsed.first = SheetFlag(info, "showRowHeaders");
    parsed.columns = SheetFlag(info, "showColStripes");
    if (name.empty()) name = Attr(definitions, "defaultPivotStyle");
  }
  auto* list = First(style_sheet, S, "dxfs");
  auto dxfs = list ? list->All(S, "dxf") : std::vector<Node*>();
  auto read_dxf = [&](const std::string& id, SheetTableStyle::Element& target) {
    size_t index;
    if (!base::StringToSizeT(id, &index) || index >= dxfs.size() ||
        index >= model.doc->differential_styles.size()) return false;
    target.style = model.doc->differential_styles[index];
    auto* border = First(dxfs[index], S, "border");
    constexpr std::array sides{"left", "right", "top", "bottom", "horizontal", "vertical"};
    for (size_t side = 0; side < sides.size(); ++side)
      target.edges[side] = ReadSheetBorder(First(border, S, sides[side]), colors);
    return true;
  };
  auto overrides = [&](Node* node, int col) {
    auto id = node->Attr("dataCellStyle");
    if (!id.empty()) {
      auto named = model.named_sheet_styles.find(base::i18n::FoldCase(DecodeSheetString(id)));
      if (named != model.named_sheet_styles.end()) parsed.data_styles.emplace(col, named->second);
    }
    for (const auto& [attr, region] : {std::pair{"dataDxfId", SheetTableStyle::kDataRegion},
             std::pair{"headerRowDxfId", SheetTableStyle::kHeaderRegion},
             std::pair{"totalsRowDxfId", SheetTableStyle::kTotalRegion}}) {
      SheetTableStyle::Element element;
      if (read_dxf(node->Attr(attr), element))
        parsed.overrides.emplace(std::pair{col, region}, std::move(element));
    }
  };
  SheetTableStyle::Element border;
  if (!pivot && read_dxf(table->Attr("tableBorderDxfId"), border)) parsed.table_border = border.edges;
  overrides(table, -1);
  if (auto* columns = First(table, S, "tableColumns")) {
    int col = range->first.column;
    for (auto* column : columns->All(S, "tableColumn")) {
      if (col > range->last.column) break;
      overrides(column, col++);
    }
  }
  if (name.empty()) return;
  auto custom_style = [&](std::string_view key) -> Node* {
    if (definitions) for (auto* style : definitions->All(S, "tableStyle"))
      if (style->Attr("name") == key) return style;
    return nullptr;
  };
  Node* style = custom_style(name);
  auto builtin = pivot ? BuiltinPivotStyle : BuiltinTableStyle;
  if (!style && !builtin(name, parsed, colors)) {
    const auto fallback = Attr(definitions, pivot ? "defaultPivotStyle" : "defaultTableStyle");
    style = custom_style(fallback);
    if (!style) builtin(fallback, parsed, colors);
  }
  if (style) {
    constexpr std::array<std::string_view, SheetTableStyle::kAreaCount> areas{
        "wholeTable", "firstColumnStripe", "secondColumnStripe", "firstRowStripe", "secondRowStripe", "lastColumn",
        "firstColumn", "headerRow", "totalRow", "firstHeaderCell", "lastHeaderCell", "firstTotalCell", "lastTotalCell", "pageFieldLabels", "pageFieldValues"};
    for (auto* element : style->All(S, "tableStyleElement")) {
      auto it = std::ranges::find(areas, element->Attr("type"));
      if (it == areas.end()) continue;
      auto& target = parsed.elements[it - areas.begin()];
      if (!read_dxf(element->Attr("dxfId"), target)) continue;
      target.size = Units(element->Attr("size"), 1, 1, 1, 1048576);
    }
  }
  if (pivot) {
    auto* location = table->First(S, "location");
    auto* pages = table->First(S, "pageFields");
    if (range->first.row > 2 && range->first.column < 16383 && pages && pages->All(S, "pageField").size() == 1 &&
        Attr(location, "rowPageCount") == "1" && Attr(location, "colPageCount") == "1") {
      CellRange fields{{range->first.row - 2, range->first.column}, {range->first.row - 2, range->first.column + 1}};
      SheetTableStyle page{fields, false, false, false, false, true, true};
      page.elements[SheetTableStyle::kFirstColumn] = parsed.elements[SheetTableStyle::kPageLabel];
      page.elements[SheetTableStyle::kLastColumn] = parsed.elements[SheetTableStyle::kPageValue];
      styles.tables.push_back(std::move(page));
    }
  }
}

using FillBrushCache = std::map<Node*, std::shared_ptr<const CellBrush>>;

std::shared_ptr<const CellBrush> ReadFillBrush(Node* fill, const SheetColors& rgb, FillBrushCache& fill_brushes) {
  if (!fill) return {};
  if (auto it = fill_brushes.find(fill); it != fill_brushes.end()) return it->second;
  auto& cached = fill_brushes[fill];
  if (auto* gradient = fill->First(S, "gradientFill")) {
    auto brush = std::make_shared<CellBrush>();
    auto& g = brush->gradient;
    for (auto* stop : gradient->All(S, "stop")) {
      auto pos = ParseSheetNumber(stop->Attr("position"));
      auto color = rgb(First(stop, S, "color"));
      if (pos && color && *pos >= 0 && *pos <= 1) g.stops.emplace_back(*pos, SK_ColorBLACK | *color);
    }
    if (g.stops.empty()) return {};
    std::stable_sort(g.stops.begin(), g.stops.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    if (g.stops.size() == 1) g.stops.emplace_back(1, g.stops.front().second);
    if (gradient->Attr("type") == "path") {
      auto inset = [&](const char* name) { return std::clamp(ParseSheetNumber(gradient->Attr(name)).value_or(0), 0., 1.); };
      const double left = inset("left"), top = inset("top");
      g.path = SlideGradient::Path::kRectangle;
      // SpreadsheetML positions are measured from the left and top edges.
      g.focus = gfx::RectF(left, top, std::max(0., inset("right") - left), std::max(0., inset("bottom") - top));
    } else g.angle = ParseSheetNumber(gradient->Attr("degree")).value_or(0);
    cached = std::move(brush);
  } else if (auto* pattern = fill->First(S, "patternFill")) {
    const auto type = pattern->Attr("patternType");
    WordShading ink;
    ink.coverage = type.starts_with("dark") ? 3 : 1;
    ink.foreground = rgb(First(pattern, S, "fgColor")).value_or(0);
    ink.background = rgb(First(pattern, S, "bgColor")).value_or(0xffffff);
    if (type == "mediumGray" || type == "darkGray" || type == "lightGray" || type == "gray125" || type == "gray0625") {
      ink.pattern = WordShading::kPercent;
      ink.coverage = type == "darkGray" ? 75 : type == "mediumGray" ? 50 : type == "lightGray" ? 25 : type == "gray125" ? 12 : 6;
    } else if (type.ends_with("Horizontal")) ink.pattern = WordShading::kHorizontal;
    else if (type.ends_with("Vertical")) ink.pattern = WordShading::kVertical;
    else if (type.ends_with("Down")) ink.pattern = WordShading::kDown;
    else if (type.ends_with("Up")) ink.pattern = WordShading::kUp;
    else if (type.ends_with("Grid")) ink.pattern = WordShading::kCross;
    else if (type.ends_with("Trellis")) ink.pattern = WordShading::kDiagonalCross;
    else return {};
    auto brush = std::make_shared<CellBrush>();
    brush->pattern = ink;
    cached = std::move(brush);
  }
  return cached;
}

DifferentialStyle ReadCellAppearance(Node* font, Node* fill, bool differential, const SheetColors& rgb, FillBrushCache& brushes) {
  DifferentialStyle result;
  result.foreground = rgb(First(font, S, "color"));
  if (auto* b = First(font, S, "b")) result.bold = SheetFlag(b, "val", true);
  if (auto* i = First(font, S, "i")) result.italic = SheetFlag(i, "val", true);
  result.brush = ReadFillBrush(fill, rgb, brushes);
  if (result.brush) result.fill = result.brush->pattern ? result.brush->pattern->background :
      (result.brush->gradient.stops.front().second & 0xffffff);
  auto* pattern = First(fill, S, "patternFill");
  if (Attr(pattern, "patternType") == "solid" || (differential && pattern && Attr(pattern, "patternType").empty())) {
    result.fill = rgb(First(pattern, S, "fgColor"));
    if (!result.fill) result.fill = rgb(First(pattern, S, "bgColor"));
  }
  return result;
}

DifferentialStyle ReadDifferentialStyle(Node* item, const SheetColors& rgb, FillBrushCache& brushes) {
  auto style = ReadCellAppearance(item->First(S, "font"), item->First(S, "fill"), true, rgb, brushes);
  if (auto* format = item->First(S, "numFmt")) {
    int id = 0;
    auto code = format->Attr("formatCode");
    if (base::StringToInt(format->Attr("numFmtId"), &id) || !code.empty())
      style.number_format = DifferentialStyle::NumberFormat{id, std::move(code)};
  }
  if (auto* font = item->First(S, "font")) {
    style.font_family = Attr(font->First(S, "name"), "val");
    if (auto pt = ParseSheetNumber(Attr(font->First(S, "sz"), "val")))
      style.font_size = static_cast<int>(std::clamp(*pt, 1., 409.) * 4 / 3 + .5);
    if (auto* u = font->First(S, "u")) style.underline = ReadUnderline(u);
    if (auto* strike = font->First(S, "strike")) style.strike = SheetFlag(strike, "val", true);
  }
  if (auto* align = item->First(S, "alignment")) {
    style.horizontal = align->Attr("horizontal");
    style.vertical = align->Attr("vertical");
    if (!align->Attr("justifyLastLine").empty()) style.justify_last_line = SheetFlag(align, "justifyLastLine");
    if (!align->Attr("wrapText").empty()) style.wrap = SheetFlag(align, "wrapText");
  }
  if (auto* border = item->First(S, "border")) {
    style.diagonal = ReadSheetDiagonal(border, rgb);
    constexpr std::array sides{"left", "right", "top", "bottom"};
    for (size_t side = 0; side < sides.size(); ++side) {
      auto* line = border->First(S, sides[side]);
      style.edges[side] = ReadSheetBorder(line, rgb);
      if (Attr(line, "style") == "none") style.edges[side].kind = CellBorder::kNil;
    }
  }
  return style;
}

bool ReadCellStyles(Model& model, const SheetColors& rgb) {
  auto& doc = *model.doc;
  if (auto* link = Related(model.links, "styles")) {
    auto* styles = model.package->Part(link->target);
    if (!styles || !styles->Is(S, "styleSheet")) return false;
    if (auto* formats = styles->First(S, "numFmts")) {
      for (auto* format : formats->All(S, "numFmt")) {
        int id;
        if (!base::StringToInt(format->Attr("numFmtId"), &id)) return false;
        doc.number_formats[id] = format->Attr("formatCode");
      }
    }
    auto* bases = styles->First(S, "cellStyleXfs");
    auto parents = bases ? bases->All(S, "xf") : std::vector<Node*>();
    size_t normal = 0;
    if (auto* names = styles->First(S, "cellStyles")) {
      for (auto* name : names->All(S, "cellStyle"))
        if (name->Attr("builtinId") == "0") base::StringToSizeT(name->Attr("xfId"), &normal);
    }
    size_t normal_font_id = 0;
    if (normal < parents.size()) {
      size_t id = 0;
      auto* fonts = styles->First(S, "fonts");
      auto list = fonts ? fonts->All(S, "font") : std::vector<Node*>();
      if (base::StringToSizeT(parents[normal]->Attr("fontId"), &id) && id < list.size()) {
        normal_font_id = id;
        auto family = Attr(First(list[id], S, "name"), "val");
        if (!family.empty()) doc.normal_font = family;
        if (auto pt = ParseSheetNumber(Attr(First(list[id], S, "sz"), "val")))
          doc.normal_font_points = std::clamp(*pt, 1., 409.);
      }
    }
    FillBrushCache brushes;
    if (auto* dxfs = styles->First(S, "dxfs"))
      for (auto* item : dxfs->All(S, "dxf"))
        doc.differential_styles.push_back(ReadDifferentialStyle(item, rgb, brushes));
    auto* font_list = styles->First(S, "fonts");
    auto* border_list = styles->First(S, "borders");
    auto borders = border_list ? border_list->All(S, "border") : std::vector<Node*>();
    auto* fill_list = styles->First(S, "fills");
    auto fonts = font_list ? font_list->All(S, "font") : std::vector<Node*>();
    for (auto* font : fonts) {
      const auto pt = ParseSheetNumber(Attr(First(font, S, "sz"), "val")).value_or(8.);
      doc.reading_fonts.push_back({Attr(First(font, S, "name"), "val"), base::ClampRound(std::clamp(pt, 1., 409.) * 4 / 3),
                                   rgb(First(font, S, "color"))});
    }
    auto fills = fill_list ? fill_list->All(S, "fill") : std::vector<Node*>();
    auto read_xf = [&](Node* xf, Node* parent, CellStyle& style) {
      auto* protection = xf->First(S, "protection");
      auto format = xf->Attr("numFmtId");
      if (!SheetFlag(xf, "applyProtection", protection != nullptr))
        protection = SheetFlag(parent, "applyProtection", true) ? First(parent, S, "protection") : nullptr;
      if (!SheetFlag(xf, "applyNumberFormat", !format.empty()))
        format = SheetFlag(parent, "applyNumberFormat", true) ? Attr(parent, "numFmtId") : "";
      style.quote_prefix = SheetFlag(xf, "quotePrefix");
      auto* alignment = xf->First(S, "alignment");
      if (!SheetFlag(xf, "applyAlignment", alignment && !parent))
        alignment = SheetFlag(parent, "applyAlignment", true) ? First(parent, S, "alignment") : nullptr;
      style.indent = Units(Attr(alignment, "indent"), 1, 0, 0, 250);
      style.reading_order = Units(Attr(alignment, "readingOrder"), 1, 0, 0, 2);
      style.horizontal = Attr(alignment, "horizontal");
      style.vertical = Attr(alignment, "vertical");
      if (!Attr(alignment, "justifyLastLine").empty()) style.justify_last_line = SheetFlag(alignment, "justifyLastLine");
      style.wrap_text = SheetFlag(alignment, "wrapText");
      style.explicit_wrap = !Attr(alignment, "wrapText").empty();
      style.shrink_to_fit = SheetFlag(alignment, "shrinkToFit");
      const int rotation = Units(Attr(alignment, "textRotation"), 1, 0, 0, 255);
      style.stacked_text = rotation == 255;
      if (rotation <= 180) style.text_angle = rotation <= 90 ? rotation : 90 - rotation;
      style.explicit_number_format = SheetFlag(xf, "applyNumberFormat") || (!format.empty() && format != "0");
      if (!format.empty() && !base::StringToInt(format, &style.number_format)) return false;
      auto part = [&](const std::vector<Node*>& parts, const char* key, const char* apply) {
        auto value = xf->Attr(key);
        if (!SheetFlag(xf, apply, !value.empty())) value = Attr(parent, key);
        size_t part_id = 0;
        if (!value.empty() && !base::StringToSizeT(value, &part_id)) return static_cast<Node*>(nullptr);
        return part_id < parts.size() ? parts[part_id] : nullptr;
      };
      auto* border = part(borders, "borderId", "applyBorder");
      constexpr std::array sides{"left", "right", "top", "bottom"};
      for (size_t side = 0; side < sides.size(); ++side) {
        auto* line = First(border, S, sides[side]);
        style.edges[side] = ReadSheetBorder(line, rgb);
      }
      auto* font = part(fonts, "fontId", "applyFont");
      auto* fill = part(fills, "fillId", "applyFill");
      auto* pattern = First(fill, S, "patternFill");
      auto* fg = First(pattern, S, "fgColor");
      style.appearance = ReadCellAppearance(font, fill, false, rgb, brushes);
      style.appearance.diagonal = ReadSheetDiagonal(border, rgb);
      style.has_fill = First(fill, S, "gradientFill") || (pattern && pattern->Attr("patternType") != "none" && !pattern->Attr("patternType").empty());
      style.font_theme = SheetColors::Reference(First(font, S, "color"));
      if (style.appearance.fill && !style.appearance.brush) style.fill_theme = SheetColors::Reference(rgb(fg) ? fg : First(pattern, S, "bgColor"));
      const bool direct_font = font && (normal_font_id >= fonts.size() || font != fonts[normal_font_id]);
      style.explicit_family = direct_font && font->First(S, "name");
      style.explicit_size = direct_font && font->First(S, "sz");
      style.explicit_underline = direct_font && font->First(S, "u");
      style.explicit_strike = direct_font && font->First(S, "strike");
      style.explicit_font_color = direct_font && (style.appearance.foreground || SheetFlag(First(font, S, "color"), "auto"));
      style.font_name = Attr(First(font, S, "name"), "val");
      if (auto pt = ParseSheetNumber(Attr(First(font, S, "sz"), "val"))) {
        style.font_points = std::clamp(*pt, 1., 409.);
        style.font_size = static_cast<int>(style.font_points * 4 / 3 + .5);
      }
      if (auto* u = First(font, S, "u")) style.underline = ReadUnderline(u);
      if (auto* strike = First(font, S, "strike")) style.strike = SheetFlag(strike, "val", true);
      style.locked = SheetFlag(protection, "locked", true);
      style.hidden = SheetFlag(protection, "hidden");
      return true;
    };
    if (auto* cells = styles->First(S, "cellXfs")) {
      for (auto* xf : cells->All(S, "xf")) {
        size_t id = 0;
        Node* parent = nullptr;
        if (!xf->Attr("xfId").empty() && base::StringToSizeT(xf->Attr("xfId"), &id) && id < parents.size())
          parent = parents[id];
        if (!read_xf(xf, parent, doc.cell_styles.emplace_back())) return false;
      }
    }
    if (auto* names = styles->First(S, "cellStyles")) {
      for (auto* name : names->All(S, "cellStyle")) {
        size_t id;
        if (!base::StringToSizeT(name->Attr("xfId"), &id) || id >= parents.size()) continue;
        CellStyle xf;
        if (!read_xf(parents[id], nullptr, xf)) continue;
        auto& entry = model.named_sheet_styles[base::i18n::FoldCase(DecodeSheetString(name->Attr("name")))];
        entry.style = std::move(xf.appearance);
        entry.style.font_size = xf.font_size;
        if (!xf.font_name.empty()) entry.style.font_family = xf.font_name;
        entry.style.underline = xf.underline;
        entry.style.strike = xf.strike;
        entry.style.justify_last_line = xf.justify_last_line;
        entry.style.wrap = xf.wrap_text;
        entry.style.vertical = std::move(xf.vertical);
        entry.style.horizontal = std::move(xf.horizontal);
        entry.style.number_format = DifferentialStyle::NumberFormat{xf.number_format, {}};
        std::ranges::copy(xf.edges, entry.edges.begin());
      }
    }
  }
  if (doc.cell_styles.empty()) doc.cell_styles.emplace_back();
  return true;
}

void ReadSheetDrawings(Model& model, Node* worksheet, const std::string& path, size_t section,
                       const SheetColors& colors, WorksheetStyles& styles) {
  auto* reference = worksheet->First(S, "drawing");
  if (!reference) return;
  Relationships links;
  if (!model.package->ReadLinks(path, links)) return;
  auto found = links.find(reference->Attr("id", Ns::kOfficeRel));
  if (found == links.end() || !found->second.Is("drawing")) return;
  auto* root = model.package->Part(found->second.target);
  Relationships assets;
  if (!root || root->Local() != "wsDr" || !model.package->ReadLinks(found->second.target, assets)) return;
  auto members = [&](auto& visit, Node* parent, auto&& yield) -> void {
    if (!parent) return;
    for (auto& item : parent->children) {
      if (item->process_content) visit(visit, item.get(), yield);
      else if (IsAlternate(*item)) visit(visit, SelectBranch(*item, &*model.package, &assets), yield);
      else if (item->uri == root->uri) yield(item.get());
    }
  };
  auto child = [&](Node* parent, std::string_view key) -> Node* {
    Node* first = nullptr;
    members(members, parent, [&](Node* item) {
      if (!first && item->Local() == key) first = item;
    });
    return first;
  };
  auto marker = [&](Node* node, SheetDrawing::Marker& out) {
    int c, r;
    if (!base::StringToInt(Value(child(node, "col")), &c) || c < 0 || c > 16383 ||
        !base::StringToInt(Value(child(node, "row")), &r) || r < 0 || r > 1048575) return false;
    out = {{r + 1, c}, {Units(Value(child(node, "colOff")), 9525, 0, -32768, 32768),
                         Units(Value(child(node, "rowOff")), 9525, 0, -32768, 32768)}};
    return true;
  };
  auto drawing_color = [&](Node* source) -> std::optional<uint32_t> {
    std::optional<uint32_t> rgb;
    if (source->Is(A, "schemeClr")) {
      constexpr std::array names{"lt1", "dk1", "lt2", "dk2", "accent1", "accent2", "accent3", "accent4",
                                 "accent5", "accent6", "hlink", "folHlink"};
      auto slot = source->Attr("val");
      if (slot == "tx1") slot = "dk1";
      if (slot == "tx2") slot = "dk2";
      if (slot == "bg1") slot = "lt1";
      if (slot == "bg2") slot = "lt2";
      auto it = std::ranges::find(names, slot);
      if (it != names.end()) rgb = colors.Theme(it - names.begin());
    } else if (source->Is(A, "srgbClr")) rgb = SheetColors::Tinted(source->Attr("val"), 0);
    else if (source->Is(A, "prstClr")) rgb = PresetColor(source->Attr("val"));
    else if (source->Is(A, "sysClr")) rgb = SheetColors::Tinted(source->Attr("lastClr"), 0);
    else rgb = DrawingComponentColor(source);
    return rgb ? std::optional(ApplyDrawingColorTransforms(source, SK_ColorBLACK | *rgb)) : std::nullopt;
  };
  auto paint = [&](Node* container) -> std::optional<uint32_t> {
    if (container) for (const auto& node : container->children)
      if (auto color = drawing_color(node.get())) return color;
    return {};
  };
  std::vector<Node*> anchors;
  members(members, root, [&](Node* anchor) { anchors.push_back(anchor); });
  for (Node* anchor : anchors) {
    SheetDrawing d;
    auto kind = anchor->Local();
    if (kind != "oneCellAnchor" && kind != "twoCellAnchor" && kind != "absoluteAnchor") continue;
    d.two_cell = kind == "twoCellAnchor";
    d.fixed_origin = kind == "absoluteAnchor" || anchor->Attr("editAs") == "absolute";
    d.fixed_size = kind != "twoCellAnchor" || d.fixed_origin || anchor->Attr("editAs") == "oneCell";
    if (kind != "absoluteAnchor" && !marker(child(anchor, "from"), d.from)) continue;
    if (kind == "twoCellAnchor" && !marker(child(anchor, "to"), d.to)) continue;
    struct Member { Node* shape; std::optional<gfx::Transform> parent; };
    std::vector<Member> objects;
    Node* root_transform = nullptr;
    auto collect = [&](auto& visit, Node* owner, std::optional<gfx::Transform> parent) -> void {
      members(members, owner, [&](Node* shape) {
        const auto tag = shape->Local();
        if (tag == "grpSp") {
          auto* nv = child(child(shape, "nvGrpSpPr"), "cNvPr");
          if (SheetFlag(nv, "hidden")) return;
          auto* xfrm = First(child(shape, "grpSpPr"), A, "xfrm");
          auto outer = Coordinates(xfrm, "off", "ext");
          if (!outer || !Coordinates(xfrm, "chOff", "chExt")) return;
          if (!parent) {
            root_transform = xfrm;
            parent.emplace();
            parent->Scale(1. / outer->width(), 1. / outer->height());
            parent->Translate(-outer->x(), -outer->y());
          }
          visit(visit, shape, GroupTransform(xfrm, *parent));
        } else if (tag == "sp" || tag == "pic" || tag == "graphicFrame" || tag == "cxnSp") {
          objects.push_back({shape, parent});
        }
      });
    };
    collect(collect, anchor, std::nullopt);
    const SheetDrawing anchored = d;
    for (const auto& member : objects) {
      d = anchored;
      auto* shape = member.shape;
      auto* pic = shape->Local() == "pic" ? shape : nullptr;
      auto* frame = shape->Local() == "graphicFrame" ? shape : nullptr;
      const bool connector = shape->Local() == "cxnSp";
      auto* props = child(shape, "spPr");
      auto* xfrm = frame ? child(frame, "xfrm") : First(props, A, "xfrm");
      if (member.parent) {
        auto local = Coordinates(xfrm, "off", "ext", connector);
        if (!local || local->width() > 1000000 || local->height() > 1000000) continue;
        const gfx::Size size(std::max(1, base::ClampRound(local->width())), std::max(1, base::ClampRound(local->height())));
        auto matrix = *member.parent;
        matrix.Translate(local->x(), local->y());
        matrix.Scale((local->width() ? local->width() : 1) / size.width(), (local->height() ? local->height() : 1) / size.height());
        d.group_member.emplace(matrix, size);
      }
      int angle = 0;
      if (base::StringToInt(Attr(xfrm, "rot"), &angle)) d.rotation = angle / 60000.f;
      d.flip_x = SheetFlag(xfrm, "flipH");
      d.flip_y = SheetFlag(xfrm, "flipV");
      if (pic) {
        auto* shadow = First(First(props, A, "effectLst"), A, "outerShdw");
        if (auto effect = ReadDrawingShadow(shadow, paint(shadow))) {
          auto align = Attr(shadow, "algn");
          if (align.empty()) align = "b";
          const float ax = align == "r" || align == "tr" || align == "br" ? 1 :
                           align == "ctr" || align == "t" || align == "b" ? .5f : 0;
          const float ay = align == "b" || align == "bl" || align == "br" ? 1 :
                           align == "ctr" || align == "l" || align == "r" ? .5f : 0;
          d.picture_shadow = SheetDrawing::PictureShadow{*effect,
              float(DrawingPercent(Attr(shadow, "sx"), 1, -100, 100)),
              float(DrawingPercent(Attr(shadow, "sy"), 1, -100, 100)), ax, ay};
        }
      }
      d.soft_edge = ReadSoftEdge(First(props, A, "effectLst"));
      auto* ext = child(anchor, "ext");
      if (!ext) ext = First(root_transform ? root_transform : xfrm, A, "ext");
      d.extent = {Units(Attr(ext, "cx"), 9525, 0, 0, 1000000), Units(Attr(ext, "cy"), 9525, 0, 0, 1000000)};
      auto* pos = kind == "absoluteAnchor" ? child(anchor, "pos") : First(root_transform ? root_transform : xfrm, A, "off");
      d.absolute = {Units(Attr(pos, "x"), 9525, 0, 0, INT_MAX / 2), Units(Attr(pos, "y"), 9525, 0, 0, INT_MAX / 2)};
      auto* nv = child(child(shape, pic ? "nvPicPr" : frame ? "nvGraphicFramePr" : connector ? "nvCxnSpPr" : "nvSpPr"), "cNvPr");
      if (SheetFlag(nv, "hidden")) continue;
      d.picture.description = DecodeSheetString(Attr(nv, "descr").empty() ? Attr(nv, "name") : Attr(nv, "descr"));
      if (auto* click = First(nv, A, "hlinkClick")) {
        auto rel = assets.find(click->Attr("id", Ns::kOfficeRel));
        if (rel != assets.end() && rel->second.type.ends_with("/hyperlink")) {
          std::string_view dest = rel->second.target;
          if (dest.starts_with('#')) {
            dest.remove_prefix(1);
            size_t target = section;
            if (ResolveSheetQualifier(dest, *model.doc, target)) {
              if (auto cell = CellBoundReference::Parse(dest)) d.destination = std::pair{target, cell->address};
            }
          } else if (rel->second.external) d.external = ExternalOfficeLink(rel->second.target);
        }
      }
      if (frame) {
        auto* data = First(First(frame, A, "graphic"), A, "graphicData");
        auto* reference_node = ChartReference(data);
        auto chart = ReadChart(model, assets, reference_node, [&](Node* fill, size_t accent) {
          if (fill) return paint(fill);
          auto color = colors.Theme(4 + accent);
          return color ? std::optional(SK_ColorBLACK | *color) : std::nullopt;
        }, colors.scheme, nullptr, section);
        if (!chart) continue;
        chart->can_set_category_icons &= !SheetFlag(worksheet->First(S, "sheetProtection"), "objects");
        d.picture.chart = std::move(chart);
        d.chart_id = Attr(nv, "id");
        if (reference_node->Is(Ns::kChart, "chart")) {
          const auto& part = assets.at(reference_node->Attr("id", Ns::kOfficeRel)).target;
          if (auto* bars = EditableChartGroup(First(model.package->Part(part), Ns::kChart, "chart"))) {
            const auto grouping = Attr(bars->First(Ns::kChart, "grouping"), "val");
            if (bars->Is(Ns::kChart, "pieChart")) d.chart_type = SheetDrawing::ChartType::kPie;
            else if (grouping == "stacked") d.chart_type = SheetDrawing::ChartType::kStackedColumn;
            else if (grouping == "clustered" || grouping.empty()) d.chart_type = SheetDrawing::ChartType::kClusteredColumn;
          }
        }
      } else if (pic) {
        auto* fill = child(pic, "blipFill");
        auto* blip = First(fill, A, "blip");
        d.picture.part = EmbeddedImage(*model.package, assets, blip, false);
        d.picture.svg_part = EmbeddedSvg(*model.package, assets, blip);
        if (d.picture.part.empty() && d.picture.svg_part.empty()) continue;
        d.picture.source = PictureSource(fill);
        ReadPictureEffects(d.picture, blip, drawing_color);
      } else {
        auto* preset = First(props, A, "prstGeom");
        auto shape_kind = PresetShape(connector && !preset ? "line" : Attr(preset, "prst"));
        auto geometry = std::make_shared<SlideGeometry>();
        if (auto* custom = First(props, A, "custGeom")) {
          geometry->kind = SlideGeometry::Kind::kRectangle;
          geometry->local_size = gfx::SizeF(d.group_member ? d.group_member->size : d.extent);
          if (geometry->local_size.IsEmpty()) {
            // Two-cell anchors may omit the shape transform.
            const auto size = [&](const char* dimension) {
              auto* path = First(First(custom, A, "pathLst"), A, "path");
              return Units(Attr(path, dimension), 1, 100, 1, 1000000);
            };
            geometry->local_size = gfx::SizeF(size("w"), size("h"));
          }
          geometry->paths = CustomShapePaths(custom, geometry->local_size);
          if (geometry->paths.empty()) continue;
        } else {
          if (!shape_kind) continue;
          geometry->kind = *shape_kind;
          ApplyPresetAdjustments(preset, *geometry);
        }

        auto* style = child(shape, "style");
        auto color = [&](Node* pr, const char* ref) {
          auto* direct = First(pr, A, "solidFill");
          auto* theme = First(style, A, ref);
          return paint(direct ? direct : !First(pr, A, "noFill") && Attr(theme, "idx") != "0" ? theme : nullptr);
        };
        if (auto* gradient = First(props, A, "gradFill")) {
          geometry->gradient = ReadDrawingGradient(gradient, paint);
        } else if (auto* pattern = First(props, A, "pattFill")) {
          geometry->pattern_fill = DrawingPattern(pattern->Attr("prst"),
              paint(First(pattern, A, "fgClr")).value_or(SK_ColorBLACK),
              paint(First(pattern, A, "bgClr")).value_or(SK_ColorWHITE));
        } else {
          d.fill = color(props, "fillRef");
        }
        d.light_direction = DrawingLightDirection(props);
        auto* bevel = First(First(props, A, "sp3d"), A, "bevelT");
        if (Attr(bevel, "prst") == "coolSlant")
          d.bevel = {Units(Attr(bevel, "w"), 9525, 8, 0, 4096), Units(Attr(bevel, "h"), 9525, 8, 0, 4096)};
        auto* line = First(props, A, "ln");
        ReadLineDash(line, geometry->dash);
        d.geometry = std::move(geometry);
        d.stroke = color(line, "lnRef");
        d.stroke_width = Units(Attr(line, "w"), 9525, 1, 1, 512);
        auto* body = child(shape, "txBody");
        const auto formula = shape->Attr("textlink");
        std::string_view ref = formula;
        size_t source_sheet = section;
        if (body && !ref.empty() && ResolveSheetQualifier(ref, *model.doc, source_sheet)) {
          if (auto range = ReferenceRange(ref, source_sheet))
            d.text_link = std::pair{source_sheet, range->first.address};
        }
        auto* bp = First(body, A, "bodyPr");
        auto inset = [&](const char* key, int fallback) { return Units(Attr(bp, key), 9525, fallback, 0, 32768); };
        d.insets = gfx::Insets::TLBR(inset("tIns", 5), inset("lIns", 10), inset("bIns", 5), inset("rIns", 10));
        d.vertical = Attr(bp, "anchor");
        d.wrap_text = Attr(bp, "wrap") != "none";
        d.text_overflow = ReadTextOverflow(bp).value_or(TextOverflow::kOverflow);
        auto apply_font = [&](Node* properties, Run& run) {
          if (!properties) return;
          auto inherit = [](std::string value, std::string& target) {
            if (!value.empty()) target = std::move(value);
          };
          inherit(Attr(First(properties, A, "latin"), "typeface"), run.family);
          inherit(Attr(First(properties, A, "ea"), "typeface"), run.east_asian_family);
          inherit(Attr(First(properties, A, "cs"), "typeface"), run.complex_family);
          inherit(properties->Attr("lang"), run.language);
          inherit(properties->Attr("altLang"), run.east_asian_language);
          run.size = Units(properties->Attr("sz"), 75, run.size, 1, 512);
          run.bold = SheetFlag(properties, "b", run.bold);
          run.italic = SheetFlag(properties, "i", run.italic);
          if (auto underline = properties->Attr("u"); !underline.empty())
            run.sheet_underline = underline == "none" ? SheetUnderline::kNone : SheetUnderline::kSingle;
          if (auto* fill = First(properties, A, "solidFill")) run.rgb = paint(fill);
          else if (First(properties, A, "noFill")) run.rgb = SK_ColorTRANSPARENT;
        };
        auto* list = First(body, A, "lstStyle");
        Run default_font;
        default_font.size = 15;
        default_font.drawing_text = true;
        auto* font_ref = First(style, A, "fontRef");
        const auto index = Attr(font_ref, "idx");
        if (index == "major" || index == "minor") {
          const std::string prefix = index == "major" ? "+mj-" : "+mn-";
          default_font.family = prefix + "lt";
          default_font.east_asian_family = prefix + "ea";
          default_font.complex_family = prefix + "cs";
        }
        default_font.rgb = paint(font_ref);
        apply_font(First(First(list, A, "defPPr"), A, "defRPr"), default_font);
        if (body) for (auto* para : body->All(A, "p")) {
          if (!d.paragraphs.empty()) d.runs.emplace_back().text = u"\n";
          auto* paragraph_props = First(para, A, "pPr");
          const auto level = Units(Attr(paragraph_props, "lvl"), 1, 0, 0, 8);
          auto* level_props = First(list, A, "lvl" + std::to_string(level + 1) + "pPr");
          Run paragraph_font = default_font;
          apply_font(First(level_props, A, "defRPr"), paragraph_font);
          apply_font(First(paragraph_props, A, "defRPr"), paragraph_font);
          auto alignment = Attr(paragraph_props, "algn");
          if (alignment.empty()) {
            alignment = Attr(level_props, "algn");
            if (alignment.empty()) alignment = Attr(First(list, A, "defPPr"), "algn");
          }
          auto& paragraph = d.paragraphs.emplace_back(d.runs.size(), d.runs.size(), std::move(alignment));
          for (const auto& item : para->children) {
            const bool line_break = item->Is(A, "br");
            if (!line_break && !item->Is(A, "r")) continue;
            auto& run = d.runs.emplace_back(paragraph_font);
            run.text = line_break ? u"\n" : base::UTF8ToUTF16(Value(First(item.get(), A, "t")));
            apply_font(First(item.get(), A, "rPr"), run);
            ResolveDrawingFonts(colors.fonts, run.language, run.east_asian_language, run);
          }
          if (d.text_link && d.runs.size() == paragraph.first_run) {
            auto& run = d.runs.emplace_back(paragraph_font);
            apply_font(First(para, A, "endParaRPr"), run);
            ResolveDrawingFonts(colors.fonts, run.language, run.east_asian_language, run);
          }
          paragraph.end_run = d.runs.size();
        }
      }
      styles.drawings.push_back(std::move(d));
    }
  }
}

std::string_view NextPrintReference(std::string_view& expression) {
  bool quoted = false;
  size_t end = 0;
  for (; end < expression.size(); ++end) {
    if (expression[end] == 39) quoted = !quoted;
    if (!quoted && expression[end] == ',') break;
  }
  auto ref = expression.substr(0, end);
  expression.remove_prefix(std::min(end + 1, expression.size()));
  return ref;
}

WorksheetStyles::PrintPage::Titles ReadPrintTitles(std::string_view expression, size_t scope, const OfficeDocument& doc) {
  WorksheetStyles::PrintPage::Titles titles;
  while (!expression.empty()) {
    auto ref = NextPrintReference(expression);
    size_t sheet = scope;
    if (!ResolveSheetQualifier(ref, doc, sheet) || sheet != scope) continue;
    auto colon = ref.find(':');
    if (colon == ref.npos) continue;
    auto first = ref.substr(0, colon), last = ref.substr(colon + 1);
    if (first.starts_with('$')) first.remove_prefix(1);
    if (last.starts_with('$')) last.remove_prefix(1);
    if (first.empty() || last.empty()) continue;
    const bool rows = base::IsAsciiDigit(first.front());
    auto parse = [&](std::string_view label) {
      return CellAddress::Parse(rows ? "A" + std::string(label) : std::string(label) + "1");
    };
    auto a = parse(first), b = parse(last);
    if (!a || !b) continue;
    int lo = rows ? a->row : a->column, hi = rows ? b->row : b->column;
    if (lo <= hi) (rows ? titles.rows : titles.columns) = {lo, hi + 1};
  }
  return titles;
}

std::u16string HeaderFooterText(Node* element, const SheetColors& colors) {
  auto text = DecodeSheetString(element->Value());
  for (size_t i = 0; i + 1 < text.size(); ++i) {
    if (text[i] != u'&') continue;
    const char16_t code = text[++i];
    if (code == u'"') {
      i = text.find(u'"', i + 1);
      if (i == text.npos) break;
    }
    if (code != u'K' || text.size() - i < 6) continue;
    int index;
    if (!base::StringToInt(std::u16string_view(text).substr(i + 1, 2), &index)) continue;
    size_t sign = i + 3;
    const bool dotted = text[sign] == u'.';
    if (dotted) ++sign;
    if (text[sign] != u'+' && text[sign] != u'-') continue;
    size_t end = sign + 1;
    while (end < text.size() && end <= sign + 3 && base::IsAsciiDigit(text[end])) ++end;
    if (end - sign < 3) continue;
    int shade;
    if (!base::StringToInt(std::u16string_view(text).substr(sign + 1, end - sign - 1), &shade)) continue;
    if (dotted) {
      // VBA numbers dark/light 1 and 2 before the accents, starting at 1.
      index = std::clamp(index, 1, 12) - 1;
      if (index < 4) index ^= 1;
    }
    const double tint = std::min(shade, 100) * (text[sign] == u'-' ? -.01 : .01);
    if (auto color = colors.Theme(std::clamp(index, 0, 11), tint)) {
      text.replace(i + 1, end - i - 1, base::ASCIIToUTF16(base::StringPrintf("%06X", *color)));
      i += 6;
    }
  }
  return text;
}

void ReadPrintPictures(Package& package, const std::string& path, Node* drawing, WorksheetStyles::PrintPage& page) {
  Relationships links, assets;
  if (!drawing || !package.ReadLinks(path, links)) return;
  auto vml = links.find(drawing->Attr("id", Ns::kOfficeRel));
  if (vml == links.end() || vml->second.external || !vml->second.Is("vmlDrawing")) return;
  auto* root = package.Part(vml->second.target);
  if (!root || !package.ReadLinks(vml->second.target, assets)) return;
  for (const auto& shape : root->children) {
    if (shape->uri != "urn:schemas-microsoft-com:vml" || shape->Local() != "shape") continue;
    const auto slot = base::ToUpperASCII(shape->Attr("id"));
    if (slot.size() < 2 || std::string_view("LCR").find(slot[0]) == slot.npos ||
        (slot[1] != 'H' && slot[1] != 'F')) continue;
    const auto suffix = std::string_view(slot).substr(2);
    if (!suffix.empty() && suffix != "EVEN" && suffix != "FIRST") continue;
    for (const auto& data : shape->children) {
      if (data->uri != shape->uri || data->Local() != "imagedata") continue;
      auto id = data->Attr("id", Ns::kOfficeRel);
      if (id.empty()) for (const auto& attr : data->attrs) {
        if (attr.uri == "urn:schemas-microsoft-com:office:office" && attr.name.ends_with(":relid")) id = attr.value;
      }
      auto image = assets.find(id);
      if (image == assets.end() || image->second.external || !image->second.Is("image")) continue;
      auto style = ShapeStyle(shape.get());
      InlinePicture picture;
      picture.size = {std::clamp(base::ClampRound(ShapeUnit(style["width"])), 0, 8192),
                      std::clamp(base::ClampRound(ShapeUnit(style["height"])), 0, 8192)};
      if (picture.size.IsEmpty()) continue;
      (package.Type(image->second.target) == "image/svg+xml" ? picture.svg_part : picture.part) = image->second.target;
      page.header_pictures.emplace(slot, std::move(picture));
      break;
    }
  }
}

void ReadPrintPage(Package& package, const std::string& path, Node* worksheet, const SheetColors& colors,
                   WorksheetStyles::PrintPage& page) {
  auto* setup = worksheet->First(S, "pageSetup");
  auto* options = worksheet->First(S, "printOptions");
  auto dpi = [&](std::string_view axis) {
    unsigned value;
    return base::StringToUint(Attr(setup, axis), &value) && value > 0 && value <= 9600 ? int(value) : 96;
  };
  page.dpi = {dpi("horizontalDpi"), dpi("verticalDpi")};
  const auto comments = Attr(setup, "cellComments");
  using Comments = WorksheetStyles::PrintPage::Comments;
  if (comments == "asDisplayed") page.comments = Comments::kAsDisplayed;
  else if (comments == "atEnd") page.comments = Comments::kAtEnd;
  const auto errors = Attr(setup, "errors");
  using Errors = WorksheetStyles::PrintPage::Errors;
  if (errors == "blank") page.errors = Errors::kBlank;
  else if (errors == "dash") page.errors = Errors::kDash;
  else if (errors == "NA") page.errors = Errors::kNA;
  page.black_and_white = SheetFlag(setup, "blackAndWhite");
  page.draft = SheetFlag(setup, "draft");
  page.center_horizontal = SheetFlag(options, "horizontalCentered");
  page.center_vertical = SheetFlag(options, "verticalCentered");
  page.headings = SheetFlag(options, "headings");
  page.gridlines = SheetFlag(options, "gridLines") && SheetFlag(options, "gridLinesSet", true);
  page.fit = SheetFlag(First(worksheet->First(S, "sheetPr"), S, "pageSetUpPr"), "fitToPage");
  page.fit_width = Units(Attr(setup, "fitToWidth"), 1, 1, 0, 65535);
  page.fit_height = Units(Attr(setup, "fitToHeight"), 1, 1, 0, 65535);
  // MS-OI29500 2.1.589: Excel ignores brk@min/max and uses a full-axis break.
  auto read_breaks = [&](const char* tag, int limit, int base, std::set<int>& breaks) {
    if (auto* list = worksheet->First(S, tag)) for (auto* brk : list->All(S, "brk")) {
      int id;
      if (SheetFlag(brk, "man") && base::StringToInt(brk->Attr("id"), &id) && id > 0 && id < limit)
        breaks.insert(id + base);
    }
  };
  if (!page.fit) {
    read_breaks("rowBreaks", 1048576, 1, page.row_breaks);
    read_breaks("colBreaks", 16384, 0, page.column_breaks);
  }
  const int paper = Units(Attr(setup, "paperSize"), 1, 1, 1, 256);
  // MS-OI29500 2.1.638 specifies the unrotated device form independently of orientation.
  auto inch = [](double w, double h) { return gfx::Size(base::ClampRound(w * 96), base::ClampRound(h * 96)); };
  auto mm = [&](double w, double h) { return inch(w / 25.4, h / 25.4); };
  switch (paper) {
    case 1: case 2: case 18: case 54: page.paper = inch(8.5, 11); break;
    case 3: case 17: page.paper = inch(11, 17); break;
    case 4: page.paper = inch(17, 11); break;
    case 5: page.paper = inch(8.5, 14); break;
    case 6: page.paper = inch(5.5, 8.5); break;
    case 7: page.paper = inch(7.25, 10.5); break;
    case 8: case 67: page.paper = mm(297, 420); break;
    case 9: case 10: case 55: page.paper = mm(210, 297); break;
    case 11: case 61: page.paper = mm(148, 210); break;
    case 12: page.paper = mm(250, 354); break;
    case 13: case 62: page.paper = mm(182, 257); break;
    case 14: case 41: page.paper = inch(8.5, 13); break;
    case 15: page.paper = mm(215, 275); break;
    case 16: page.paper = inch(10, 14); break;
    case 19: page.paper = inch(3.875, 8.875); break;
    case 20: page.paper = inch(4.125, 9.5); break;
    case 21: page.paper = inch(4.5, 10.375); break;
    case 22: page.paper = inch(4.75, 11); break;
    case 23: page.paper = inch(5, 11.5); break;
    case 24: page.paper = inch(17, 22); break;
    case 25: page.paper = inch(22, 34); break;
    case 26: page.paper = inch(34, 44); break;
    case 27: case 100: page.paper = mm(110, 220); break;
    case 28: page.paper = mm(162, 229); break;
    case 29: case 105: page.paper = mm(324, 458); break;
    case 30: case 104: page.paper = mm(229, 324); break;
    case 31: page.paper = mm(114, 162); break;
    case 32: page.paper = mm(114, 229); break;
    case 33: case 42: page.paper = mm(250, 353); break;
    case 34: page.paper = mm(176, 250); break;
    case 35: page.paper = mm(176, 125); break;
    case 36: page.paper = mm(110, 230); break;
    case 37: page.paper = inch(3.875, 7.5); break;
    case 38: page.paper = inch(3.625, 6.5); break;
    case 39: page.paper = inch(14.875, 11); break;
    case 40: page.paper = inch(8.5, 12); break;
    case 43: page.paper = mm(100, 148); break;
    case 44: page.paper = inch(9, 11); break;
    case 45: page.paper = inch(10, 11); break;
    case 46: page.paper = inch(15, 11); break;
    case 47: page.paper = mm(220, 220); break;
    case 50: case 56: page.paper = inch(9.5, 12); break;
    case 51: page.paper = inch(9.5, 15); break;
    case 52: page.paper = inch(11.69, 18); break;
    case 53: page.paper = inch(9.27, 12.69); break;
    case 57: page.paper = mm(227, 356); break;
    case 58: page.paper = mm(305, 487); break;
    case 59: page.paper = inch(8.5, 12.69); break;
    case 60: page.paper = mm(210, 330); break;
    case 63: case 68: page.paper = mm(322, 445); break;
    case 64: page.paper = mm(174, 235); break;
    case 65: page.paper = mm(201, 276); break;
    case 66: page.paper = mm(420, 594); break;
    case 69: page.paper = mm(200, 148); break;
    case 70: page.paper = mm(105, 148); break;
    case 71: page.paper = mm(240, 332); break;
    case 72: page.paper = mm(216, 277); break;
    case 73: page.paper = mm(120, 235); break;
    case 74: page.paper = mm(90, 205); break;
    case 75: page.paper = inch(11, 8.5); break;
    case 76: page.paper = mm(420, 297); break;
    case 77: page.paper = mm(297, 210); break;
    case 78: page.paper = mm(210, 148); break;
    case 79: page.paper = mm(364, 257); break;
    case 80: page.paper = mm(257, 182); break;
    case 81: page.paper = mm(148, 100); break;
    case 82: page.paper = mm(148, 200); break;
    case 83: page.paper = mm(148, 105); break;
    case 84: page.paper = mm(332, 240); break;
    case 85: page.paper = mm(277, 216); break;
    case 86: page.paper = mm(235, 120); break;
    case 87: page.paper = mm(205, 90); break;
    case 88: page.paper = mm(128, 182); break;
    case 89: page.paper = mm(182, 128); break;
    case 90: page.paper = inch(12, 11); break;
    case 91: page.paper = mm(105, 235); break;
    case 92: page.paper = mm(235, 105); break;
    case 93: page.paper = mm(146, 215); break;
    case 94: case 95: page.paper = mm(97, 151); break;
    case 96: page.paper = mm(102, 165); break;
    case 97: page.paper = mm(102, 176); break;
    case 98: page.paper = mm(125, 176); break;
    case 99: page.paper = mm(110, 208); break;
    case 101: page.paper = mm(120, 230); break;
    case 102: page.paper = mm(160, 230); break;
    case 103: page.paper = mm(120, 309); break;
    case 106: page.paper = mm(215, 146); break;
    case 107: page.paper = mm(151, 97); break;
    case 108: page.paper = mm(151, 97); break;
    case 109: page.paper = mm(165, 102); break;
    case 110: page.paper = mm(176, 102); break;
    case 111: page.paper = mm(176, 125); break;
    case 112: page.paper = mm(208, 110); break;
    case 113: page.paper = mm(220, 110); break;
    case 114: page.paper = mm(230, 120); break;
    case 115: page.paper = mm(230, 160); break;
    case 116: page.paper = mm(309, 120); break;
    case 117: page.paper = mm(324, 229); break;
    case 118: page.paper = mm(458, 324); break;
  }
  if (Attr(setup, "orientation") == "landscape") page.paper = {page.paper.height(), page.paper.width()};
  auto* margins = worksheet->First(S, "pageMargins");
  auto margin = [&](const char* side, int fallback, int extent) {
    auto inches = ParseSheetNumber(Attr(margins, side));
    return inches ? base::ClampRound(std::clamp(*inches * 96., 0., extent * .49)) : fallback;
  };
  page.margins = gfx::Insets::TLBR(margin("top", 72, page.paper.height()), margin("left", 67, page.paper.width()),
                                   margin("bottom", 72, page.paper.height()), margin("right", 67, page.paper.width()));
  page.header_margin = margin("header", 29, page.paper.height());
  page.footer_margin = margin("footer", 29, page.paper.height());
  page.over_then_down = Attr(setup, "pageOrder") == "overThenDown";
  if (SheetFlag(setup, "useFirstPageNumber"))
    page.first_number = Units(Attr(setup, "firstPageNumber"), 1, 1, 0, 65535);
  if (auto* hf = worksheet->First(S, "headerFooter")) {
    page.align_margins = SheetFlag(hf, "alignWithMargins", true);
    page.scale_header = SheetFlag(hf, "scaleWithDoc", true);
    page.different_first = SheetFlag(hf, "differentFirst");
    page.different_even = SheetFlag(hf, "differentOddEven");
    size_t i = 0;
    for (std::string prefix : {"odd", "even", "first"}) {
      auto& pair = page.head_foot[i++];
      if (auto* h = hf->First(S, prefix + "Header")) pair.header = HeaderFooterText(h, colors);
      if (auto* f = hf->First(S, prefix + "Footer")) pair.footer = HeaderFooterText(f, colors);
    }
  }
  ReadPrintPictures(package, path, worksheet->First(S, "legacyDrawingHF"), page);
  page.scale = Units(Attr(setup, "scale"), 1, 100, 10, 400);
}


std::optional<SheetCommand::RangeArgument> FixedRange(std::string_view ref, size_t sheet) {
  auto source = ReferenceRange(ref, sheet);
  if (!source || !source->first.fixed_row || !source->first.fixed_column ||
      !source->last.fixed_row || !source->last.fixed_column) return {};
  auto range = source->Resolve({}, {});
  return range ? std::optional(SheetCommand::RangeArgument{sheet, *range}) : std::nullopt;
}

void ReadSparklines(Node* worksheet, const OfficeDocument& doc, size_t section, const SheetColors& colors,
                    WorksheetStyles& styles) {
  const auto ns = Ns::kSheet2010;
  auto* extensions = worksheet->First(S, "extLst");
  if (!extensions) return;
  size_t points = 0;
  for (auto* ext : extensions->All(S, "ext")) {
    auto* groups = ext->First(ns, "sparklineGroups");
    if (!groups) continue;
    for (auto* node : groups->All(ns, "sparklineGroup")) {
      auto* items = node->First(ns, "sparklines");
      if (!items) continue;
      WorksheetStyles::SparklineGroup group;
      const auto type = node->Attr("type");
      if (type == "column") group.type = group.kColumn;
      else if (type == "stacked") group.type = group.kWinLoss;
      else if (!type.empty() && type != "line") continue;
      auto color = [&](const char* name, uint32_t& value) { if (auto c = colors(node->First(ns, name))) value = *c; };
      color("colorSeries", group.series_color);
      color("colorNegative", group.negative_color);
      color("colorMarkers", group.marker_color);
      color("colorAxis", group.axis_color);
      auto marker = [&](const char* flag, const char* tag) -> std::optional<uint32_t> {
        if (!SheetFlag(node, flag)) return {};
        return colors(node->First(ns, tag)).value_or(group.marker_color);
      };
      group.first_color = marker("first", "colorFirst");
      group.last_color = marker("last", "colorLast");
      group.high_color = marker("high", "colorHigh");
      group.low_color = marker("low", "colorLow");
      group.hidden = SheetFlag(node, "displayHidden");
      group.rtl = SheetFlag(node, "rightToLeft");
      group.negative = SheetFlag(node, "negative");
      group.markers = SheetFlag(node, "markers");
      group.axis = SheetFlag(node, "displayXAxis");
      group.blanks = node->Attr("displayEmptyCellsAs");
      if (group.blanks.empty()) group.blanks = "zero";
      group.group_min = node->Attr("minAxisType") == "group";
      group.group_max = node->Attr("maxAxisType") == "group";
      if (node->Attr("minAxisType") == "custom") group.minimum = ParseSheetNumber(node->Attr("manualMin"));
      if (node->Attr("maxAxisType") == "custom") group.maximum = ParseSheetNumber(node->Attr("manualMax"));
      auto resolve_source = [&](Node* formula) -> std::optional<WorksheetStyles::SparklineGroup::Member> {
        const std::string expression = Value(formula);
        std::string_view ref = expression;
        size_t sheet = section;
        if (!ResolveSheetQualifier(ref, doc, sheet)) return {};
        std::optional<CellRange> range;
        if (auto coords = ReferenceRange(ref, sheet)) range = CellRange{coords->first.address, coords->last.address};
        else if (auto named = doc.DefinedRange(sheet, ref)) { sheet = named->sheet; range = named->cells; }
        if (!range || !range->IsValid() || (range->Width() > 1 && range->Height() > 1) ||
            range->CellCount() > int64_t(4 * kMaxDocumentBlocks - points)) return {};
        return WorksheetStyles::SparklineGroup::Member{sheet, *range};
      };
      if (SheetFlag(node, "dateAxis")) {
        group.dates = resolve_source(node->First(Ns::kExcel2006, "f"));
        if (group.dates) points += group.dates->range.CellCount();
      }
      for (auto* item : items->All(ns, "sparkline")) {
        auto dest = CellBoundReference::Parse(Value(item->First(Ns::kExcel2006, "sqref")));
        auto source = resolve_source(item->First(Ns::kExcel2006, "f"));
        if (!dest || !source) continue;
        if (!styles.sparklines.emplace(dest->address, std::pair(styles.sparkline_groups.size(), group.members.size())).second) continue;
        points += source->range.CellCount();
        group.members.push_back(*source);
      }
      if (!group.members.empty()) styles.sparkline_groups.push_back(std::move(group));
    }
  }
}

void ReadCellHyperlinks(Model& model, Node* worksheet, const std::string& path, size_t section,
                        WorksheetStyles& styles) {
  auto* list = worksheet->First(S, "hyperlinks");
  if (!list) return;
  Relationships relations;
  if (!model.package->ReadLinks(path, relations)) return;
  for (auto* node : list->All(S, "hyperlink")) {
    auto source = ReferenceRange(node->Attr("ref"), section);
    auto range = source ? source->Resolve({}, {}) : std::nullopt;
    if (!range) continue;
    WorksheetStyles::Hyperlink link{*range};
    link.tooltip = DecodeSheetString(node->Attr("tooltip"));
    auto location = node->Attr("location");
    const auto id = node->Attr("id", Ns::kOfficeRel);
    if (!id.empty()) {
      auto rel = relations.find(id);
      if (rel == relations.end() || !rel->second.type.ends_with("/hyperlink")) continue;
      if (rel->second.target.starts_with('#')) location = rel->second.target.substr(1);
      else if (rel->second.external) link.external = ExternalOfficeLink(rel->second.target, location);
      else continue;
      if (!rel->second.target.starts_with('#') && link.external.empty()) continue;
    }
    if (link.external.empty()) {
      if (!ResolveCellLink(location, *model.doc, section, link)) continue;
    }
    if (range->first == range->last) styles.cell_links.try_emplace(range->first, std::move(link));
    else styles.range_links.push_back(std::move(link));
  }
}

std::vector<CellRange> ReadPrintAreas(std::string_view expression, size_t scope, const OfficeDocument& doc) {
  std::vector<CellRange> areas;
  while (!expression.empty()) {
    auto ref = NextPrintReference(expression);
    size_t sheet = scope;
    if (!ResolveSheetQualifier(ref, doc, sheet) || sheet != scope) continue;
    if (auto range = FixedRange(ref, scope)) {
      areas.push_back(range->cells);
    } else {
      // Excel also accepts whole-row and whole-column areas.
      auto titles = ReadPrintTitles(ref, scope, doc);
      if (titles.rows.second)
        areas.push_back({{titles.rows.first, 0}, {titles.rows.second - 1, 16383}});
      else if (titles.columns.second)
        areas.push_back({{1, titles.columns.first}, {1048576, titles.columns.second - 1}});
    }
  }
  return areas;
}

bool ReadValidationCriteria(Node* item, const OfficeDocument& doc, size_t sheet, CellValidation& rule) {
  const auto& sheet_name = doc.sections[sheet];
  const bool date1904 = doc.date1904;
  auto type = item->Attr("type");
  auto formula_text = [&](std::string_view name) {
    if (item->Is(Ns::kSheet2010, "dataValidation"))
      return Value(First(item->First(Ns::kSheet2010, name), Ns::kExcel2006, "f"));
    return Value(item->First(S, name));
  };
  auto formula = formula_text("formula1");
  if (type == "list") rule.list_formula = formula;
  auto local_reference = [&](std::string_view ref) -> std::optional<std::string_view> {
    if (ref.starts_with('=')) ref.remove_prefix(1);
    if (auto bang = ref.rfind('!'); bang != ref.npos) {
      auto name = std::string(ref.substr(0, bang));
      if (name.size() >= 2 && name.front() == '\'' && name.back() == '\'') {
        name = name.substr(1, name.size() - 2);
        base::ReplaceSubstringsAfterOffset(&name, 0, "''", "'");
      }
      if (base::i18n::FoldCase(DecodeSheetString(name)) != base::i18n::FoldCase(sheet_name)) return {};
      ref.remove_prefix(bang + 1);
    }
    return ref;
  };
  if (type == "custom") {
    auto expr = base::TrimWhitespaceASCII(std::string_view(formula), base::TRIM_ALL);
    if (expr.starts_with('=')) expr.remove_prefix(1);
    if (!ParseCellArithmetic(expr, doc, sheet, true, rule.ranges.front().first)) return false;
    rule.type = CellValidation::Type::kCustom;
    rule.custom_expression = expr;
  } else if (type == "list" && formula.size() >= 2 && formula.front() == '"' && formula.back() == '"') {
    const auto quoted = std::string_view(formula).substr(1, formula.size() - 2);
    std::string values;
    bool literal = true;
    for (size_t i = 0; i < quoted.size(); ++i) {
      if (quoted[i] == '"' && (i + 1 >= quoted.size() || quoted[++i] != '"')) {
        literal = false;
        break;
      }
      values.push_back(quoted[i]);
    }
    if (!literal) return false;
    for (auto value : base::SplitStringPiece(values, ",", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL))
      rule.choices.push_back(DecodeSheetString(value));
  } else if (type == "list") {
    auto expression = base::TrimWhitespaceASCII(std::string_view(formula), base::TRIM_ALL);
    if (expression.starts_with('=')) expression.remove_prefix(1);
    auto dynamic_source = [&] {
      auto parsed = ParseCellArithmetic(expression, doc, sheet, true, rule.ranges.front().first);
      if (!parsed) return false;
      const SheetCommand* node = &*parsed;
      while (node->operation == Aggregate::kArithmetic && node->arguments.size() == 1) {
        auto* nested = std::get_if<SheetCommand::Subexpression>(&node->arguments.front());
        if (!nested) break;
        node = nested->get();
      }
      const bool direct = node->operation == Aggregate::kArithmetic && node->arguments.size() == 1 &&
                          std::holds_alternative<SheetCommand::RangeArgument>(node->arguments.front());
      if (!direct && node->operation != Aggregate::kRange && node->operation != Aggregate::kOffset && node->operation != Aggregate::kIndirect && node->operation != Aggregate::kIndex &&
          node->operation != Aggregate::kXLookup) return false;
      rule.list_formula_sheet = sheet;
      return true;
    };
    std::string_view ref = expression;
    size_t source = sheet;
    auto named = doc.TableRange(ref);
    if (!named) {
      if (ref == "#REF!" || ref == "=#REF!" || ref.ends_with("!#REF!")) { rule.broken_list_source = true; return true; }
      if (!ResolveSheetQualifier(ref, doc, source)) return dynamic_source();
      const auto folded = base::i18n::FoldCase(DecodeSheetString(ref));
      auto scope = doc.defined_ranges.contains({source, folded}) ? source : SIZE_MAX;
      if (ref == "#REF!" || doc.broken_range_names.contains({scope, folded})) {
        rule.broken_list_source = true;
        return true;
      }
      if (doc.defined_ranges.contains({scope, folded}) && !doc.defined_ranges.at({scope, folded}))
        return dynamic_source();
      rule.list_source = ReferenceRange(ref, source);
      if (!rule.list_source) named = doc.DefinedRange(source, ref);
    }
    if (named)
      rule.list_source = CellValidation::ListSource{named->sheet, {named->cells.first, true, true},
                                                   {named->cells.last, true, true}};
    if (!rule.list_source) {
      // A missing defined name still describes a list validation. Preserve its
      // alerts and dropdown even though there are no choices to enumerate.
      const auto name_char = [](char c) {
        return base::IsAsciiAlpha(c) || c == '_' || c == '\\' || static_cast<unsigned char>(c) >= 128;
      };
      if (ref.empty() || !name_char(ref.front()) ||
          !std::ranges::all_of(ref, [&](char c) { return name_char(c) || base::IsAsciiDigit(c) || c == '.'; }))
        return dynamic_source();
      rule.broken_list_source = true;
      return true;
    }
    const auto& source_ref = *rule.list_source;
    if (source_ref.first.address.row != source_ref.last.address.row &&
        source_ref.first.address.column != source_ref.last.address.column) return false;
  } else if (type == "whole" || type == "decimal" || type == "textLength" || type == "date" || type == "time") {
    rule.type = type == "whole" ? CellValidation::Type::kWhole :
                type == "decimal" ? CellValidation::Type::kDecimal :
                type == "date" ? CellValidation::Type::kDate :
                type == "time" ? CellValidation::Type::kTime : CellValidation::Type::kTextLength;
    auto bound = [&](std::string_view text, std::optional<CellBoundReference>& ref, std::string& expression) {
      if (auto local = local_reference(base::TrimWhitespaceASCII(text, base::TRIM_ALL)))
        ref = CellBoundReference::Parse(*local);
      if (ref) return std::optional(0.);
      if (auto number = ParseSheetNumber(text)) return number;
      auto literal = text;
      if (literal.size() >= 2 && literal.front() == '"' && literal.back() == '"') literal = literal.substr(1, literal.size() - 2);
      if (auto serial = rule.TemporalValue(literal, date1904)) return serial;
      text = base::TrimWhitespaceASCII(text, base::TRIM_ALL);
      if (text.starts_with('=')) text.remove_prefix(1);
      if (!ParseCellArithmetic(text, doc, sheet, true, rule.ranges.front().first)) return std::optional<double>{};
      expression = text;
      return std::optional(0.);
    };
    auto number = bound(formula, rule.first_ref, rule.lower_expression);
    if (!number) return false;
    rule.first = *number;
    rule.comparison = item->Attr("operator");
    if (rule.comparison.empty()) rule.comparison = "between";
    if (rule.comparison == "between" || rule.comparison == "notBetween") {
      auto other = bound(formula_text("formula2"), rule.second_ref, rule.upper_expression);
      if (!other) return false;
      rule.second = *other;
    }
  } else return false;
  return true;
}

void ReadEditableRanges(Node* worksheet, WorksheetStyles& styles, const std::set<std::u16string>& grants) {
  std::map<std::u16string, Node*> ranges;
  auto collect = [&](Node* list, Ns ns) {
    if (!list) return;
    for (auto* item : list->All(ns, "protectedRange")) {
      auto key = base::i18n::FoldCase(DecodeSheetString(item->Attr("name")));
      if (!key.empty()) ranges[std::move(key)] = item;
    }
  };
  collect(worksheet->First(S, "protectedRanges"), S);
  if (auto* list = worksheet->First(S, "extLst")) {
    for (auto* ext : list->All(S, "ext"))
      collect(ext->First(Ns::kSheet2010, "protectedRanges"), Ns::kSheet2010);
  }
  std::vector<CellRange> areas;
  for (const auto& [name, item] : ranges) {
    WorksheetStyles::RangePassword verifier;
    auto has = [&](std::string_view attr) { return std::ranges::any_of(item->attrs, [&](const Attribute& a) {
      return a.uri.empty() && a.name == attr;
    }); };
    const auto legacy = item->Attr("password");
    verifier.algorithm = item->Attr("algorithmName");
    const bool hashed = has("algorithmName") || has("hashValue") ||
                        has("saltValue") || has("spinCount");
    if (hashed) {
      if (has("password") || verifier.algorithm.empty() ||
          !base::Base64Decode(item->Attr("hashValue"), &verifier.digest) || verifier.digest.empty() ||
          !has("saltValue") || !base::Base64Decode(item->Attr("saltValue"), &verifier.salt) ||
          verifier.salt.size() > 65536 || !base::StringToUint(item->Attr("spinCount"), &verifier.spins) ||
          verifier.spins > 10000000) continue;
    } else if (has("password") && legacy != "0000") {
      unsigned code;
      if (legacy.size() != 4 || !base::HexStringToUInt(legacy, &code)) continue;
      verifier.legacy = code;
    } else if (has("securityDescriptor") || item->First(S, "securityDescriptor")) continue;
    std::vector<CellRange> protected_areas;
    auto refs = item->Is(S, "protectedRange") ? item->Attr("sqref") : Value(item->First(Ns::kExcel2006, "sqref"));
    for (auto ref : base::SplitStringPiece(refs, base::kWhitespaceASCII, base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
      auto bounds = ReferenceRange(ref, 0);
      if (!bounds) continue;
      CellRange area{bounds->first.address, bounds->last.address};
      if (area.IsValid()) (hashed || verifier.legacy ? protected_areas : areas).push_back(area);
    }
    if (!protected_areas.empty()) styles.password_ranges.emplace(name, WorksheetStyles::PasswordRange{
        WorksheetStyles::ConditionalRanges(std::move(protected_areas)), std::move(verifier), grants.contains(name)});
  }
  if (!areas.empty()) styles.editable_ranges.emplace(std::move(areas));
}

void ReadValidations(Node* worksheet, WorksheetStyles& styles, const OfficeDocument& doc, size_t sheet) {
  std::vector<Node*> items;
  bool disable_prompts = false;
  auto append = [&](Node* rules, Ns ns) {
    if (!rules) return;
    disable_prompts |= SheetFlag(rules, "disablePrompts");
    for (auto* item : rules->All(ns, "dataValidation")) items.push_back(item);
  };
  // Validation() picks the first matching rule. Prefer the extended rule
  // when a file also contains a base-format fallback for the same cells.
  if (auto* list = worksheet->First(S, "extLst")) {
    for (auto* ext : list->All(S, "ext"))
      append(ext->First(Ns::kSheet2010, "dataValidations"), Ns::kSheet2010);
  }
  append(worksheet->First(S, "dataValidations"), S);
  for (auto* item : items) {
    CellValidation rule;
    rule.type_name = item->Attr("type");
    if (rule.type_name.empty() || rule.type_name == "none") rule.type_name = "any";
    rule.show_error = SheetFlag(item, "showErrorMessage");
    if (!disable_prompts && SheetFlag(item, "showInputMessage")) {
      rule.prompt = DecodeSheetString(item->Attr("promptTitle"));
      auto body = DecodeSheetString(item->Attr("prompt"));
      if (!rule.prompt.empty() && !body.empty()) rule.prompt += u"\n";
      rule.prompt += body;
    }
    auto refs = item->Is(Ns::kSheet2010, "dataValidation") ?
        Value(item->First(Ns::kExcel2006, "sqref")) : item->Attr("sqref");
    std::erase(refs, '$');
    for (auto ref : base::SplitStringPiece(refs, base::kWhitespaceASCII, base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY))
      if (auto range = CellRange::Parse(ref)) rule.ranges.push_back(*range);
    if (rule.ranges.empty()) continue;
    if (!ReadValidationCriteria(item, doc, sheet, rule)) {
      constexpr std::string_view types[] = {"any", "list", "whole", "decimal", "textLength", "date", "time", "custom"};
      if (!std::ranges::contains(types, rule.type_name)) rule.type_name = "unknown";
      rule.type = CellValidation::Type::kAny;
      rule.show_error = false;
    }
    rule.show_list = rule.type == CellValidation::Type::kList && !SheetFlag(item, "showDropDown");
    auto alert = item->Attr("errorStyle");
    if (alert == "warning") rule.alert = CellValidation::Alert::kWarning;
    if (alert == "information") rule.alert = CellValidation::Alert::kInformation;
    rule.allow_blank = SheetFlag(item, "allowBlank");
    rule.message = DecodeSheetString(item->Attr("error"));
    rule.title = DecodeSheetString(item->Attr("errorTitle"));
    styles.validations.push_back(std::move(rule));
  }
}

void ReadConditionalFormats(Node* worksheet, WorksheetStyles& styles, const OfficeDocument& doc, size_t sheet, const SheetColors& rgb) {
  FillBrushCache brushes;
  const size_t style_count = doc.differential_styles.size();
  constexpr auto x14 = Ns::kSheet2010;
  constexpr auto xm = Ns::kExcel2006;
  auto groups = worksheet->All(S, "conditionalFormatting");
  std::set<std::string> linked_ids;
  for (auto* group : groups) for (auto* rule : group->All(S, "cfRule")) {
    if (auto* list = rule->First(S, "extLst")) for (auto* ext : list->All(S, "ext"))
      if (auto* id = ext->First(x14, "id")) linked_ids.insert(base::ToLowerASCII(Value(id)));
  }
  std::map<std::string, Node*> extensions;
  if (auto* exts = worksheet->First(S, "extLst")) for (auto* ext : exts->All(S, "ext")) {
    auto* list = ext->First(x14, "conditionalFormattings");
    if (!list) continue;
    for (auto* group : list->All(x14, "conditionalFormatting")) {
      bool standalone = false;
      for (auto* rule : group->All(x14, "cfRule")) {
        const auto type = rule->Attr("type");
        const auto id = base::ToLowerASCII(rule->Attr("id"));
        standalone |= !rule->Attr("priority").empty();
        if (type != "dataBar" && type != "iconSet" && type != "colorScale") continue;
        auto* options = rule->First(x14, type);
        if (!options) continue;
        if (rule->Attr("priority").empty() && type != "colorScale" && linked_ids.contains(id)) extensions.emplace(id, options);
      }
      if (standalone) groups.push_back(group);
    }
  }
  for (auto* group : groups) {
    const bool extension = group->Is(x14, "conditionalFormatting");
    auto refs = extension ? Value(group->First(xm, "sqref")) : group->Attr("sqref");
    std::erase(refs, '$');
    std::vector<CellRange> ranges;
    for (auto ref : base::SplitStringPiece(refs, base::kWhitespaceASCII, base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY))
      if (auto range = CellRange::Parse(ref)) ranges.push_back(*range);
    if (ranges.empty()) continue;
    const auto origin = ranges.front().first;
    size_t group_index = styles.conditional_ranges.size();
    styles.conditional_ranges.emplace_back(std::move(ranges));
    for (auto* rule : group->All(extension ? x14 : S, "cfRule")) {
      const auto type = rule->Attr("type");
      ConditionalCellRule condition{};
      if (!base::StringToInt(rule->Attr("priority"), &condition.priority) || condition.priority < 1) continue;
      size_t id;
      if (extension) {
        if (auto* dxf = rule->First(x14, "dxf"))
          condition.inline_style = std::make_shared<DifferentialStyle>(ReadDifferentialStyle(dxf, rgb, brushes));
      } else if (base::StringToSizeT(rule->Attr("dxfId"), &id) && id < style_count) condition.style = id;
      auto formulas = rule->All(extension ? xm : S, extension ? "f" : "formula");
      const bool explainable = type == "expression" || type == "cellIs" || type == "duplicateValues" || type == "uniqueValues";
      const bool stop_if_true = SheetFlag(rule, "stopIfTrue");
      {
        auto& info = styles.conditional_formats.emplace_back(WorksheetStyles::ConditionalFormatInfo{
            group_index, condition.priority, stop_if_true, false, type, rule->Attr("operator")});
        const auto* style = condition.inline_style.get();
        if (!style && condition.style) style = &doc.differential_styles[*condition.style];
        if (style) {
          info.fill = style->fill;
          info.color = style->foreground;
        }
        if (explainable)
          for (const auto* node : formulas) info.formulas.push_back(node->Value());
      }

      auto formula = [&](size_t i, std::string& out, Calculation* literal = nullptr) {
        if (i >= formulas.size()) return false;
        auto raw = formulas[i]->Value();
        auto expr = base::TrimWhitespaceASCII(std::string_view(raw), base::TRIM_ALL);
        if (expr.starts_with('=')) expr.remove_prefix(1);
        auto parsed = ParseCellArithmetic(expr, doc, sheet, true, origin);
        if (!parsed) return false;
        if (literal) {
          // ROW(A1) can fold to a number at import and still shift when applied to another cell.
          if (auto number = ParseSheetNumber(expr)) *literal = FormulaResult{*number};
          else if (base::EqualsCaseInsensitiveASCII(expr, "TRUE")) *literal = FormulaResult{true};
          else if (base::EqualsCaseInsensitiveASCII(expr, "FALSE")) *literal = FormulaResult{false};
          else if (expr.starts_with('"') && parsed->arguments.size() == 1) {
            if (auto* text = std::get_if<std::string>(&parsed->arguments.front()))
              *literal = FormulaResult{base::UTF8ToUTF16(*text)};
          }
        }
        out = expr;
        return true;
      };
      if (type == "timePeriod") {
        constexpr std::array<std::string_view, 10> periods{"today", "yesterday", "tomorrow", "last7Days", "lastWeek",
            "thisWeek", "nextWeek", "lastMonth", "thisMonth", "nextMonth"};
        auto period = rule->Attr("timePeriod");
        if (std::ranges::contains(periods, period)) condition.time_period = std::move(period);
        else if (!formula(0, condition.expression)) continue;
      } else if (type == "expression") {
        if (!formula(0, condition.expression)) continue;
      } else if (type == "cellIs") {
        condition.comparison = rule->Attr("operator");
        if (!formula(0, condition.first, &condition.literal_thresholds[0])) continue;
        if ((condition.comparison == "between" || condition.comparison == "notBetween") &&
            !formula(1, condition.second, &condition.literal_thresholds[1])) continue;
      } else if (extension && !formulas.empty() &&
                 (type == "containsText" || type == "notContainsText" || type == "beginsWith" || type == "endsWith" ||
                  type == "containsBlanks" || type == "notContainsBlanks" || type == "containsErrors" || type == "notContainsErrors")) {
        if (!formula(0, condition.expression)) continue;
      } else if (type == "containsText" || type == "notContainsText" || type == "beginsWith" || type == "endsWith") {
        condition.comparison = type;
        const auto it = std::ranges::find_if(rule->attrs, [](const Attribute& a) { return a.name == "text" && a.uri.empty(); });
        if (it != rule->attrs.end()) condition.SetMatchText(DecodeSheetString(it->value));
        else if (!formula(0, condition.expression)) continue;
      } else if (type == "containsBlanks" || type == "notContainsBlanks") {
        condition.contains_blanks = type == "containsBlanks";
      } else if (type == "containsErrors" || type == "notContainsErrors") {
        condition.contains_errors = type == "containsErrors";
      } else if (type == "duplicateValues" || type == "uniqueValues") {
        condition.frequency = type == "duplicateValues" ? ConditionalCellRule::Frequency::kDuplicate :
                                                         ConditionalCellRule::Frequency::kUnique;
      } else if (type == "top10") {
        condition.percent = SheetFlag(rule, "percent");
        if (!base::StringToInt(rule->Attr("rank"), &condition.rank) ||
            condition.rank < (condition.percent ? 0 : 1) || condition.rank > (condition.percent ? 100 : 1000)) continue;
        condition.statistic = SheetFlag(rule, "bottom") ? ConditionalCellRule::Statistic::kBottom :
                                                         ConditionalCellRule::Statistic::kTop;
      } else if (type == "aboveAverage") {
        condition.statistic = SheetFlag(rule, "aboveAverage", true) ? ConditionalCellRule::Statistic::kAbove :
                                                                     ConditionalCellRule::Statistic::kBelow;
        condition.include_equal = SheetFlag(rule, "equalAverage");
        const auto deviation = rule->Attr("stdDev");
        if (!deviation.empty() && (!base::StringToInt(deviation, &condition.deviations) ||
            condition.deviations < 0 || condition.deviations > 3)) continue;
      } else if (type == "colorScale" || type == "dataBar" || type == "iconSet") {
        condition.data_bar = type == "dataBar";
        auto* scale = rule->First(extension ? x14 : S, type);
        if (!scale) continue;
        Node* extended = extension ? scale : nullptr;
        if (auto* list = rule->First(S, "extLst")) for (auto* ext : list->All(S, "ext")) {
          auto it = extensions.find(base::ToLowerASCII(Value(ext->First(x14, "id"))));
          if (it != extensions.end() && it->second->Is(x14, type)) { extended = it->second; break; }
        }
        if (extension && !formulas.empty() && !formula(0, condition.expression)) continue;
        auto colors = scale->All(extension ? x14 : S, "color");
        if (extended) scale = extended;
        auto limits = scale->All(extended ? x14 : S, "cfvo");
        if (type == "iconSet") {
          condition.icons = IconFamily(scale->Attr("iconSet"));
          if (!condition.icons) continue;
          const auto levels = IconLevels(*condition.icons);
          const bool custom = extended && SheetFlag(scale, "custom");
          if (limits.size() < 3 || limits.size() > 5 || (!custom && limits.size() != levels)) continue;
          if (custom) {
            for (auto* icon : scale->All(x14, "cfIcon")) {
              auto family = IconFamily(icon->Attr("iconSet"));
              int level;
              if (!family || !base::StringToInt(icon->Attr("iconId"), &level) ||
                  level < 0 || size_t(level) >= IconLevels(*family)) { condition.custom_icons.clear(); break; }
              condition.custom_icons.emplace_back(*family, level);
            }
            if (condition.custom_icons.size() != limits.size()) continue;
          }
          condition.show_value = SheetFlag(scale, "showValue", true);
          condition.reverse_icons = !custom && SheetFlag(scale, "reverse");
        } else if (condition.data_bar) {
          if (extended) {
            if (auto* fill = scale->First(x14, "fillColor")) colors = {fill};
            auto& options = condition.extended_bar.emplace();
            auto direction = scale->Attr("direction");
            if (direction == "leftToRight" || direction == "rightToLeft") options.rtl = direction == "rightToLeft";
            using Options = ConditionalCellRule::DataBarOptions;
            auto axis = scale->Attr("axisPosition");
            options.axis = axis == "none" ? Options::kNone : axis == "middle" ? Options::kMiddle : Options::kAutomatic;
            options.gradient = SheetFlag(scale, "gradient", true);
            options.axis_color = rgb(scale->First(x14, "axisColor"));
            if (!SheetFlag(scale, "negativeBarColorSameAsPositive"))
              options.negative = rgb(scale->First(x14, "negativeFillColor"));
            if (SheetFlag(scale, "border")) {
              options.border = rgb(scale->First(x14, "borderColor"));
              options.negative_border = SheetFlag(scale, "negativeBarBorderColorSameAsPositive", true) ?
                  options.border : rgb(scale->First(x14, "negativeBorderColor"));
            }
          }
          if (limits.size() != 2 || colors.size() != 1) continue;
          auto length = [&](const char* name, int& n) {
            const auto value = scale->Attr(name);
            return value.empty() || (base::StringToInt(value, &n) && n >= 0 && n <= 100);
          };
          if (!length("minLength", condition.min_length) || !length("maxLength", condition.max_length) ||
              condition.min_length > condition.max_length) continue;
          condition.show_value = SheetFlag(scale, "showValue", true);
        } else if (limits.size() < 2 || limits.size() > 3 || limits.size() != colors.size()) continue;
        using Stop = ConditionalCellRule::ColorStop;
        for (size_t i = 0; i < limits.size(); ++i) {
          auto color = condition.icons ? std::optional<uint32_t>(0) : rgb(colors[condition.data_bar ? 0 : i]);
          if (!color) break;
          auto kind = limits[i]->Attr("type");
          Stop stop{Stop::kNumber, 0, *color};
          stop.inclusive = SheetFlag(limits[i], "gte", true);
          if (extended && condition.icons && !i) {
            condition.scale.push_back(stop);
            continue;
          }
          auto raw = extended ? Value(limits[i]->First(xm, "f")) : limits[i]->Attr("val");
          if (condition.extended_bar && raw.empty()) raw = "0";
          if (condition.extended_bar && kind == "autoMin") stop.type = Stop::kAutoMin;
          else if (condition.extended_bar && kind == "autoMax") stop.type = Stop::kAutoMax;
          else if (kind == "min") stop.type = Stop::kMin;
          else if (kind == "max") stop.type = Stop::kMax;
          else if (kind == "formula") {
            auto expression = base::TrimWhitespaceASCII(std::string_view(raw), base::TRIM_ALL);
            if (expression.starts_with('=')) expression.remove_prefix(1);
            stop.formula = ParseCellArithmetic(expression, doc, sheet, true, origin);
            if (!stop.formula) break;
            stop.type = Stop::kFormula;
          }
          else {
            auto n = ParseSheetNumber(raw);
            if (!n) break;
            stop.value = *n;
            if (kind == "percent") stop.type = Stop::kPercent;
            else if (kind == "percentile") stop.type = Stop::kPercentile;
            else if (kind != "num") break;
            if (stop.type != Stop::kNumber && (*n < 0 || *n > 100)) break;
          }
          condition.scale.push_back(stop);
        }
        if (condition.scale.size() != limits.size()) continue;
      } else continue;
      styles.conditional_formats.back().supported = explainable;
      condition.stop = stop_if_true;
      condition.range_group = group_index;
      styles.conditions.push_back(std::move(condition));
    }
  }
  std::stable_sort(styles.conditional_formats.begin(), styles.conditional_formats.end(),
      [](const auto& a, const auto& b) { return a.priority < b.priority; });
  std::stable_sort(styles.conditions.begin(), styles.conditions.end(),
      [](const auto& a, const auto& b) { return a.priority < b.priority; });
}

void ClearSharedStringCounts(Node* table) {
  std::erase_if(table->attrs, [](const Attribute& a) {
    return a.uri.empty() && (a.name == "count" || a.name == "uniqueCount");
  });
}
Node* EnsureColumn(Node* sheet, int column) {
  Node* group = nullptr;
  Node* next = nullptr;
  Node* target = nullptr;
  for (auto* cols : sheet->All(S, "cols")) {
    group = cols;
    for (auto* col : cols->All(S, "col")) {
      int first, last;
      if (!base::StringToInt(col->Attr("min"), &first) ||
          !base::StringToInt(col->Attr("max"), &last)) return nullptr;
      if (column > last) continue;
      next = col;
      if (column < first) break;
      // Preserve style, visibility and outline attributes for both neighbours.
      if (first < column) {
        auto* left = cols->Insert(col->Clone(), col);
        left->SetAttr("max", base::NumberToString(column - 1));
      }
      if (column < last) {
        auto* right = cols->Insert(col->Clone(), col->Next());
        right->SetAttr("min", base::NumberToString(column + 1));
      }
      target = col;
      break;
    }
    if (next) break;
  }
  if (!group) group = sheet->Add("cols", sheet->First(S, "sheetData"));
  if (!target) target = group->Add("col", next);
  target->SetAttr("min", base::NumberToString(column));
  target->SetAttr("max", base::NumberToString(column));
  return target;
}

Node* EnsureRow(Node* sheet, int target) {
  auto* data = sheet->First(S, "sheetData");
  Node* next = nullptr;
  int number = 0;
  for (Node* item : data->All(S, "row")) {
    ++number;
    auto ref = item->Attr("r");
    if (!ref.empty() && !base::StringToInt(ref, &number)) return nullptr;
    if (number == target) return item;
    if (number > target) {
      next = item;
      if (ref.empty()) item->SetAttr("r", base::NumberToString(number));
      break;
    }
  }
  auto* row = data->Add("row", next);
  row->SetAttr("r", base::NumberToString(target));
  return row;
}

// Structural edits can move or remove a cell XF. Compare the affected rows
// before and after the edit so unrelated saved heights and flags survive.
using RowPaddingMap = std::map<int, RowBorderPadding>;
std::optional<RowPaddingMap> ReadBorderPadding(Node* worksheet, const OfficeDocument& doc,
                                               size_t sheet, int first, int last) {
  RowPaddingMap result;
  const auto& styles = doc.worksheet_styles[sheet];
  int r = 0;
  for (auto* row : worksheet->First(S, "sheetData")->All(S, "row")) {
    ++r;
    if (!row->Attr("r").empty() && !base::StringToInt(row->Attr("r"), &r)) return std::nullopt;
    if (r < first - 2) continue;
    if (r > last + 2) break;
    if (!row->UnpackRowChildren()) return std::nullopt;
    int column = -1;
    for (auto* cell : row->All(S, "c")) {
      ++column;
      if (!cell->Attr("r").empty()) {
        const auto address = CellAddress::Parse(cell->Attr("r"));
        if (!address) return std::nullopt;
        column = address->column;
      }
      size_t id = styles.At({r, column});
      if (!cell->Attr("s").empty() && !base::StringToSizeT(cell->Attr("s"), &id)) return std::nullopt;
      if (id >= doc.cell_styles.size()) return std::nullopt;
      IncludeCellBorders(r, doc.cell_styles[id].edges, [&](int index) -> RowBorderPadding& { return result[index]; });
    }
  }
  return result;
}

bool UpdateBorderHeights(Node* worksheet, const OfficeDocument& doc, size_t sheet, int first, int last,
                         const RowPaddingMap& before) {
  auto after = ReadBorderPadding(worksheet, doc, sheet, first, last);
  if (!after) return false;
  auto* defaults = worksheet->First(S, "sheetFormatPr");
  const double height = ParseSheetNumber(Attr(defaults, "defaultRowHeight")).value_or(15.);
  const auto padding = DefaultPadding(defaults);
  // Include rows which lost their last border.
  for (const auto& entry : before) after->try_emplace(entry.first);
  for (const auto& [r, current] : *after) {
    if (r < first - 1 || r > last + 1) continue;
    const auto it = before.find(r);
    const auto previous = it == before.end() ? RowBorderPadding{} : it->second;
    if (current == previous) continue;
    auto* row = EnsureRow(worksheet, r);
    if (!row) return false;
    auto saved = SavedPadding(row, padding);
    saved.top |= previous.top;
    saved.bottom |= previous.bottom;
    const auto old_height = ParseSheetNumber(row->Attr("ht")).value_or(height + saved.Points() - padding.Points());
    auto updated = saved;
    if (previous.top != current.top) {
      updated.top = current.top;
      row->SetAttr("thickTop", current.top ? "1" : "0");
    }
    if (previous.bottom != current.bottom) {
      updated.bottom = current.bottom;
      row->SetAttr("thickBot", current.bottom ? "1" : "0");
    }
    if (!CustomRowHeight(row) && updated.Points() != saved.Points())
      row->SetAttr("ht", base::NumberToString(std::clamp(old_height + updated.Points() - saved.Points(), 0., 409.5)));
  }
  return true;
}

Node* EnsureCellInRow(Node* row, CellAddress dest) {
  if (!row || !row->UnpackRowChildren()) return nullptr;
  Node* cell = nullptr;
  Node* next = row->First(S, "extLst");
  int column = -1;
  for (Node* item : row->All(S, "c")) {
    ++column;
    auto ref = item->Attr("r");
    if (!ref.empty()) {
      auto addr = CellAddress::Parse(ref);
      if (!addr) return nullptr;
      column = addr->column;
    }
    if (column == dest.column) { cell = item; break; }
    if (column > dest.column) {
      next = item;
      if (ref.empty()) item->SetAttr("r", CellAddress{dest.row, column}.Name());
      break;
    }
  }
  if (!cell) cell = row->Add("c", next);
  cell->SetAttr("r", dest.Name());
  return cell;
}

Node* EnsureCell(Node* sheet, CellAddress dest, Node*& row) {
  row = EnsureRow(sheet, dest.row);
  return EnsureCellInRow(row, dest);
}
}  // namespace

bool ResolveCellLink(std::string_view ref, const OfficeDocument& doc, size_t section, WorksheetStyles::Hyperlink& link) {
  if (ref.starts_with('#')) ref.remove_prefix(1);
  size_t sheet = section;
  if (!ResolveSheetQualifier(ref, doc, sheet)) return false;
  if (auto address = ReferenceRange(ref, sheet)) {
    link.destination = std::pair{sheet, address->first.address};
  } else {
    auto named = doc.DefinedRange(sheet, base::UTF16ToUTF8(DecodeSheetString(ref)));
    if (!named || doc.external_sheets.contains(named->sheet)) return false;
    link.destination = std::pair{named->sheet, named->cells.first};
  }
  return true;
}

namespace {
// Resolve the value metadata index on a cell through its rich-value record,
// structure key and relationship. Each of these indexes has a different domain.
std::map<size_t, std::string> ReadLocalImages(Package& package, const Relationships& workbook,
                                              const std::string& metadata_path, Node* metadata) {
  constexpr std::string_view rich = "http://schemas.microsoft.com/office/spreadsheetml/2017/richdata";
  constexpr std::string_view rel_ns = "http://schemas.microsoft.com/office/spreadsheetml/2022/richvaluerel";
  auto* vm = First(metadata, S, "valueMetadata");
  auto* types = First(metadata, S, "metadataTypes");
  if (!vm || !types) return {};
  auto defs = types->All(S, "metadataType");
  auto def = std::ranges::find_if(defs, [](Node* n) { return n->Attr("name") == "XLRICHVALUE"; });
  if (def == defs.end()) return {};
  const size_t type_id = def - defs.begin() + 1;
  Relationships metadata_links, data_links, images;
  if (!package.ReadLinks(metadata_path, metadata_links)) return {};
  auto target = [&](const Relationships& owner, std::string_view type) -> std::string {
    for (const auto* links : {&owner, &workbook})
      for (const auto& [id, link] : *links)
        if (!link.external && link.type == type) return link.target;
    return {};
  };
  auto data_path = target(metadata_links, "http://schemas.microsoft.com/office/2017/06/relationships/rdRichValue");
  if (data_path.empty() || !package.ReadLinks(data_path, data_links)) return {};
  auto structure_path = target(data_links, "http://schemas.microsoft.com/office/2017/06/relationships/rdRichValueStructure");
  auto rel_path = target(data_links, "http://schemas.microsoft.com/office/2022/10/relationships/richValueRel");
  if (structure_path.empty() || rel_path.empty() || !package.ReadLinks(rel_path, images)) return {};
  auto* data = package.Part(data_path);
  auto* structures = package.Part(structure_path);
  auto* relations = package.Part(rel_path);
  if (!data || data->uri != rich || data->Local() != "rvData" ||
      !structures || structures->uri != rich || structures->Local() != "rvStructures" ||
      !relations || relations->uri != rel_ns || relations->Local() != "richValueRels") return {};
  std::vector<std::string> paths;
  for (const auto& n : relations->children) if (n->uri == rel_ns && n->Local() == "rel") {
    auto found = images.find(n->Attr("id", Ns::kOfficeRel));
    paths.push_back(found != images.end() && found->second.Is("image") ? found->second.target : "");
  }
  std::vector<size_t> keys;
  for (const auto& s : structures->children) if (s->uri == rich && s->Local() == "s") {
    auto& key = keys.emplace_back(SIZE_MAX);
    if (s->Attr("t") != "_localImage") continue;
    size_t index = 0;
    for (const auto& k : s->children) if (k->uri == rich && k->Local() == "k") {
      if (k->Attr("n") == "_rvRel:LocalImageIdentifier" && k->Attr("t") == "i") key = index;
      ++index;
    }
  }
  std::vector<size_t> values;
  for (const auto& rv : data->children) if (rv->uri == rich && rv->Local() == "rv") {
    auto& image = values.emplace_back(SIZE_MAX);
    size_t s;
    if (!base::StringToSizeT(rv->Attr("s"), &s) || s >= keys.size() || keys[s] == SIZE_MAX) continue;
    size_t index = 0;
    for (const auto& v : rv->children) if (v->uri == rich && v->Local() == "v" && index++ == keys[s]) {
      size_t n;
      if (base::StringToSizeT(v->Value(), &n) && n < paths.size()) image = n;
      break;
    }
  }
  std::vector<size_t> future;
  for (auto* group : metadata->All(S, "futureMetadata")) if (group->Attr("name") == "XLRICHVALUE") {
    for (auto* bk : group->All(S, "bk")) {
      auto& value = future.emplace_back(SIZE_MAX);
      if (auto* list = bk->First(S, "extLst")) for (auto* ext : list->All(S, "ext"))
        for (const auto& rvb : ext->children) if (rvb->uri == rich && rvb->Local() == "rvb") {
          size_t n;
          if (base::StringToSizeT(rvb->Attr("i"), &n) && n < values.size()) value = values[n];
        }
    }
  }
  std::map<size_t, std::string> result;
  size_t index = 0;
  for (auto* bk : vm->All(S, "bk")) {
    ++index;  // c/@vm uses one-based indexes.
    for (auto* rc : bk->All(S, "rc")) {
      size_t type, n;
      if (base::StringToSizeT(rc->Attr("t"), &type) && type == type_id &&
          base::StringToSizeT(rc->Attr("v"), &n) && n < future.size() && future[n] < paths.size() &&
          !paths[future[n]].empty()) result.emplace(index, paths[future[n]]);
    }
  }
  return result;
}
}  // namespace

bool Model::Workbook(Node* root) {
  std::map<unsigned, std::u16string> connection_names;
  if (!doc->opening_viewport) {
    if (const auto* relationship = Related(links, "connections")) {
      auto* connections = package->Part(relationship->target);
      if (connections && connections->Is(S, "connections")) {
        for (auto* entry : connections->All(S, "connection")) {
          unsigned id;
          if (base::StringToUint(entry->Attr("id"), &id))
            connection_names.emplace(id, DecodeSheetString(entry->Attr("name")));
        }
      }
    }
  }
  std::map<size_t, std::string> local_images;
  if (auto* rel = Related(links, "sheetMetadata")) {
    auto* metadata = package->Part(rel->target);
    local_images = ReadLocalImages(*package, links, rel->target, metadata);
    auto* types = First(metadata, S, "metadataTypes");
    auto* cells = First(metadata, S, "cellMetadata");
    if (types && cells) {
      auto defs = types->All(S, "metadataType");
      std::set<std::string> dynamic_records;
      for (auto* future : metadata->All(S, "futureMetadata")) {
        if (future->Attr("name") != "XLDAPR") continue;
        size_t n = 0;
        for (auto* record : future->All(S, "bk")) {
          if (auto* extensions = record->First(S, "extLst"))
            for (auto* ext : extensions->All(S, "ext")) for (const auto& part : ext->children)
              if (part->Local() == "dynamicArrayProperties" && part->uri == "http://schemas.microsoft.com/office/spreadsheetml/2017/dynamicarray" &&
                  SheetFlag(part.get(), "fDynamic")) dynamic_records.insert(base::NumberToString(n));
          ++n;
        }
      }
      size_t index = 0;
      for (auto* block : cells->All(S, "bk")) {
        ++index;
        auto records = block->All(S, "rc");
        if (records.size() != 1) continue;
        size_t type;
        if (base::StringToSizeT(records.front()->Attr("t"), &type) && type && type <= defs.size() &&
            defs[type - 1]->Attr("name") == "XLDAPR" && dynamic_records.contains(records.front()->Attr("v")))
          dynamic_metadata.insert(base::NumberToString(index));
      }
    }
  }
  doc->read_only_recommended = SheetFlag(root->First(S, "fileSharing"), "readOnlyRecommended");
  doc->workbook_structure_locked = package->signed_package || SheetFlag(root->First(S, "workbookProtection"), "lockStructure");
  const SheetColors rgb(*this);
  for (size_t i = 0; i < doc->number_format_colors.size(); ++i) doc->number_format_colors[i] = rgb.Indexed(8 + i);
  rgb.PopulatePalette(doc->sheet_palette);
  if (!ReadCellStyles(*this, rgb)) return false;
  auto* calc = root->First(S, "calcPr");
  doc->full_precision = SheetFlag(calc, "fullPrecision", true);
  doc->manual_calculation = Attr(calc, "calcMode") == "manual";
  doc->automatic_except_tables = Attr(calc, "calcMode") == "autoNoTable";
  doc->r1c1_headings = Attr(calc, "refMode") == "R1C1";
  doc->iterative_calculation = SheetFlag(calc, "iterate");
  unsigned iterations;
  if (base::StringToUint(Attr(calc, "iterateCount"), &iterations) && iterations)
    doc->iteration_limit = iterations;
  if (auto change = ParseSheetNumber(Attr(calc, "iterateDelta")); change && *change >= 0)
    doc->iteration_delta = *change;
  doc->calculate_on_save = SheetFlag(calc, "calcOnSave", true);
  doc->calculation_complete = SheetFlag(calc, "calcCompleted", true);
  doc->full_calculation_on_load = SheetFlag(calc, "fullCalcOnLoad");
  doc->force_full_calculation = SheetFlag(calc, "forceFullCalc");
  if (auto* extensions = root->First(S, "extLst")) {
    for (auto* ext : extensions->All(S, "ext")) {
      for (const auto& node : ext->children) {
        if (node->uri != "http://schemas.microsoft.com/office/spreadsheetml/2024/workbookCompatibilityVersion" ||
            node->Local() != "version") continue;
        unsigned version;
        if (base::StringToUint(node->Attr("setVersion"), &version)) doc->unicode_length = version >= 2;
      }
    }
  }
  auto* workbook_props = root->First(S, "workbookPr");
  doc->date1904 = SheetFlag(workbook_props, "date1904");
  const auto show_objects = Attr(workbook_props, "showObjects");
  if (show_objects == "none") doc->drawing_display = OfficeDocument::DrawingDisplay::kNone;
  else if (show_objects == "placeholders") doc->drawing_display = OfficeDocument::DrawingDisplay::kPlaceholders;
  auto* sheets = root->First(S, "sheets");
  if (!sheets) return false;
  if (auto* link = Related(links, "sharedStrings")) {
    strings_part = link->target;
    auto* sst = package->Part(strings_part);
    if (!sst || !sst->Is(S, "sst") || !ContentType(*package, strings_part, "spreadsheetml.sharedstrings"))
      return false;
    shared_strings = sst->All(S, "si");
  }
  auto text_pool = std::make_shared<std::u16string>();
  std::vector<std::optional<gfx::Range>> plain_shared_text;
  auto append_text = [&](std::u16string_view text) {
    const size_t start = text_pool->size();
    text_pool->append(text);
    return gfx::Range(start, text_pool->size());
  };
  std::set<std::string> seen;
  auto* book_views = root->First(S, "bookViews");
  Node* view = First(book_views, S, "workbookView");
  if (book_views) {
    const auto windows = book_views->All(S, "workbookView");
    auto visible = std::ranges::find_if(windows, [](Node* window) {
      auto visibility = window->Attr("visibility");
      return visibility.empty() || visibility == "visible";
    });
    if (visible != windows.end()) doc->workbook_view_id = visible - windows.begin();
    if (base::CommandLine::InitializedForCurrentProcess()) {
      const auto requested = base::CommandLine::ForCurrentProcess()->GetSwitchValueASCII("workbook-view");
      size_t number;
      if (base::StringToSizeT(requested, &number) && number && number <= windows.size())
        doc->workbook_view_id = number - 1;
    }
    if (!windows.empty()) view = windows[doc->workbook_view_id];
  }
  doc->sheet_tab_ratio = Units(Attr(view, "tabRatio"), 1, 600, 0, 1000);
  doc->show_sheet_tabs = SheetFlag(view, "showSheetTabs", true);
  doc->show_horizontal_scroll = SheetFlag(view, "showHorizontalScroll", true);
  doc->show_vertical_scroll = SheetFlag(view, "showVerticalScroll", true);
  doc->can_save_workbook_view = !package->signed_package;
  size_t first_tab;
  const bool has_first_tab = base::StringToSizeT(Attr(view, "firstSheet"), &first_tab);
  size_t active_tab = 0;
  base::StringToSizeT(Attr(view, "activeTab"), &active_tab);
  // localSheetId counts every original tab, including chart sheets.
  const auto tabs = sheets->All(S, "sheet");
  std::vector<size_t> sheet_for_tab(tabs.size(), SIZE_MAX);
  auto& preview = doc->opening_viewport;
  const bool use_saved_tab = preview && !preview->section;
  size_t worksheet_index = 0;
  for (size_t tab = 0; tab < tabs.size(); ++tab) {
    auto* sheet = tabs[tab];
    auto link = links.find(sheet->Attr("id", Ns::kOfficeRel));
    const auto tab_name = base::i18n::FoldCase(DecodeSheetString(sheet->Attr("name")));
    doc->workbook_tab_numbers.emplace(tab_name, tab + 1);
    if (link == links.end() || (!link->second.Is("worksheet") && !link->second.Is("chartsheet"))) {
      doc->other_tab_names.insert(base::i18n::FoldCase(DecodeSheetString(sheet->Attr("name"))));
      continue;
    }
    sheet_for_tab[tab] = worksheet_index;
    const size_t index = worksheet_index++;
    doc->section_tab_numbers.push_back(tab + 1);
    if (link->second.Is("chartsheet")) doc->other_tab_names.insert(tab_name);
    else doc->sheet_by_name.emplace(tab_name, index);
    const auto state = sheet->Attr("state");
    if (use_saved_tab && state != "hidden" && state != "veryHidden" &&
        (!preview->section || tab == active_tab)) preview->section = index;
  }
  // The first viewport needs its own table metadata. A full workbook can
  // also reference tables on sheets which have not yet been modeled.
  for (size_t tab = 0; tab < tabs.size(); ++tab) {
    const auto index = sheet_for_tab[tab];
    if (index == SIZE_MAX || (preview && preview->section != index)) continue;
    auto link = links.find(tabs[tab]->Attr("id", Ns::kOfficeRel));
    if (link->second.Is("chartsheet")) continue;
    auto* worksheet = package->Part(link->second.target, !saving);
    if (auto* parts = First(worksheet, S, "tableParts")) {
      Relationships relations;
      if (!package->ReadLinks(link->second.target, relations)) return false;
      for (auto* part : parts->All(S, "tablePart")) {
        auto rel = relations.find(part->Attr("id", Ns::kOfficeRel));
        if (rel == relations.end() || !rel->second.Is("table")) continue;
        auto* table = package->Part(rel->second.target);
        auto range = CellRange::Parse(Attr(table, "ref"));
        auto name = base::i18n::FoldCase(DecodeSheetString(Attr(table, "displayName")));
        auto* columns = First(table, S, "tableColumns");
        if (!range || name.empty() || !columns) continue;
        auto count = [&](const char* attr, int fallback) {
          auto raw = table->Attr(attr);
          return raw.empty() ? fallback : raw == "0" ? 0 : raw == "1" ? 1 : -1;
        };
        SheetTable definition{index, *range, count("headerRowCount", 1), count("totalsRowCount", 0)};
        if (definition.headers < 0 || definition.totals < 0 ||
            definition.headers + definition.totals > range->last.row - range->first.row + 1) continue;
        int col = range->first.column;
        definition.part = rel->second.target;
        definition.display_name = DecodeSheetString(table->Attr("displayName"));
        if (auto* style = First(table, S, "tableStyleInfo")) {
          definition.style_name = style->Attr("name");
          definition.striped_rows = SheetFlag(style, "showRowStripes");
          definition.striped_columns = SheetFlag(style, "showColumnStripes");
          definition.first_column = SheetFlag(style, "showFirstColumn");
          definition.last_column = SheetFlag(style, "showLastColumn");
        }
        std::map<unsigned, SheetTable::QueryField> fields;
        if (table->Attr("tableType") == "queryTable") {
          Relationships table_links;
          if (package->ReadLinks(definition.part, table_links)) {
            auto* query_link = Related(table_links, "queryTable");
            auto* query = query_link ? package->Part(query_link->target) : nullptr;
            auto* refresh = First(query, S, "queryTableRefresh");
            auto unbound = [&](const char* attribute) {
              unsigned count;
              return base::StringToUint(Attr(refresh, attribute), &count) && count < 16384 &&
                     count <= static_cast<unsigned>(range->Width()) ? static_cast<int>(count) : 0;
            };
            definition.unbound_left = unbound("unboundColumnsLeft");
            definition.unbound_right = unbound("unboundColumnsRight");
            auto* query_fields = First(refresh, S, "queryTableFields");
            if (query_fields && base::StringToUint(query->Attr("connectionId"), &definition.connection_id)) {
              auto connection = connection_names.find(definition.connection_id);
              if (connection != connection_names.end()) definition.connection_name = connection->second;
              for (auto* field : query_fields->All(S, "queryTableField")) {
                SheetTable::QueryField binding{};
                if (!base::StringToUint(field->Attr("id"), &binding.id) ||
                    !base::StringToUint(field->Attr("tableColumnId"), &binding.table_column)) continue;
                binding.bound = SheetFlag(field, "dataBound", true);
                binding.fill_formulas = SheetFlag(field, "fillFormulas");
                fields.emplace(binding.id, binding);
              }
            }
          }
        }
        for (auto* column : columns->All(S, "tableColumn")) {
          unsigned id, field;
          if (base::StringToUint(column->Attr("queryTableFieldId"), &field) && base::StringToUint(column->Attr("id"), &id)) {
            auto it = fields.find(field);
            if (it != fields.end() && it->second.table_column == id) definition.query_fields.emplace(col, it->second);
          }
          if (auto* f = column->First(S, "calculatedColumnFormula")) {
            auto expression = f->Value();
            if (!expression.empty())
              definition.calculated_columns.emplace(col, SheetTable::Formula{std::move(expression), SheetFlag(f, "array")});
          }
          if (definition.totals) {
            SheetTable::Total total{column->Attr("totalsRowLabel"), {}};
            auto function = column->Attr("totalsRowFunction");
            if (auto* custom = column->First(S, "totalsRowFormula")) {
              total.formula.emplace(custom->Value(), SheetFlag(custom, "array"));
            } else {
              static constexpr std::pair<std::string_view, int> codes[] = {
                  {"average", 101}, {"countNums", 102}, {"count", 103}, {"max", 104},
                  {"min", 105}, {"stdDev", 107}, {"sum", 109}, {"var", 110}};
              for (const auto& [key, code] : codes) if (function == key) {
                std::string heading;
                for (char ch : base::UTF16ToUTF8(DecodeSheetString(column->Attr("name")))) {
                  if (std::string_view("[]#'@").contains(ch)) heading += '\'';
                  heading += ch;
                }
                total.formula.emplace("SUBTOTAL(" + base::NumberToString(code) + "," +
                    base::UTF16ToUTF8(DecodeSheetString(table->Attr("displayName"))) + "[" + heading + "])", false);
              }
            }
            if (total.formula || (!total.label.empty() && (function.empty() || function == "none")))
              definition.total_columns.emplace(col, std::move(total));
          }
          definition.column_names.push_back(DecodeSheetString(column->Attr("name")));
          definition.columns.emplace(base::i18n::FoldCase(definition.column_names.back()), col++);
        }
        if (col == range->last.column + 1 && static_cast<int>(definition.columns.size()) == col - range->first.column)
          doc->sheet_tables.emplace(std::move(name), std::move(definition));
      }
    }
  }
  std::map<size_t, std::vector<CellRange>> print_areas;
  std::map<size_t, WorksheetStyles::PrintPage::Titles> print_titles;
  auto* references = root->First(S, "externalReferences");
  auto external_links = references ? references->All(S, "externalReference") : std::vector<Node*>();
  size_t cached_cells = 0, cached_units = 0;
  auto load_external_sheet = [&](Node* data, size_t id) {
    auto cells = std::make_shared<OfficeDocument::ExternalSheet>();
    size_t units = 0;
    for (auto* row : data->All(S, "row")) for (auto* cell : row->All(S, "cell")) {
      const auto address = CellAddress::Parse(cell->Attr("r"));
      auto* value = cell->First(S, "v");
      if (!address || !value) continue;
      auto type = cell->Attr("t");
      SheetValue kind;
      if (type.empty() || type == "n") kind = SheetValue::kNumber;
      else if (type == "str") kind = SheetValue::kText;
      else if (type == "b") kind = SheetValue::kOther;
      else if (type == "e") kind = SheetValue::kError;
      else if (type == "d") kind = SheetValue::kDate;
      else continue;
      auto text = DecodeSheetString(value->Value());
      if (cells->size() >= kMaxDocumentBlocks - cached_cells || text.size() > (16u << 20) - cached_units - units) return false;
      units += text.size();
      if (!cells->emplace(*address, OfficeDocument::ExternalCell{kind, std::move(text), type == "b"}).second) return false;
    }
    cached_cells += cells->size();
    cached_units += units;
    doc->external_sheets.emplace(id, std::move(cells));
    return true;
  };
  auto external_range = [&](std::string_view ref, std::u16string_view book_prefix = {}) -> std::optional<SheetCommand::RangeArgument> {
    ref = base::TrimWhitespaceASCII(ref, base::TRIM_ALL);
    if (ref.starts_with('=')) ref.remove_prefix(1);
    auto bang = ref.rfind('!');
    if (bang == ref.npos) return {};
    std::string qualifier(ref.substr(0, bang));
    if (qualifier.size() >= 2 && qualifier.front() == '\'' && qualifier.back() == '\'') {
      qualifier = qualifier.substr(1, qualifier.size() - 2);
      base::ReplaceSubstringsAfterOffset(&qualifier, 0, "''", "'");
    }
    auto key = base::i18n::FoldCase(base::UTF8ToUTF16(qualifier));
    if (!book_prefix.empty()) {
      if (key.starts_with(u"[0]")) key.erase(0, 3);
      if (!key.starts_with(u"[")) key.insert(0, book_prefix);
      if (!key.starts_with(book_prefix)) return {};
    }
    const auto entry = doc->external_sheet_names.find(key);
    if (entry == doc->external_sheet_names.end() || !doc->external_sheets.contains(entry->second)) return {};
    auto range = FixedRange(ref.substr(bang + 1), entry->second);
    if (!range) return {};
    // An external sheet cache may contain only the cells used when Excel saved it.
    // Do not silently sum missing cells as zero.
    const auto& cells = *doc->external_sheets.at(entry->second);
    const auto& bounds = range->cells;
    const int64_t required = int64_t{bounds.last.row - bounds.first.row + 1} *
                             (bounds.last.column - bounds.first.column + 1);
    if (required > static_cast<int64_t>(cells.size())) return {};
    int64_t present = 0;
    for (auto it = cells.lower_bound(bounds.first); it != cells.end() && it->first <= bounds.last; ++it)
      if (bounds.Contains(it->first)) ++present;
    return present == required ? range : std::nullopt;
  };
  if (!preview) for (size_t book = 0; book < external_links.size(); ++book) {
    const auto rel = links.find(external_links[book]->Attr("id", Ns::kOfficeRel));
    if (rel == links.end() || !rel->second.Is("externalLink")) continue;
    auto* external = First(package->Part(rel->second.target), S, "externalBook");
    if (!external) continue;
    const auto prefix = u"[" + base::NumberToString16(book + 1) + u"]";
    auto scope = [&](std::u16string name) {
      const size_t id = SIZE_MAX - 1 - doc->external_sheet_names.size();
      return doc->external_sheet_names.try_emplace(std::move(name), id).first->second;
    };
    const size_t book_scope = scope(prefix);
    doc->external_book_scopes.emplace(book_scope, book_scope);
    std::vector<size_t> cache_ids;
    if (auto* names = First(external, S, "sheetNames")) for (auto* name : names->All(S, "sheetName")) {
      auto text = DecodeSheetString(name->Attr("val"));
      const size_t id = text.empty() ? SIZE_MAX : scope(prefix + base::i18n::FoldCase(text));
      cache_ids.push_back(id);
      if (id != SIZE_MAX) doc->external_book_scopes.emplace(id, book_scope);
    }
    if (auto* dataset = First(external, S, "sheetDataSet")) for (auto* data : dataset->All(S, "sheetData")) {
      size_t index;
      if (!base::StringToSizeT(data->Attr("sheetId"), &index) || index >= cache_ids.size() || cache_ids[index] == SIZE_MAX ||
          doc->external_sheets.contains(cache_ids[index]) || SheetFlag(data, "refreshError")) continue;
      if (!load_external_sheet(data, cache_ids[index])) break;
    }
    if (auto* names = First(external, S, "definedNames")) for (auto* name : names->All(S, "definedName")) {
      size_t owner = book_scope;
      if (const auto local = name->Attr("sheetId"); !local.empty()) {
        size_t index;
        if (!base::StringToSizeT(local, &index) || index >= cache_ids.size() || cache_ids[index] == SIZE_MAX) continue;
        owner = cache_ids[index];
      }
      auto key = std::pair{owner, base::i18n::FoldCase(DecodeSheetString(name->Attr("name")))};
      if (key.second.empty()) continue;
      const auto ref = name->Attr("refersTo");
      if (doc->defined_ranges.try_emplace(key, external_range(ref, prefix)).second && (ref == "#REF!" || ref == "=#REF!"))
        doc->broken_range_names.insert(std::move(key));
    }
  }
  if (auto* definitions = root->First(S, "definedNames")) {
    for (auto* name : definitions->All(S, "definedName")) {
      size_t scope = SIZE_MAX;
      const auto local = name->Attr("localSheetId");
      if (!local.empty()) {
        size_t tab;
        if (!base::StringToSizeT(local, &tab) || tab >= tabs.size() || sheet_for_tab[tab] == SIZE_MAX) continue;
        scope = sheet_for_tab[tab];
      }
      auto spelling = DecodeSheetString(name->Attr("name"));
      if (spelling.empty()) continue;
      auto key = std::pair{scope, base::i18n::FoldCase(spelling)};
      const auto value = name->Value();
      if (scope != SIZE_MAX && key.second == u"_xlnm.print_titles")
        print_titles[scope] = ReadPrintTitles(value, scope, *doc);
      if (scope != SIZE_MAX && key.second == u"_xlnm.print_area")
        print_areas[scope] = ReadPrintAreas(value, scope, *doc);
      std::string_view ref = value;
      size_t source = scope;
      auto range = doc->TableRange(ref);
      if (!range && ResolveSheetQualifier(ref, *doc, source)) range = FixedRange(ref, source);
      if (!range) range = external_range(value);
      if (!doc->defined_ranges.try_emplace(key, range).second) continue;
      doc->defined_name_spellings.emplace(key, std::move(spelling));
      if (!range) {
        if (ref == "#REF!" || std::string_view(value).ends_with("!#REF!"))
          doc->broken_range_names.insert(key);
        else if (!value.empty() && value.size() <= 32768 && (!SheetFlag(name, "function") || IsSheetLambdaDefinition(value)) && !SheetFlag(name, "vbProcedure") &&
                 !SheetFlag(name, "xlm"))
          doc->defined_expressions.emplace(std::move(key), value);
      }
    }
  }
  std::map<size_t, std::vector<int>> filter_rows;
  size_t tab = 0;
  for (auto* sheet : tabs) {
    const bool active = tab++ == active_tab;
    auto it = links.find(sheet->Attr("id", Ns::kOfficeRel));
    if (it == links.end()) return false;
    const bool chart_sheet = it->second.Is("chartsheet");
    if (!chart_sheet && !it->second.Is("worksheet")) continue;
    const std::string& path = it->second.target;
    if (!seen.insert(path).second || !ContentType(*package, path, chart_sheet ? "spreadsheetml.chartsheet" : "spreadsheetml.worksheet")) return false;

    doc->sections.push_back(DecodeSheetString(sheet->Attr("name")));
    std::vector<FormulaEdge> edges;
    size_t first_block = doc->blocks.size();
    const size_t section = worksheets.size();
    if (sheet->Attr("state") == "hidden") doc->hidden_sheets.push_back(section);
    if (sheet->Attr("state") != "hidden" && sheet->Attr("state") != "veryHidden") {
      if (has_first_tab && !doc->opening_tab_slot && tab - 1 >= first_tab)
        doc->opening_tab_slot = doc->visible_sheets.size();
      doc->visible_sheets.push_back(section);
      if (active || !doc->opening_sheet) doc->opening_sheet = section;
    }
    auto& styles = doc->worksheet_styles.emplace_back();
    styles.chart_sheet = chart_sheet;
    styles.worksheet_part = path;
    if ((!preview || preview->section == section) && !chart_sheet) {
      if (!ReadPivotTables(path, styles)) return false;
      for (auto& pivot : styles.pivots)
        ReadTableAppearance(*this, package->Part(pivot.part), styles, rgb, &pivot);
    }
    worksheets.push_back(path);
    sheet_ids.push_back(sheet->Attr("sheetId"));
    doc->sheet_locked.push_back(chart_sheet || package->signed_package || preview.has_value());
    auto& reserved = doc->reserved_cells.emplace_back();
    if (preview && preview->section != section) continue;
    auto* worksheet = package->Part(path, !saving);
    if (!worksheet || !worksheet->Is(S, chart_sheet ? "chartsheet" : "worksheet")) return false;
    ReadPrintPage(*package, path, worksheet, rgb, styles.print_page);
    if (!chart_sheet) ReadSparklines(worksheet, *doc, section, rgb, styles);
    styles.tab_color = rgb(First(worksheet->First(S, "sheetPr"), S, "tabColor"));
    if (chart_sheet) {
      ReadSheetDrawings(*this, worksheet, path, section, rgb, styles);
      continue;
    }
    ReadCellHyperlinks(*this, worksheet, path, section, styles);
    Relationships comment_links;
    if (package->ReadLinks(path, comment_links)) {
      ReadSheetNotes(*package, comment_links, worksheet, styles, rgb);
      ReadSheetThreads(*package, comment_links, links, styles);
    }
    ReadSheetDrawings(*this, worksheet, path, section, rgb, styles);
    if (auto areas = print_areas.find(section); areas != print_areas.end()) styles.print_page.areas = std::move(areas->second);
    if (auto title = print_titles.find(section); title != print_titles.end()) styles.print_page.titles = title->second;
    auto* data = worksheet->First(S, "sheetData");
    if (!data) return false;
    std::map<int, std::map<int, const SheetTable::Total*>> totals;
    for (const auto& [name, table] : doc->sheet_tables) {
      if (table.sheet != section || table.total_columns.empty()) continue;
      for (const auto& [col, total] : table.total_columns)
        totals[table.range.last.row].emplace(col, &total);
    }
    WorksheetStyles::ScalarMap::container_type scalars;
    styles.scalar_text = text_pool;
    auto* outline = First(worksheet->First(S, "sheetPr"), S, "outlinePr");
    styles.show_outline = SheetFlag(outline, "showOutlineSymbols", true);
    if (auto* views = worksheet->First(S, "sheetViews")) {
      if (auto* sheet_view = SheetViewForWindow(views, doc->workbook_view_id)) {
        if (sheet_view->Attr("view") == "pageLayout") styles.view = WorksheetStyles::View::kPageLayout;
        if (sheet_view->Attr("view") == "pageBreakPreview") styles.view = WorksheetStyles::View::kPageBreakPreview;
        for (size_t mode = 0; mode < styles.view_zoom.size(); ++mode) {
          int saved;
          if (base::StringToInt(sheet_view->Attr(styles.zoom_attributes[mode]), &saved) && saved >= 10 && saved <= 400)
            styles.view_zoom[mode] = saved;
        }
        int zoom;
        styles.saved_zoom_percent = styles.zoom_percent =
            base::StringToInt(sheet_view->Attr("zoomScale"), &zoom) && zoom >= 10 && zoom <= 400 ? zoom : styles.view_zoom[static_cast<size_t>(styles.view)];
        styles.right_to_left = SheetFlag(sheet_view, "rightToLeft", false);
        styles.show_outline = SheetFlag(sheet_view, "showOutlineSymbols", styles.show_outline);
        styles.show_headings = SheetFlag(sheet_view, "showRowColHeaders", true);
        styles.show_gridlines = SheetFlag(sheet_view, "showGridLines", true);
        styles.show_formulas = SheetFlag(sheet_view, "showFormulas");
        styles.show_zeros = SheetFlag(sheet_view, "showZeros", true);
        styles.active_cell = CellAddress{1, 0};
        styles.pane_origin = CellAddress::Parse(sheet_view->Attr("topLeftCell"));
        auto* split = sheet_view->First(S, "pane");
        auto state = Attr(split, "state");
        if (state == "frozen" || state == "frozenSplit") {
          auto count = [&](const char* name, int maximum) {
            auto number = ParseSheetNumber(Attr(split, name));
            return number ? static_cast<int>(std::clamp(*number, 0., static_cast<double>(maximum))) : 0;
          };
          styles.frozen_columns = count("xSplit", 16384);
          styles.frozen_rows = count("ySplit", 1048576);
          if (auto origin = CellAddress::Parse(Attr(split, "topLeftCell"))) styles.pane_origin = origin;
        }
        if (split && (state.empty() || state == "split")) {
          // Unfrozen positions are twentieths of a point, not row/column counts.
          auto pixels = [&](const char* axis) {
            auto value = ParseSheetNumber(split->Attr(axis));
            return value && *value > 0 ? std::max(1, base::ClampRound(std::min(*value / 15., 1000000.))) : 0;
          };
          styles.split_x = pixels("xSplit");
          styles.split_y = pixels("ySplit");
          styles.leading_origin = styles.pane_origin;
          if (auto origin = CellAddress::Parse(split->Attr("topLeftCell"))) styles.pane_origin = origin;
        }
        auto pane = Attr(split, "activePane");
        if (pane.empty()) pane = "topLeft";
        if (split) styles.saved_split_pane = styles.split_pane = pane;
        for (auto* selection : sheet_view->All(S, "selection")) {
          auto selected = selection->Attr("pane");
          if (selected.empty()) selected = "topLeft";
          if (selected != "topLeft" && selected != "topRight" && selected != "bottomLeft" && selected != "bottomRight") continue;
          DocumentEdits::PaneSelection local;
          auto refs = selection->Attr("sqref");
          std::erase(refs, '$');
          for (auto ref : base::SplitStringPiece(refs, base::kWhitespaceASCII, base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY))
            if (auto range = CellRange::Parse(ref)) local.ranges.push_back(*range);
          if (auto address = CellAddress::Parse(selection->Attr("activeCell"))) local.address = *address;
          else if (!local.ranges.empty()) {
            size_t index;
            if (!base::StringToSizeT(selection->Attr("activeCellId"), &index) || index >= local.ranges.size()) index = 0;
            local.address = local.ranges[index].first;
          }
          if (selected == pane) {
            styles.active_cell = local.address;
            styles.selected_ranges = local.ranges;
          }
          if (split) styles.panes[selected] = std::move(local);
        }
      }
    }
    styles.saved_active_cell = styles.active_cell;
    styles.saved_ranges = styles.selected_ranges;
    styles.saved_panes = styles.panes;
    if (!preview) ReadConditionalFormats(worksheet, styles, *doc, section, rgb);
    auto* defaults = worksheet->First(S, "sheetFormatPr");
    styles.default_descent = SheetDescent(defaults);
    styles.base_column_width = Units(Attr(defaults, "baseColWidth"), 1, 8, 0, 255);
    if (auto w = ParseSheetNumber(Attr(defaults, "defaultColWidth"))) styles.default_column_width = std::clamp(*w, 0., 255.);
    const double default_height = std::clamp(ParseSheetNumber(Attr(defaults, "defaultRowHeight")).value_or(15.), 0., 409.5);
    if (!preview) ReadValidations(worksheet, styles, *doc, section);
    styles.recalc_on_load = SheetFlag(worksheet->First(S, "sheetCalcPr"), "fullCalcOnLoad");
    const auto default_padding = DefaultPadding(defaults);
    const bool default_hidden = SheetFlag(defaults, "zeroHeight");
    styles.row_geometry.AppendSpan(1, default_height, default_hidden);
    auto* protection = worksheet->First(S, "sheetProtection");
    styles.protected_contents = SheetFlag(protection, "sheet");
    if (styles.protected_contents) {
      styles.protected_part = path;
      const auto granted = doc->range_grants.find(path);
      ReadEditableRanges(worksheet, styles, granted == doc->range_grants.end() ? std::set<std::u16string>() : granted->second);
    }
    auto editable_or_password = [&](CellAddress pos, size_t style) {
      return doc->CanEditCell(section, pos, style) || (!doc->sheet_locked.back() && styles.HasRangePassword(pos));
    };
    styles.allow_filters = !doc->sheet_locked.back() && (!styles.protected_contents || !SheetFlag(protection, "autoFilter", true));
    styles.select_locked = !styles.protected_contents || !SheetFlag(protection, "selectLockedCells");
    styles.select_unlocked = !styles.protected_contents || !SheetFlag(protection, "selectUnlockedCells");
    styles.format_cells_allowed = !styles.protected_contents || !SheetFlag(protection, "formatCells", true);
    styles.format_rows_allowed = !styles.protected_contents || !SheetFlag(protection, "formatRows", true);
    styles.format_columns_allowed = !styles.protected_contents || !SheetFlag(protection, "formatColumns", true);
    struct OutlineSpan { int first, last, level; };
    std::vector<OutlineSpan> row_levels, column_levels;
    std::set<int> collapsed_rows, collapsed_columns;
    auto collect_outline = [](Node* node, int first, int last, auto& spans, auto& collapsed) {
      const int level = Units(node->Attr("outlineLevel"), 1, 0, 0, 7);
      if (level) {
        if (!spans.empty() && spans.back().last + 1 == first && spans.back().level == level) spans.back().last = last;
        else spans.push_back({first, last, level});
      }
      if (SheetFlag(node, "collapsed")) for (int i = first; i <= last; ++i) collapsed.insert(i);
    };
    std::map<int, int> phonetic_columns;
    for (auto* cols : worksheet->All(S, "cols")) {
      for (auto* col : cols->All(S, "col")) {
        int first, last;
        if (!base::StringToInt(col->Attr("min"), &first) || !base::StringToInt(col->Attr("max"), &last) ||
            first < 1 || first > last || last > 16384) return false;
        collect_outline(col, first, last, column_levels, collapsed_columns);
        if (auto width = ParseSheetNumber(col->Attr("width")))
          styles.column_widths[last - 1] = {first - 1, std::clamp(*width, 0., 255.)};
        if (SheetFlag(col, "phonetic")) phonetic_columns[last - 1] = first - 1;
        if (SheetFlag(col, "bestFit")) styles.best_fit_ranges[last - 1] = first - 1;
        if (SheetFlag(col, "hidden")) styles.hidden_columns[last - 1] = first - 1;
        if (col->Attr("style").empty()) continue;
        size_t style;
        if (!base::StringToSizeT(col->Attr("style"), &style) || style >= doc->cell_styles.size()) return false;
        styles.columns[last - 1] = {first - 1, style};
      }
    }

    std::vector<FormulaEdge> covered;
    std::map<CellAddress, CellRange> anchors;
    if (auto* merges = worksheet->First(S, "mergeCells")) {
      for (auto* merge : merges->All(S, "mergeCell")) {
        auto range = CellRange::Parse(merge->Attr("ref"));
        if (!range) { doc->sheet_locked.back() = true; continue; }
        styles.merges.push_back(*range);
        anchors.emplace(range->first, *range);
        const auto [r, col] = range->first;
        const auto [bottom, right] = range->last;
        if (col < right) {
          covered.push_back({r, col + 1, right, 1});
          covered.push_back({r + 1, col + 1, right, -1});
        }
        if (r < bottom) {
          covered.push_back({r + 1, col, right, 1});
          covered.push_back({bottom + 1, col, right, -1});
        }
      }
    }
    styles.IndexMerges();
    auto anchor = anchors.begin();
    auto set_anchor = [](Block& block, const CellRange& range) {
      block.merge_end_row = range.last.row;
      block.grid_span = range.last.column - range.first.column + 1;
      block.caption = base::UTF8ToUTF16(range.first.Name() + ":" + range.last.Name());
    };
    auto add_missing = [&](CellAddress before) {
      while (anchor != anchors.end() && anchor->first < before) {
        Block block;
        block.row = anchor->first.row;
        block.column = anchor->first.column;
        block.cell_style = styles.At(anchor->first);
        block.editable = editable_or_password(anchor->first, block.cell_style);
        block.sheet_value = SheetValue::kBlank;
        set_anchor(block, anchor->second);
        if (!Add(std::move(block), Binding{path})) return false;
        ++anchor;
      }
      return true;
    };
    std::vector<int> hidden_rows;
    // A thick border can change the preceding or following row, even if that
    // row has no XML element. Keep only the neighbourhood still being read.
    struct PendingRow {
      std::optional<double> height;
      RowBorderPadding padding;
      bool hidden;
    };
    std::map<int, PendingRow> pending;
    auto pending_row = [&](int r) -> PendingRow& {
      return pending.try_emplace(r, PendingRow{{}, default_padding, default_hidden}).first->second;
    };
    int emitted = 0;
    auto flush_rows = [&](int end) {
      auto it = pending.begin();
      while (it != pending.end() && it->first < end) {
        const auto& [r, info] = *it;
        if (r > emitted + 1) styles.row_geometry.AppendSpan(emitted + 1, default_height, default_hidden);
        double height = info.height.value_or(default_height + info.padding.Points() - default_padding.Points());
        styles.row_geometry.AppendSpan(r, std::clamp(height, 0., 409.5), info.hidden);
        emitted = r;
        it = pending.erase(it);
      }
    };
    int previous_row = 0;
    auto& xml = *package->xml.at(path);
    discard_row_bindings = xml.streamed_rows && !saving;
    auto read_header = [&](Node* row) {
      int row_index = previous_row + 1;
      if ((!row->Attr("r").empty() && !base::StringToInt(row->Attr("r"), &row_index)) ||
          row_index <= previous_row || row_index > 1048576) return false;
      flush_rows(row_index - 1);
      previous_row = row_index;
      const auto descent = SheetDescent(row);
      if (descent && descent != styles.default_descent)
        styles.row_descents.emplace(row_index, *descent);
      collect_outline(row, row_index, row_index, row_levels, collapsed_rows);
      const bool hidden = SheetFlag(row, "hidden");
      const auto padding = SavedPadding(row, default_padding);
      auto height = ParseSheetNumber(row->Attr("ht"));
      if (!height && (descent || SheetFlag(row, "customHeight"))) height = default_height;
      const bool previous_thick = pending.contains(row_index);
      if (height || hidden != default_hidden || padding != default_padding || previous_thick) {
        auto& info = pending_row(row_index);
        // A thick bottom on the previous row already contributes to this top.
        info.padding.top = padding.top || previous_thick;
        info.padding.bottom = padding.bottom;
        info.height = height;
        info.hidden = hidden;
      }
      if (hidden && !preview) hidden_rows.push_back(row_index);
      if (SheetFlag(row, "customFormat") && !row->Attr("s").empty()) {
        size_t style;
        if (!base::StringToSizeT(row->Attr("s"), &style) || style >= doc->cell_styles.size()) return false;
        styles.rows[row_index] = style;
      }
      return true;
    };
    RowPaddingMap visible_padding;
    std::map<int, double> measured_heights;
    auto read_cells = [&](Node* row, base::span<const WorksheetCellView> cells, int row_index) {
      // Opening a large sheet supplies a compact scalar prefix and transient
      // XML for the rest of the row. Materialize only affected totals rows.
      std::unique_ptr<Node> scratch;
      if (auto found = totals.find(row_index); found != totals.end()) {
        if (discard_row_bindings) {
          scratch = row->Clone();
          row = scratch.get();
        }
        auto* before = row->children.empty() ? nullptr : row->children.front().get();
        for (const auto& input : cells) {
          auto* cell = row->Add("c", before);
          if (!input.reference.empty()) cell->SetAttr("r", std::string(input.reference));
          if (!input.style.empty()) cell->SetAttr("s", std::string(input.style));
          if (!input.type.empty()) cell->SetAttr("t", std::string(input.type));
          if (input.value) cell->Add("v")->SetText(std::string(*input.value));
        }
        cells = {};
        std::map<int, Node*> indexed;
        int next = 0;
        for (auto* cell : row->All(S, "c")) {
          if (auto raw = cell->Attr("r"); !raw.empty()) {
            auto ref = CellAddress::Parse(raw);
            if (!ref || ref->row != row_index || ref->column < next) return false;
            next = ref->column;
          } else cell->SetAttr("r", CellAddress{row_index, next}.Name());
          indexed.emplace(next++, cell);
        }
        for (const auto& [col, total] : found->second) {
          CellAddress address{row_index, col};
          auto it = indexed.lower_bound(col);
          auto* cell = it != indexed.end() && it->first == col ? it->second : nullptr;
          if (!cell) {
            cell = row->Add("c", it == indexed.end() ? row->First(S, "extLst") : it->second);
            cell->SetAttr("r", address.Name());
          }
          if (cell->First(S, "f") || cell->First(S, "is")) continue;
          auto* value = cell->First(S, "v");
          if (total->formula) {
            if (total->formula->expression.empty()) continue;
            auto* formula = cell->Add("f", value ? value : cell->First(S, "extLst"));
            formula->SetText(total->formula->expression);
            if (total->formula->array) {
              formula->SetAttr("t", "array");
              formula->SetAttr("ref", address.Name());
            }
            if (saving) formula_changes[{sheet_ids[section], address}] = true;
          } else {
            if (value) continue;
            cell->SetAttr("t", "inlineStr");
            cell->Add("is", cell->First(S, "extLst"))->Add("t")->SetText(total->label, true);
          }
          if (saving) modified.insert(path);
        }
        totals.erase(found);
      }
      const size_t previous_blocks = doc->blocks.size();
      bool has_edit_binding = false;
      int column = 0;
      const bool custom_height = CustomRowHeight(row);
      const bool auto_height = !custom_height && row->Attr("ht").empty();
      auto include_height = [&](double height) {
        if (preview) measured_heights[row_index] = std::max(height, measured_heights[row_index]);
        else {
          auto& saved = pending_row(row_index).height;
          saved = std::max(height, saved.value_or(0));
        }
      };
      auto stacked_height = [&](size_t style, std::u16string_view text) {
        if (custom_height) return;
        styles.stacked_rows.try_emplace(row_index, default_height);
        if (auto_height) include_height(doc->cell_styles[style].StackedHeight(text, doc->normal_font_points, default_height));
      };
      auto read_cell = [&](Node* cell, const WorksheetCellView& input) {
        const auto ref = input.reference;
        CellAddress address{row_index, column};
        if (!ref.empty() && (!Address(ref, address.row, address.column) || address.row != row_index ||
                             address.column < column)) return false;
        if (address.column >= 16384) return false;
        column = address.column + 1;
        styles.last_cell.row = address.row;
        styles.last_cell.column = std::max(styles.last_cell.column, address.column);
        if (!add_missing(address)) return false;
        const bool merged_anchor = anchor != anchors.end() && anchor->first == address;
        size_t style;
        const auto style_id = input.style;
        if (style_id.empty()) style = styles.At(address);
        else if (!base::StringToSizeT(style_id, &style) || style >= doc->cell_styles.size()) return false;
        if (style < doc->cell_styles.size())
          IncludeCellBorders(row_index, doc->cell_styles[style].edges, [&](int r) -> RowBorderPadding& {
            return preview ? visible_padding[r] : pending_row(r).padding;
          });
        const auto value = input.value.value_or(std::string_view());
        auto* formula = First(cell, S, "f");
        // A styled empty cell may retain the shared-string type without an index.
        const auto type = input.type == "s" && !formula && value.empty() ? std::string_view() : input.type;
        Node* rich = nullptr;
        size_t index = 0;
        if (type == "s" && (!formula || !value.empty())) {
          if (!base::StringToSizeT(value, &index) || index >= shared_strings.size()) return false;
          rich = shared_strings[index];
        } else if (type == "inlineStr") rich = First(cell, S, "is");
        const bool number = type.empty() || type == "n";
        auto local_image = local_images.end();
        size_t vm;
        if (!formula && cell && !local_images.empty() && base::StringToSizeT(cell->Attr("vm"), &vm))
          local_image = local_images.find(vm);
        const bool plain_string = rich && rich->children.size() == 1 && rich->children.front()->Is(S, "t");
        if (xml.streamed_rows && !formula && local_image == local_images.end() && !merged_anchor && doc->blocks.size() != first_block &&
            address != styles.active_cell && (number || type == "str" || plain_string)) {
          gfx::Range text;
          if (plain_string && type == "s") {
            if (plain_shared_text.empty()) plain_shared_text.resize(shared_strings.size());
            auto& cached = plain_shared_text[index];
            if (!cached) cached = append_text(DecodeSheetString(rich->children.front()->Value()));
            text = *cached;
          } else if (plain_string) {
            text = append_text(DecodeSheetString(rich->children.front()->Value()));
          } else {
            text = append_text(number ? base::UTF8ToUTF16(value) : DecodeSheetString(value));
          }
          if (!AccountText(text.length())) return false;
          if (doc->cell_styles[style].stacked_text)
            stacked_height(style, std::u16string_view(*text_pool).substr(text.start(), text.length()));
          auto kind = !number ? SheetValue::kText : value.empty() ? SheetValue::kBlank : SheetValue::kNumber;
          // Rows and columns have already been checked for strict address order.
          scalars.emplace_back(address, WorksheetStyles::Scalar{
              style, kind, text, !value.empty() || (type == "str" && input.value.has_value())});
          if (saving) {
            auto it = addressed_edits.find({section, address});
            if (it != addressed_edits.end()) {
              it->second = Binding{path, cell, RichLeaves(rich), rich};
              has_edit_binding = true;
            }
          }
          return true;
        }
        Binding binding{path, cell, {}, rich};
        Block block;
        block.row = row_index;
        block.column = address.column;
        block.caption = base::UTF8ToUTF16(ref.empty() ? address.Name() : ref);
        block.cell_style = style;
        if (merged_anchor) {
          set_anchor(block, anchor->second);
          ++anchor;
        }
        bool dynamic_lookup = false;
        if (formula && formula->Attr("t") == "array") {
          auto expression = formula->Value();
          auto area = CellRange::Parse(formula->Attr("ref"));
          const bool dynamic = dynamic_metadata.contains(cell->Attr("cm"));
          auto trimmed = base::TrimWhitespaceASCII(std::string_view(expression), base::TRIM_LEADING);
          const bool axis = base::StartsWith(trimmed, "ROW(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(trimmed, "COLUMN(", base::CompareCase::INSENSITIVE_ASCII);
          std::optional<SheetCommand> parsed;
          const bool if_na = base::StartsWith(trimmed, "IFNA(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(trimmed, "_xlfn.IFNA(", base::CompareCase::INSENSITIVE_ASCII);
          const bool index_array = base::StartsWith(trimmed, "INDEX(", base::CompareCase::INSENSITIVE_ASCII);
          const bool type_test = base::StartsWith(trimmed, "IS", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(trimmed, "ERROR.TYPE(", base::CompareCase::INSENSITIVE_ASCII);
          const bool math = base::StartsWith(trimmed, "POWER(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(trimmed, "MROUND(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(trimmed, "SQRT(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(trimmed, "FLOOR.MATH(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(trimmed, "_xlfn.FLOOR.MATH(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(trimmed, "CEILING.MATH(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(trimmed, "_xlfn.CEILING.MATH(", base::CompareCase::INSENSITIVE_ASCII);
          if (dynamic || axis || if_na || index_array || type_test || math || base::StartsWith(trimmed, "FREQUENCY(", base::CompareCase::INSENSITIVE_ASCII) || base::StartsWith(trimmed, "MMULT(", base::CompareCase::INSENSITIVE_ASCII) || base::StartsWith(trimmed, "TRANSPOSE(", base::CompareCase::INSENSITIVE_ASCII)) {
            auto displayed = DisplayCellFormula(expression);
            parsed = ParseCellArithmetic(base::UTF16ToUTF8(std::u16string_view(displayed).substr(1)), *doc, section, true, address);
          }
          bool fixed = false;
          if (!dynamic && area && parsed && parsed->arguments.size() == 1) {
            auto* nested = std::get_if<SheetCommand::Subexpression>(&parsed->arguments.front());
            fixed = nested && parsed->MaySpill() &&
                (((*nested)->operation == Aggregate::kRow && area->Width() == 1) ||
                 ((*nested)->operation == Aggregate::kColumn && area->Height() == 1) ||
                 IsElementwiseMath((*nested)->operation) || IsTypePredicate((*nested)->operation) || (*nested)->operation == Aggregate::kIfNa || (*nested)->operation == Aggregate::kFrequency || (*nested)->operation == Aggregate::kMmult || (*nested)->operation == Aggregate::kTranspose || (*nested)->operation == Aggregate::kIndex);
          }
          const bool spill = dynamic && ((parsed && parsed->MaySpill()) ||
              base::StartsWith(expression, "_xlfn._xlws.FILTER(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(expression, "OFFSET(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(expression, "INDEX(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(expression, "FILTER(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(expression, "_xlfn.XLOOKUP(", base::CompareCase::INSENSITIVE_ASCII) ||
              base::StartsWith(expression, "XLOOKUP(", base::CompareCase::INSENSITIVE_ASCII));
          if ((fixed || spill) && area && area->first == address && (area->CellCount() <= int64_t(kMaxDocumentBlocks) ||
              (spill && (base::StartsWith(trimmed, "SEQUENCE(", base::CompareCase::INSENSITIVE_ASCII) ||
                         base::StartsWith(trimmed, "_xlfn.SEQUENCE(", base::CompareCase::INSENSITIVE_ASCII))))) {
            styles.lookup_arrays.emplace(address, *area);
            if (area->Height() > 1)
              for (int col = address.column; col <= area->last.column; ++col)
                styles.vertical_lookup_ranges.emplace(std::pair{col, address.row}, *area);
            dynamic_lookup = dynamic;
            if (fixed) styles.fixed_formula_arrays.insert(address);
          } else if (dynamic && area && area->first == address) {
            // Other dynamic array producers still expose a saved spill range.
            // Leave the original array protection and formula XML in place.
            styles.cached_dynamic_ranges.emplace(address, *area);
          }
        }
        if (formula && !dynamic_lookup && (formula->Attr("t") == "array" || formula->Attr("t") == "dataTable")) {
          std::string range = formula->Attr("ref");
          if (!range.empty()) {
            if (auto span = CellRange::Parse(range)) {
              reserved.push_back(*span);
              const auto variable = CellBoundReference::Parse(formula->Attr("r1"));
              const bool two_inputs = SheetFlag(formula, "dt2D");
              const auto second = CellBoundReference::Parse(formula->Attr("r2"));
              if (formula->Attr("t") == "dataTable" && !SheetFlag(formula, "del1") &&
                  (!two_inputs || (second && !SheetFlag(formula, "del2") && !span->Contains(second->address) &&
                                   variable && variable->address != second->address)) &&
                  variable && span->first == address && address.row > 1 && address.column > 0 &&
                  !span->Contains(variable->address) && span->CellCount() <= int64_t(kMaxDocumentBlocks)) {
                styles.data_tables.emplace(address, WorksheetStyles::DataTable{*span, variable->address, SheetFlag(formula, "dtr"),
                    two_inputs ? std::optional(second->address) : std::nullopt});
              } else styles.array_results.push_back(*span);
            }
            else doc->sheet_locked.back() = true;
          }
          size_t colon = range.find(':');
          if (colon != range.npos) {
            int r1, c1, r2, c2;
            if (!Address(std::string_view(range).substr(0, colon), r1, c1) ||
                !Address(std::string_view(range).substr(colon + 1), r2, c2) || r2 < r1 || c2 < c1)
              return false;
            edges.push_back({r1, c1, c2, 1});
            edges.push_back({r2 + 1, c1, c2, -1});
          }
        }
        if (formula) block.calculate_always = SheetFlag(formula, "ca") || SheetFlag(formula, "aca");
        if (formula) block.sheet_value = SheetValue::kFormula;
        else if (type.empty() || type == "n") block.sheet_value = SheetValue::kNumber;
        else if (type == "d") block.sheet_value = SheetValue::kDate;
        else if (type == "e") block.sheet_value = SheetValue::kError;
        else if (type == "s" || type == "str" || type == "inlineStr") block.sheet_value = SheetValue::kText;
        if (!formula && (type == "n" || type.empty()) && value.empty())
          block.sheet_value = SheetValue::kBlank;
        block.editable = !formula && editable_or_password(address, block.cell_style) &&
            (type.empty() || type == "n" || type == "d" || type == "b" || type == "s" || type == "str" || type == "inlineStr");
        binding.leaves = RichLeaves(binding.rich);
        block.boolean_cell = type == "b";
        if (local_image != local_images.end()) {
          auto& drawing = styles.drawings.emplace_back();
          drawing.from.cell = drawing.to.cell = address;
          drawing.in_cell = block.cell_image = true;
          block.editable = false;
          if (package->Type(local_image->second) == "image/svg+xml") drawing.picture.svg_part = local_image->second;
          else drawing.picture.part = local_image->second;
        }
        block.error_cache = formula && type == "e";
        block.string_cache = type == "str" || type == "s" || type == "inlineStr";
        block.date_cache = formula && type == "d";
        block.numeric_cache = type.empty() || type == "n";
        block.formula_cache = !value.empty() || (type == "str" && input.value.has_value());
        if (formula) {
          const bool visible = !styles.protected_contents || !doc->cell_styles[block.cell_style].hidden;
          auto expression = formula->Value();
          unsigned id;
          if (formula->Attr("t") == "shared" && base::StringToUint(formula->Attr("si"), &id)) {
            if (saving) shared_members[{section, id}].emplace_back(address, cell);
            if (expression.empty()) {
              if (visible) block.shared_formula_id = id;
            } else if (auto range = CellRange::Parse(formula->Attr("ref")); range && range->Contains(address)) {
              auto inserted = styles.shared_formulas.try_emplace(id, address, *range, std::move(expression));
              if (visible && inserted.second) block.shared_formula_id = id;
            }
          }
          if (block.shared_formula_id) block.editable = editable_or_password(address, block.cell_style);
          if (!block.shared_formula_id && visible && !expression.empty()) {
            block.formula_text = DisplayCellFormula(expression);
            block.editable = (dynamic_lookup || formula->Attr("t").empty() || formula->Attr("t") == "normal") &&
                             editable_or_password(address, block.cell_style);
          }
        }
        if (binding.rich) {
          for (auto* t : binding.leaves) {
            auto& run = block.runs.emplace_back();
            ReadSheetRun(t, run, rgb);
          }
        } else {
          block.runs.emplace_back().text = type == "str" ? DecodeSheetString(value) : base::UTF8ToUTF16(value);
        }
        if (block.boolean_cell && !formula && (value == "0" || value == "1"))
          block.runs.front().text = value == "1" ? u"TRUE" : u"FALSE";
        if (binding.rich && !block.runs.empty()) {
          auto entries = binding.rich->All(S, "rPh");
          if (!entries.empty()) {
            const size_t length = block.Text().size();
            auto& spans = block.runs.front().phonetics;
            for (size_t i = 0; i < entries.size(); ++i) {
              size_t start, end;
              if (base::StringToSizeT(entries[i]->Attr("sb"), &start) &&
                  base::StringToSizeT(entries[i]->Attr("eb"), &end) && start < end && end <= length)
                spans.push_back({i, start, end, DecodeSheetString(Value(First(entries[i], S, "t")))});
            }
            const auto column_range = phonetic_columns.lower_bound(address.column);
            const bool column_default = column_range != phonetic_columns.end() && column_range->second <= address.column;
            if (!spans.empty() && SheetFlag(cell, "ph", SheetFlag(row, "ph", column_default))) {
              auto* properties = binding.rich->First(S, "phoneticPr");
              if (!properties) properties = worksheet->First(S, "phoneticPr");
              size_t font = SIZE_MAX;
              if (!base::StringToSizeT(Attr(properties, "fontId"), &font) || font >= doc->reading_fonts.size()) font = 0;
              auto alignment = Attr(properties, "alignment");
              block.reading_style.emplace(font, alignment.empty() ? "left" : alignment);
              const int pixels = font < doc->reading_fonts.size() ? doc->reading_fonts[font].pixels : 10;
              if (auto_height) include_height(default_height + 1.5 * (pixels + 2));
            }
          }
        }
        if (!merged_anchor && doc->cell_styles[style].stacked_text)
          stacked_height(style, block.Text());
        return Add(std::move(block), std::move(binding));
      };
      for (const auto& input : cells)
        if (!read_cell(nullptr, input)) return false;
      if (!row->children.empty()) {
        for (auto* cell : row->All(S, "c")) {
          auto* v = cell->First(S, "v");
          const auto value = Value(v);
          if (!read_cell(cell, {cell->Attr("r"), cell->Attr("s"), cell->Attr("t"),
                                v ? std::optional<std::string_view>(value) : std::nullopt})) return false;
        }
      }
      // Full bindings still point into their row. Other rows can be serialized
      // immediately and expanded on demand if a new cell or formula is inserted.
      if (xml.streamed_rows && saving && !has_edit_binding && previous_blocks == doc->blocks.size())
        row->PackRowChildren();
      return true;
    };
    auto missing_totals = [&](int before) {
      while (!totals.empty() && totals.begin()->first < before) {
        const int r = totals.begin()->first;
        Node temporary;
        temporary.uri = data->uri;
        temporary.name = data->name;
        auto* row = discard_row_bindings ? &temporary : EnsureRow(worksheet, r);
        if (!row || !read_cells(row, {}, r)) return false;
      }
      return true;
    };
    auto finish_geometry = [&] {
      flush_rows(SheetRowGeometry::kLastRow + 1);
      if (emitted < SheetRowGeometry::kLastRow)
        styles.row_geometry.AppendSpan(emitted + 1, default_height, default_hidden);
    };
    auto position_drawings = [&] {
      // Worksheet drawings float over cell contents, including local images.
      auto first_image = std::ranges::find(styles.drawings, true, &SheetDrawing::in_cell);
      std::rotate(styles.drawings.begin(), first_image, styles.drawings.end());
      for (auto& drawing : styles.drawings) {
        if (!drawing.two_cell || !drawing.fixed_size) continue;
        drawing.original_top = styles.row_geometry.Offset(drawing.from.cell.row) + drawing.from.offset.y();
        drawing.original_bottom = styles.row_geometry.Offset(drawing.to.cell.row) + drawing.to.offset.y();
      }
    };
    if (preview) {
      std::vector<int> numbers;
      const auto rows = data->All(S, "row");
      numbers.reserve(rows.size());
      for (auto* row : rows) {
        if (!read_header(row)) return false;
        numbers.push_back(previous_row);
      }
      finish_geometry();
      const auto& geometry = styles.row_geometry;
      constexpr int limit = SheetRowGeometry::kLastRow;
      const int height = std::clamp(preview->height, 1, 65536);
      int first = preview->row ? preview->row : styles.pane_origin.value_or(styles.active_cell).row;
      first = std::clamp(std::max(first, styles.frozen_rows + 1), 1, limit);
      const int top = geometry.Offset(first);
      // Keep one extra viewport on either side for immediate scrolling.
      preview->first_row = std::min(limit, geometry.RowAtOffset(std::max(0, top - height)));
      preview->last_row = std::min(limit, geometry.RowAtOffset(top + 2 * height));
      const int frozen_end = std::min(styles.frozen_rows, geometry.RowAtOffset(height));
      const int leading_first = styles.leading_origin.value_or(CellAddress{1, 0}).row;
      const int leading_end = styles.split_y ? geometry.RowAtOffset(base::ClampAdd(geometry.Offset(leading_first),
          std::min(height, styles.split_y))) : 0;
      auto visible_row = [&](int r) {
        return r <= frozen_end || (r >= leading_first && r <= leading_end) ||
               (r >= preview->first_row && r <= preview->last_row);
      };
      std::set<int> extra_rows{styles.active_cell.row};
      std::erase_if(anchors, [&](const auto& entry) {
        const auto& merge = entry.second;
        if (visible_row(merge.first.row) || (merge.first.row <= leading_first && merge.last.row >= leading_first && leading_end) ||
            merge.Contains(styles.active_cell) ||
            (merge.first.row <= preview->last_row && merge.last.row >= preview->first_row)) {
          extra_rows.insert(merge.first.row);
          return false;
        }
        return true;
      });
      anchor = anchors.begin();
      std::erase_if(totals, [&](const auto& entry) {
        const int r = entry.first;
        return !extra_rows.contains(r) && (!visible_row(r) || geometry.Hidden(r));
      });
      std::vector<size_t> selected;
      for (size_t i = 0; i < numbers.size(); ++i) {
        const int r = numbers[i];
        if ((visible_row(r) && !geometry.Hidden(r)) || extra_rows.contains(r)) selected.push_back(i);
      }
      size_t next = 0;
      if (!package->ReadWorksheetRows(path, *data, false, [&](Node* row, base::span<const WorksheetCellView> cells) {
        const int r = numbers[selected[next++]];
        return missing_totals(r) && read_cells(row, cells, r);
      }, base::span(selected)) || !missing_totals(1048577)) return false;
      for (const auto& [r, actual] : visible_padding) {
        auto position = std::ranges::lower_bound(numbers, r);
        Node* row = position != numbers.end() && *position == r ? rows[position - numbers.begin()] : nullptr;
        if (CustomRowHeight(row) || ParseSheetNumber(Attr(row, "ht"))) continue;
        auto padding = SavedPadding(row, default_padding);
        padding.top |= actual.top;
        padding.bottom |= actual.bottom;
        styles.row_geometry.SetHeight(r, std::clamp(default_height + padding.Points() - default_padding.Points(), 0., 409.5));
      }
      for (const auto& [r, measured_height] : measured_heights)
        styles.row_geometry.SetHeight(r, std::clamp(measured_height, 0., 409.5));
      styles.last_cell.row = std::max(styles.last_cell.row, previous_row);
      if (auto range = CellRange::Parse(Attr(worksheet->First(S, "dimension"), "ref")))
        styles.last_cell.column = std::max(styles.last_cell.column, range->last.column);
    } else {
      if (!package->ReadWorksheetRows(path, *data, saving, [&](Node* row, base::span<const WorksheetCellView> cells) {
        return read_header(row) && missing_totals(previous_row) && read_cells(row, cells, previous_row);
      }) || !missing_totals(1048577)) return false;
      finish_geometry();
    }
    auto make_outline = [](const auto& spans, const auto& collapsed, bool after, int limit, auto& groups) {
      for (int level = 7; level > 0; --level) {
        int first = 0, last = 0;
        auto finish = [&] {
          const int summary = after ? last + 1 : first - 1;
          if (first && summary > 0 && summary <= limit)
            groups[summary] = {first, last, collapsed.contains(summary)};
          first = 0;
        };
        for (const auto& span : spans) {
          if (span.level < level || span.first != last + 1) finish();
          if (span.level < level) continue;
          if (!first) first = span.first;
          last = span.last;
        }
        finish();
      }
    };
    make_outline(row_levels, collapsed_rows, SheetFlag(outline, "summaryBelow", true), 1048576, styles.row_outline);
    make_outline(column_levels, collapsed_columns, SheetFlag(outline, "summaryRight", true), 16384, styles.column_outline);
    for (auto& [row, fit] : styles.stacked_rows) fit.original = styles.row_geometry.Height(row);
    position_drawings();
    if (!scalars.empty()) styles.scalars = std::make_shared<const WorksheetStyles::ScalarMap>(base::sorted_unique, std::move(scalars));
    discard_row_bindings = false;
    if (!add_missing({1048577, 0})) return false;
    ProtectRanges(edges, doc->blocks, first_block, false);
    ProtectRanges(covered, doc->blocks, first_block, true);
    {
      ReadFilterVisibility(*doc, section, worksheet->First(S, "autoFilter"), path);
      auto* state = worksheet->First(S, "sortState");
      if (!state) {
        auto* nested = First(worksheet->First(S, "autoFilter"), S, "sortState");
        if (SheetFlag(nested, "columnSort")) state = nested;
      }
      if (state) {
        (SheetFlag(state, "columnSort") ? styles.sorted_rows : styles.sorted_columns) = ReadSortKeys(state);
        styles.sort_left_to_right = SheetFlag(state, "columnSort");
        styles.sheet_sort_range = CellRange::Parse(state->Attr("ref"));
        styles.sort_case_sensitive = SheetFlag(state, "caseSensitive");
      }
      ReadManualRows(worksheet, hidden_rows, styles);
      if (auto* tables = worksheet->First(S, "tableParts")) {
        Relationships sheet_links;
        if (!package->ReadLinks(path, sheet_links)) return false;
        for (auto* ref : tables->All(S, "tablePart")) {
          auto rel = sheet_links.find(ref->Attr("id", Ns::kOfficeRel));
          if (rel == sheet_links.end() || !rel->second.Is("table")) continue;
          auto* table = package->Part(rel->second.target);
          ReadTableAppearance(*this, table, styles, rgb);
          ReadFilterVisibility(*doc, section, First(table, S, "autoFilter"), rel->second.target);
        }
      }
    }
    if (!styles.filters.empty() && !hidden_rows.empty()) filter_rows.emplace(section, std::move(hidden_rows));
    if ((!styles.select_locked || !styles.select_unlocked) &&
        !doc->CanSelectCell(section, styles.Anchor(styles.active_cell))) {
      if (auto first = doc->NextProtectedCell(section, {1048576, 16383}, true, false)) {
        styles.active_cell = *first;
        styles.selected_ranges.clear();
      }
    }
    for (size_t i = first_block; i < doc->blocks.size(); ++i) {
      auto& block = doc->blocks[i];
      if (doc->sheet_locked.back() || styles.InPivot({block.row, block.column})) block.editable = false;
      if (block.editable && !doc->CanEditCell(section, {block.row, block.column}, block.cell_style)) {
        block.editable = false;
        block.editable_with_range_password = true;
      }
      if ((!block.editable && !block.editable_with_range_password) || block.sheet_value != SheetValue::kFormula) continue;
      if (block.shared_formula_id) {
        block.formula_text = doc->FormulaTooltip(block);
        if (block.formula_text.empty() || block.formula_text.size() > 8193 ||
            !AccountText(block.formula_text.size())) {
          block.editable = false;
          block.formula_text.clear();
          block.editable_with_range_password = false;
          continue;
        }
      }
      block.original_formula_value = block.Text();
      block.runs.assign(1, Run{});
      block.runs.front().text = block.formula_text;
      block.original = block.runs;
    }
  }
  for (const auto& [sheet, rows] : filter_rows) {
    const auto& filters = doc->worksheet_styles[sheet].filters;
    for (size_t i = 0; i < filters.size(); ++i)
      for (const auto& [column, rule] : filters[i].criteria)
        doc->ClassifyFilterRows(sheet, filters[i].range, rows, rule, i);
  }
  if (has_first_tab && !doc->opening_tab_slot && !doc->visible_sheets.empty())
    doc->opening_tab_slot = doc->visible_sheets.size() - 1;
  if (preview && (!preview->section || !std::ranges::binary_search(doc->visible_sheets, *preview->section))) return false;
  if (!preview && doc->sheet_tables.empty()) {
    if (auto* views = root->First(S, "customWorkbookViews")) {
      for (auto* entry : views->All(S, "customWorkbookView")) {
        auto guid = entry->Attr("guid");
        auto name = DecodeSheetString(entry->Attr("name"));
        if (!guid.empty() && !name.empty()) doc->custom_workbook_views.emplace_back(std::move(guid), std::move(name));
      }
    }
  }
  if (!preview) AddValidationInputs();
  return true;
}

bool Model::AppendWorksheets(Node* root, const std::vector<std::u16string>& names) {
  if (names.empty()) return true;
  auto* sheets = root->First(S, "sheets");
  const auto rels_path = package->RelationshipPart(package->main);
  auto* rels = package->Part(rels_path);
  const auto* sample = Related(links, "worksheet");
  if (!sample) sample = Related(links, "chartsheet");
  if (!sheets || !rels || !sample || !doc->CanAddWorksheet()) return false;
  const std::string rel_ns = sample->type.substr(0, sample->type.rfind('/'));
  const std::string rel_type = rel_ns + "/worksheet";
  const std::string dir = package->main.substr(0, package->main.rfind('/') + 1);
  std::set<uint32_t> ids;
  for (auto* tab : sheets->All(S, "sheet")) {
    uint32_t id;
    if (base::StringToUint(tab->Attr("sheetId"), &id)) ids.insert(id);
  }
  uint32_t sheet_id = 1;
  size_t part_number = 1, rel_number = 1;
  for (const auto& name : names) {
    while (ids.contains(sheet_id)) ++sheet_id;
    std::string target, path, rid;
    do {
      target = "worksheets/sheet" + base::NumberToString(part_number++) + ".xml";
      path = dir + target;
    } while (!package->FindPart(path).empty());
    do { rid = "rId" + base::NumberToString(rel_number++); } while (links.contains(rid));
    const std::string mime = "application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml";
    if (!package->AddPart(path, "<worksheet xmlns=\"" + root->uri + "\"><sheetData/></worksheet>", mime) ||
        !doc->AddWorksheet(name)) return false;
    auto* tab = sheets->Add("sheet");
    tab->SetAttr("name", EncodeSheetString(name));
    tab->SetAttr("sheetId", base::NumberToString(sheet_id));
    // The workbook is allowed to use "r" for its SpreadsheetML elements.
    const std::string prefix = tab->name.starts_with("r:") ? "officeRel" : "r";
    tab->SetAttr("xmlns:" + prefix, rel_ns, "http://www.w3.org/2000/xmlns/");
    tab->SetAttr(prefix + ":id", rid, rel_ns);
    auto* rel = rels->Add("Relationship");
    rel->SetAttr("Id", rid);
    rel->SetAttr("Type", rel_type);
    rel->SetAttr("Target", target);
    links.emplace(rid, Relationship{rel_type, path, false});
    worksheets.push_back(path);
    sheet_ids.push_back(base::NumberToString(sheet_id++));
    modified.insert(path);
  }
  modified.insert(package->main);
  modified.insert(rels_path);
  modified.insert("[Content_Types].xml");
  return true;
}

void Model::AddValidationInputs() {
  // Excel often omits <c> for an empty input. Materialize small forms after
  // reading physical cells, so large sqrefs cannot crowd out workbook data.
  constexpr size_t kMaxBlankInputs = 4096;
  struct Input { size_t position; Block block; Binding binding; };
  std::vector<Input> inputs;
  auto& cells = doc->blocks;
  auto key = [](const Block& cell) { return std::tuple(cell.section, cell.row, cell.column); };
  for (size_t sheet : doc->visible_sheets) {
    const auto& styles = doc->worksheet_styles[sheet];
    std::set<CellAddress> targets;
    std::optional<CellAddress> opening;
    if (sheet == doc->opening_sheet) opening = styles.Anchor(styles.active_cell);
    for (const auto& rule : styles.validations) {
      if (!rule.HasValidationUI()) continue;
      for (const auto& range : rule.ranges) {
        const int64_t area = int64_t(range.last.row - range.first.row + 1) *
                             (range.last.column - range.first.column + 1);
        if (targets.size() >= kMaxBlankInputs) break;
        if (area > static_cast<int64_t>(kMaxBlankInputs)) { targets.insert(range.first); continue; }
        for (int r = range.first.row; r <= range.last.row && targets.size() < kMaxBlankInputs; ++r)
          for (int c = range.first.column; c <= range.last.column && targets.size() < kMaxBlankInputs; ++c)
            targets.insert({r, c});
      }
    }
    if (opening) targets.insert(*opening);
    for (CellAddress address : targets) {
      if (styles.scalars->contains(address)) continue;
      if (cells.size() + inputs.size() >= kMaxDocumentBlocks) break;
      if (inputs.size() >= kMaxBlankInputs && address != opening) continue;
      auto where = std::tuple(sheet, address.row, address.column);
      auto it = std::ranges::lower_bound(cells, where, {}, key);
      if (it != cells.end() && key(*it) == where) continue;
      const size_t position = it - cells.begin();
      size_t style = styles.At(address);
      if (styles.Hidden(address) || styles.Anchor(address) != address) continue;
      const bool available = !doc->sheet_locked[sheet] && !styles.InPivot(address) &&
          !std::ranges::any_of(doc->reserved_cells[sheet], [&](const auto& r) { return r.Contains(address); });
      const bool editable = available && doc->CanEditCell(sheet, address, style);
      const bool password_required = available && !editable && styles.HasRangePassword(address);
      if (!editable && !password_required && address != opening) continue;
      Block block;
      block.editable = editable;
      block.editable_with_range_password = password_required;
      block.row = address.row;
      block.column = address.column;
      block.cell_style = style;
      block.sheet_value = SheetValue::kBlank;
      block.caption = base::ASCIIToUTF16(address.Name());
      if (!Add(std::move(block), Binding{worksheets[sheet]})) break;
      cells.back().section = sheet;
      inputs.push_back({position, std::move(cells.back()), std::move(bindings.back())});
      cells.pop_back();
      bindings.pop_back();
    }
  }
  if (inputs.empty()) return;
  size_t old = cells.size(), end = old + inputs.size();
  cells.resize(end);
  bindings.resize(end);
  // Merge in reverse, retaining the same source indices on open and save.
  for (auto it = inputs.rbegin(); it != inputs.rend(); ++it) {
    while (old > it->position) {
      cells[--end] = std::move(cells[--old]);
      bindings[end] = std::move(bindings[old]);
      cells[end].source_index = end;
    }
    cells[--end] = std::move(it->block);
    bindings[end] = std::move(it->binding);
    cells[end].source_index = end;
  }
}

namespace {
bool UpdateTableTotal(Model& model, size_t sheet, CellAddress address, const std::string& value, bool formula) {
  for (const auto& [name, table] : model.doc->sheet_tables) {
    if (!table.totals || table.sheet != sheet || table.range.last.row != address.row || !table.range.Contains(address)) continue;
    auto* list = First(model.package->Part(table.part), S, "tableColumns");
    if (!list) return false;
    auto columns = list->All(S, "tableColumn");
    const size_t index = address.column - table.range.first.column;
    if (index >= columns.size()) return false;
    Node* column = columns[index];
    auto* previous = column->First(S, "totalsRowFormula");
    if (formula) {
      column->SetAttr("totalsRowFunction", "custom");
      std::erase_if(column->attrs, [](const auto& a) { return a.uri.empty() && a.name == "totalsRowLabel"; });
      if (!previous) {
        auto* before = column->First(S, "xmlColumnPr");
        previous = column->Add("totalsRowFormula", before ? before : column->First(S, "extLst"));
      }
      std::erase_if(previous->attrs, [](const auto& a) { return a.uri.empty() && a.name == "array"; });
      previous->SetText(value);
    } else {
      if (previous) column->Take(previous);
      std::erase_if(column->attrs, [](const auto& a) {
        return a.uri.empty() && (a.name == "totalsRowFunction" || a.name == "totalsRowLabel");
      });
      if (!value.empty()) column->SetAttr("totalsRowLabel", value);
    }
    model.modified.insert(table.part);
  }
  return true;
}
}  // namespace

bool Model::UpdateCell(Binding& binding, const Block& block, const std::vector<Run>& runs) {
  std::u16string text;
  for (const auto& run : runs) text += run.text;
  if (!FitsExcelCell(text)) return false;
  if (!UpdateTableTotal(*this, block.section, {block.row, block.column}, EncodeSheetString(text), false)) return false;
  const auto* rule = doc->worksheet_styles[block.section].Validation({block.row, block.column});
  Node* cell = binding.container;
  if (!cell) {
    Node* row = nullptr;
    cell = EnsureCell(package->Part(binding.part), {block.row, block.column}, row);
    if (!cell) return false;
    if (auto* dimension = package->Part(binding.part)->First(S, "dimension")) package->Part(binding.part)->Take(dimension);
    std::erase_if(row->attrs, [](const Attribute& a) { return a.uri.empty() && a.name == "spans"; });
  }
  if (auto* formula = cell->First(S, "f")) {
    if (!block.original_formula_value) return false;
    formula_changes[{sheet_ids[block.section], {block.row, block.column}}] = false;
    cell->Take(formula);
    if (cell->Attr("t") == "s" && !Value(cell->First(S, "v")).empty()) {
      ClearSharedStringCounts(package->Part(strings_part));
      modified.insert(strings_part);
    }
    binding.rich = nullptr;
    binding.leaves.clear();
    if (auto* rich = cell->First(S, "is")) cell->Take(rich);
    cell->SetAttr("t", "n");
  }
  auto type = cell->Attr("t");
  auto* value = cell->First(S, "v");
  if (type == "s" && !binding.rich && Value(value).empty()) type.clear();
  auto* ext = cell->First(S, "extLst");
  const auto input_type = runs.front().input_type;
  if (!input_type && type == "d" && ExcelDateSerial(base::UTF16ToUTF8(text), doc->date1904)) {
    if (!value) value = cell->Add("v", ext);
    value->SetText(base::UTF16ToUTF8(text));
    return true;
  }
  const auto temporal = !input_type && rule ? rule->TemporalValue(base::UTF16ToUTF8(text), doc->date1904) : std::nullopt;
  auto raw = base::UTF16ToUTF8(text);
  auto number = doc->NumericCellInput(block, runs.front()) ? doc->ParseCellNumber(block.cell_style, raw) : std::nullopt;
  if (input_type == CellInputType::kBoolean || temporal || (text.empty() && input_type != CellInputType::kText) || number) {
    if (type == "s") {
      ClearSharedStringCounts(package->Part(strings_part));
      modified.insert(strings_part);
    }
    std::erase_if(cell->attrs, [](const Attribute& a) { return a.uri.empty() && a.name == "t"; });
    binding.rich = nullptr;
    binding.leaves.clear();
    if (auto* rich = cell->First(S, "is")) cell->Take(rich);
    if (text.empty()) {
      if (value) cell->Take(value);
      return true;
    }
    if (!value) value = cell->Add("v", ext);
    if (input_type == CellInputType::kBoolean) {
      cell->SetAttr("t", "b");
      raw = raw == "1" || base::EqualsCaseInsensitiveASCII(raw, "true") ? "1" : "0";
    }
    if (temporal) raw = base::NumberToString(*temporal);
    else if (number && raw.contains('/')) raw = base::NumberToString(*number);
    if (!doc->full_precision && input_type != CellInputType::kBoolean) {
      if (auto n = ParseSheetNumber(raw)) raw = base::NumberToString(doc->DisplayPrecision(block.cell_style, *n));
    }
    value->SetText(raw);
    return true;
  }
  Node* rich = binding.rich;
  if (type == "s") {
    Node* table = rich->parent;
    rich = table->Insert(rich->Clone(), table->First(S, "extLst"));
    value->SetText(base::NumberToString(shared_strings.size()));
    shared_strings.push_back(rich);
    // Both counters are optional together. A formerly unique item may now
    // be unused or equal to another rich item.
    ClearSharedStringCounts(table);
    modified.insert(strings_part);
  } else if (!rich) {
    if (value) cell->Take(value);
    cell->SetAttr("t", "inlineStr");
    rich = cell->Add("is", ext);
  }
  const auto entries = rich->All(S, "rPh");
  const auto& spans = runs.front().phonetics;
  auto span = spans.begin();
  for (size_t i = 0; i < entries.size(); ++i) {
    if (span == spans.end() || span->index != i) {
      rich->Take(entries[i]);
      continue;
    }
    entries[i]->SetAttr("sb", base::NumberToString(span->start));
    entries[i]->SetAttr("eb", base::NumberToString(span->end));
    ++span;
  }
  auto leaves = RichLeaves(rich);
  if (leaves.empty()) leaves.push_back(rich->Add("t", rich->children.empty() ? nullptr : rich->children.front().get()));
  for (size_t i = 0; i < runs.size(); ++i) leaves[i]->SetText(EncodeSheetString(runs[i].text), true);
  return true;
}

void Model::UpdateFormulaCache(Node* cell, const Calculation& result) {
  if (cell->Attr("t") == "s" && !Value(cell->First(S, "v")).empty()) {
    ClearSharedStringCounts(package->Part(strings_part));
    modified.insert(strings_part);
  }
  if (auto* rich = cell->First(S, "is")) cell->Take(rich);
  const auto* text = result ? std::get_if<std::u16string>(&result->value) : nullptr;
  const bool logical = result && std::holds_alternative<bool>(result->value);
  cell->SetAttr("t", text ? "str" : logical ? "b" : result && !result->Number() ? "e" : "n");
  auto* value = cell->First(S, "v");
  if (result) {
    if (!value) value = cell->Add("v", cell->First(S, "extLst"));
    value->SetText(text ? EncodeSheetString(*text) : result->Serialize());
  } else if (value) {
    cell->Take(value);
  }
}

void Model::DetachSharedFormulas(const ParagraphEdits& edits) {
  std::map<std::pair<size_t, unsigned>, std::set<CellAddress>> overrides;
  for (const auto& [index, edit] : edits) {
    if (edit.refresh_cache || index >= doc->blocks.size()) continue;
    const auto& block = doc->blocks[index];
    if (block.shared_formula_id)
      overrides[{block.section, *block.shared_formula_id}].insert({block.row, block.column});
  }
  auto detach = [](Node* formula) {
    std::erase_if(formula->attrs, [](const Attribute& a) {
      return a.uri.empty() && (a.name == "t" || a.name == "si" || a.name == "ref");
    });
  };
  std::map<size_t, unsigned> next_id;
  for (const auto& [key, changed] : overrides) {
    const auto& [sheet, id] = key;
    const auto& group = doc->worksheet_styles[sheet].shared_formulas.at(id);
    const bool replace_master = changed.contains(group.master);
    using Member = std::pair<CellAddress, Node*>;
    std::vector<Member> remaining;
    for (const auto& [at, cell] : shared_members.at(key)) {
      if (!group.range.Contains(at)) continue;
      auto* formula = cell->First(S, "f");
      if (changed.contains(at)) detach(formula);
      else if (replace_master) remaining.emplace_back(at, formula);
    }
    if (remaining.empty()) continue;
    // Keep a shared group compact when its master changes. Process the whole
    // save together so another edit cannot remove a newly promoted master.
    auto rebase = [&](const std::vector<Member>& members, unsigned group_id) {
      const auto [origin, master] = members.front();
      master->SetText(CopyColumnFormula(group.expression, group.master, origin));
      if (members.size() == 1) {
        detach(master);
        return;
      }
      CellAddress end = origin;
      for (const auto& [at, formula] : members) {
        end.row = std::max(end.row, at.row);
        end.column = std::max(end.column, at.column);
        if (group_id != id) formula->SetAttr("si", base::NumberToString(group_id));
      }
      master->SetAttr("ref", origin.Name() + ":" + end.Name());
    };
    if (std::ranges::all_of(remaining, [&](const Member& member) {
          return member.first.column >= remaining.front().first.column;
        })) {
      rebase(remaining, id);
      continue;
    }
    // With a hole at the upper-left corner, group each column separately
    // so every master is the upper-left cell of its own nonoverlapping range.
    std::map<int, std::vector<Member>> by_column;
    for (const auto& member : remaining) by_column[member.first.column].push_back(member);
    for (const auto& [column, members] : by_column) {
      unsigned group_id = id;
      if (column != by_column.begin()->first && members.size() > 1) {
        auto& candidate = next_id[sheet];
        while (shared_members.contains({sheet, candidate})) ++candidate;
        group_id = candidate++;
      }
      rebase(members, group_id);
    }
  }
}

bool Model::UpdateFormula(const SheetFormula& edit) {
  const auto& cmd = edit.command;
  if (!doc->CanWriteFormula(edit.sheet, cmd) || edit.sheet >= worksheets.size()) return false;
  const CellAddress dest = doc->worksheet_styles[edit.sheet].Anchor(*cmd.target);
  auto* sheet = package->Part(worksheets[edit.sheet]);
  Node* row = nullptr;
  Node* cell = EnsureCell(sheet, dest, row);
  if (!cell) return false;
  cell->SetAttr("r", dest.Name());
  UpdateFormulaCache(cell, edit.cached_result);
  auto* formula = cell->First(S, "f");
  if (!formula) {
    auto* value = cell->First(S, "v");
    formula = cell->Add("f", value ? value : cell->First(S, "extLst"));
  }
  auto expression = cmd.StorageFormula();
  if (!UpdateTableTotal(*this, edit.sheet, dest, expression, true)) return false;
  formula->SetText(expression);
  // Both hints are optional. Let readers derive the extent from actual cells.
  if (auto* dimension = sheet->First(S, "dimension")) sheet->Take(dimension);
  std::erase_if(row->attrs, [](const Attribute& a) { return a.uri.empty() && a.name == "spans"; });
  modified.insert(worksheets[edit.sheet]);
  formula_changes[{sheet_ids[edit.sheet], dest}] = true;
  return true;
}

std::optional<std::string> Model::EnsureDynamicMetadata() {
  if (!dynamic_metadata.empty()) return *dynamic_metadata.begin();
  auto* root = package->Part(package->main);
  auto* rel = Related(links, "sheetMetadata");
  std::string path;
  if (rel) path = rel->target;
  else {
    const auto* sheet = Related(links, "worksheet");
    const auto rels_path = package->RelationshipPart(package->main);
    auto* rels = package->Part(rels_path);
    if (!sheet || !rels) return {};
    unsigned n = 1;
    std::string target = "metadata.xml";
    auto directory = package->main.substr(0, package->main.rfind('/') + 1);
    while (!package->FindPart(directory + target).empty()) target = "metadata" + base::NumberToString(++n) + ".xml";
    path = directory + target;
    if (!package->AddPart(path, "<metadata xmlns=\"" + root->uri + "\"/>",
                          "application/vnd.openxmlformats-officedocument.spreadsheetml.sheetMetadata+xml")) return {};
    std::string id;
    n = 1;
    do { id = "rId" + base::NumberToString(n++); } while (links.contains(id));
    auto type = sheet->type.substr(0, sheet->type.rfind('/') + 1) + "sheetMetadata";
    auto* link = rels->Add("Relationship");
    link->SetAttr("Type", type);
    link->SetAttr("Target", target);
    link->SetAttr("Id", id);
    links.emplace(id, Relationship{type, path, false});
    modified.insert(rels_path);
    modified.insert("[Content_Types].xml");
  }
  auto* meta = package->Part(path);
  if (!meta || !meta->Is(S, "metadata")) return {};
  auto* types = meta->First(S, "metadataTypes");
  if (!types) types = meta->Add("metadataTypes", meta->children.empty() ? nullptr : meta->children.front().get());
  auto defs = types->All(S, "metadataType");
  size_t type_id = 1;
  while (type_id <= defs.size() && defs[type_id - 1]->Attr("name") != "XLDAPR") ++type_id;
  if (type_id > defs.size()) {
    auto* type = types->Add("metadataType");
    type->SetAttr("name", "XLDAPR");
    type->SetAttr("minSupportedVersion", "120000");
    for (auto flag : {"copy", "pasteAll", "pasteValues", "merge", "splitFirst", "rowColShift", "clearFormats",
                      "clearComments", "assign", "coerce", "cellMeta"}) type->SetAttr(flag, "1");
    types->SetAttr("count", base::NumberToString(type_id));
  }
  Node* future = nullptr;
  Node* before = nullptr;
  for (const auto& entry : meta->children) {
    if (entry->Is(S, "futureMetadata") && entry->Attr("name") == "XLDAPR") future = entry.get();
    if (!before && (entry->Is(S, "cellMetadata") || entry->Is(S, "valueMetadata") || entry->Is(S, "extLst"))) before = entry.get();
  }
  if (!future) { future = meta->Add("futureMetadata", before); future->SetAttr("name", "XLDAPR"); }
  const size_t record = future->All(S, "bk").size();
  auto* ext = future->Add("bk", future->First(S, "extLst"))->Add("extLst")->Add("ext");
  ext->SetAttr("uri", "{bdbb8cdc-fa1e-496e-a857-3c3f30c029c3}");
  auto* prop = ext->Add("dynamicArrayProperties");
  prop->uri = "http://schemas.microsoft.com/office/spreadsheetml/2017/dynamicarray";
  prop->name = "xda:dynamicArrayProperties";
  prop->SetAttr("xmlns:xda", prop->uri, "http://www.w3.org/2000/xmlns/");
  prop->SetAttr("fDynamic", "1");
  prop->SetAttr("fCollapsed", "0");
  future->SetAttr("count", base::NumberToString(record + 1));
  auto* cells = meta->First(S, "cellMetadata");
  if (!cells) cells = meta->Add("cellMetadata", meta->First(S, "valueMetadata") ? meta->First(S, "valueMetadata") : meta->First(S, "extLst"));
  auto id = base::NumberToString(cells->All(S, "bk").size() + 1);
  auto* rc = cells->Add("bk")->Add("rc");
  rc->SetAttr("t", base::NumberToString(type_id));
  rc->SetAttr("v", base::NumberToString(record));
  cells->SetAttr("count", id);
  modified.insert(path);
  dynamic_metadata.insert(id);
  return id;
}

bool Model::WriteLookupArrays(const DocumentEdits& edits) {
  std::set<DocumentEdits::CellKey> edited;
  for (const auto& [i, change] : edits.blocks) {
    if (change.refresh_cache) continue;
    if (change.sheet_formula && change.sheet_formula->command.target)
      edited.emplace(change.sheet_formula->sheet, *change.sheet_formula->command.target);
    else if (change.new_cell) edited.insert(*change.new_cell);
    else if (i < doc->blocks.size()) edited.emplace(doc->blocks[i].section, CellAddress{doc->blocks[i].row, doc->blocks[i].column});
  }
  std::set<DocumentEdits::CellKey> occupied;
  for (const auto& [key, array] : edits.lookup_arrays) {
    for (size_t i = 0; i < array.values.size(); ++i)
      occupied.emplace(key.first, array.AddressAt(key.second, int(i)));
  }
  size_t indexed_sheet = SIZE_MAX;
  std::map<int, Node*> rows;
  for (const auto& [key, array] : edits.lookup_arrays) {
    const auto& values = array.values;
    const auto& [sheet, origin] = key;
    const auto end = array.Range(origin).last;
    if (sheet >= worksheets.size() || !CellRange{origin, end}.IsValid()) return false;
    auto* xml = package->Part(worksheets[sheet]);
    auto* data = First(xml, S, "sheetData");
    if (!data) return false;
    if (indexed_sheet != sheet) {
      rows.clear();
      indexed_sheet = sheet;
      int number = 0;
      for (auto* row : data->All(S, "row")) {
        int next = number + 1;
        const auto ref = row->Attr("r");
        if ((!ref.empty() && !base::StringToInt(ref, &next)) || next <= number || next > SheetRowGeometry::kLastRow)
          return false;
        number = next;
        rows.emplace(number, row);
      }
    }
    auto ensure = [&](CellAddress address) -> Node* {
      auto it = rows.lower_bound(address.row);
      Node* row;
      if (it != rows.end() && it->first == address.row) row = it->second;
      else {
        if (it != rows.end() && it->second->Attr("r").empty())
          it->second->SetAttr("r", base::NumberToString(it->first));
        row = data->Add("row", it == rows.end() ? nullptr : it->second);
        row->SetAttr("r", base::NumberToString(address.row));
        rows.emplace_hint(it, address.row, row);
      }
      std::erase_if(row->attrs, [](const auto& a) { return a.name == "spans"; });
      return EnsureCellInRow(row, address);
    };
    auto* anchor = ensure(origin);
    if (!anchor) return false;
    auto* formula = anchor->First(S, "f");
    auto previous = doc->worksheet_styles[sheet].lookup_arrays.find(origin);
    auto& arrays = doc->worksheet_styles[sheet].lookup_arrays;
    const auto& tables = doc->worksheet_styles[sheet].data_tables;
    auto table = tables.find(origin);
    if (table != tables.end()) {
      if (!formula || formula->Attr("t") != "dataTable" ||
          table->second.results != CellRange{origin, end} || values.empty()) return false;
      for (size_t i = 0; i < values.size(); ++i) {
        auto* cell = i ? ensure(array.AddressAt(origin, int(i))) : anchor;
        if (!cell || (i && cell->First(S, "f"))) return false;
        UpdateFormulaCache(cell, values[i]);
      }
      modified.insert(worksheets[sheet]);
      continue;
    }
    const bool fixed = doc->worksheet_styles[sheet].fixed_formula_arrays.contains(origin);
    if (fixed && (!formula || previous == arrays.end() || values.empty() ||
        CellRange{origin, end} != previous->second || formula->Attr("t") != "array")) return false;
    if (previous != arrays.end()) {
      // Large sequences store the anchor and formula extent. Clear only
      // existing XML caches when shrinking a file previously saved by Excel.
      if (previous->second.CellCount() > int64_t(kMaxDocumentBlocks)) {
        for (auto it = rows.lower_bound(origin.row); it != rows.end() && it->first <= previous->second.last.row; ++it) {
          auto* row = it->second;
          const bool packed = row->children.size() == 1 && row->children.front()->name == "#packed";
          if (!row->UnpackRowChildren()) return false;
          int column = -1;
          for (auto* child : row->All(S, "c")) {
            ++column;
            if (auto ref = child->Attr("r"); !ref.empty()) {
              auto addr = CellAddress::Parse(ref);
              if (!addr || addr->row != it->first) return false;
              column = addr->column;
            }
            CellAddress addr{it->first, column};
            if (addr == origin || !previous->second.Contains(addr) || edited.contains({sheet, addr}) ||
                occupied.contains({sheet, addr}) || child->First(S, "f")) continue;
            Calculation cached;
            if (array.sequence && array.Range(origin).Contains(addr)) cached = array.SequenceValue(origin, addr);
            UpdateFormulaCache(child, cached);
          }
          if (packed) row->PackRowChildren();
        }
      } else for (int offset = 1; offset < previous->second.CellCount(); ++offset) {
        auto address = previous->second.AddressAt(offset);
        if (edited.contains({sheet, address}) || occupied.contains({sheet, address})) continue;
        auto* child = ensure(address);
        if (!child || child->First(S, "f")) return false;
        UpdateFormulaCache(child, {});
      }
    }
    if (values.empty()) {
      if (dynamic_metadata.contains(anchor->Attr("cm"))) std::erase_if(anchor->attrs, [](const auto& a) { return a.name == "cm"; });
      if (formula && previous != arrays.end()) std::erase_if(formula->attrs, [](const auto& a) { return a.name == "ref" || a.name == "t"; });
    } else {
      if (!fixed) {
        auto id = EnsureDynamicMetadata();
        if (!formula || !id || (!anchor->Attr("cm").empty() && !dynamic_metadata.contains(anchor->Attr("cm")))) return false;
        anchor->SetAttr("cm", *id);
        formula->SetAttr("t", "array");
        formula->SetAttr("ref", origin == end ? origin.Name() : origin.Name() + ":" + end.Name());
      }
      for (size_t n = 0; n < values.size(); ++n) {
        auto* cell = n ? ensure(array.AddressAt(origin, int(n))) : anchor;
        if (!cell || (n && cell->First(S, "f"))) return false;
        UpdateFormulaCache(cell, values[n]);
      }
    }
    if (auto* dim = xml->First(S, "dimension")) xml->Take(dim);
    modified.insert(worksheets[sheet]);
  }
  return true;
}

bool Model::UpdateCalculationChain() {
  const auto* link = Related(links, "calcChain");
  if (!link || formula_changes.empty()) return true;
  auto* chain = package->Part(link->target);
  if (!chain || !chain->Is(S, "calcChain")) return false;
  std::string active = "0", retained = "0";
  bool changed = false;
  std::erase_if(chain->children, [&](const auto& entry) {
    if (!entry->Is(S, "c")) return false;
    if (!entry->Attr("i").empty()) active = entry->Attr("i");
    if (auto address = CellAddress::Parse(entry->Attr("r"))) {
      const auto it = formula_changes.find({active, *address});
      if (it != formula_changes.end()) {
        if (!it->second) { changed = true; return true; }
        formula_changes.erase(it);
      }
    }
    if (active != retained && entry->Attr("i").empty()) entry->SetAttr("i", active);
    retained = active;
    return false;
  });
  for (const auto& [key, add] : formula_changes) {
    if (!add) continue;
    auto* entry = chain->Add("c", chain->First(S, "extLst"));
    entry->SetAttr("r", key.second.Name());
    entry->SetAttr("i", key.first);
    changed = true;
  }
  if (!changed) return true;
  if (chain->First(S, "c")) {
    modified.insert(link->target);
    return true;
  }
  // An empty calcChain is invalid. Drop the optional part and its references.
  const auto rels_path = package->RelationshipPart(package->main);
  auto* rels = package->Part(rels_path);
  if (!rels) return false;
  for (auto* entry : rels->All(Ns::kPackageRel, "Relationship")) {
    const auto it = links.find(entry->Attr("Id"));
    if (it != links.end() && &it->second == link) rels->Take(entry);
  }
  modified.insert(rels_path);
  auto* types = package->Part("[Content_Types].xml");
  for (auto* entry : types->All(Ns::kTypes, "Override")) {
    if (base::EqualsCaseInsensitiveASCII(entry->Attr("PartName"), "/" + link->target)) {
      types->Take(entry);
      modified.insert("[Content_Types].xml");
    }
  }
  package->removed_parts.insert(link->target);
  return true;
}

bool Model::EnsureStylesPart(std::string& path) {
  const auto* link = Related(links, "styles");
  if (link) {
    path = link->target;
  } else {
    // A workbook with only default formatting may omit its styles part.
    const auto* sample = Related(links, "worksheet");
    const auto rels_path = package->RelationshipPart(package->main);
    auto* rels = package->Part(rels_path);
    if (!sample || !rels) return false;
    const auto dir = package->main.substr(0, package->main.rfind('/') + 1);
    std::string target = "styles.xml";
    for (size_t n = 1; !package->FindPart(dir + target).empty(); ++n)
      target = "styles" + base::NumberToString(n) + ".xml";
    path = dir + target;
    const auto* workbook = package->Part(package->main);
    const std::string xml = "<styleSheet xmlns=\"" + workbook->uri +
        "\"><fonts count=\"1\"><font/></fonts><fills count=\"2\"><fill><patternFill patternType=\"none\"/></fill>"
        "<fill><patternFill patternType=\"gray125\"/></fill></fills><borders count=\"1\"><border/></borders></styleSheet>";
    if (!package->AddPart(path, xml, "application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml")) return false;
    size_t n = 1;
    while (links.contains("rId" + base::NumberToString(n))) ++n;
    auto* rel = rels->Add("Relationship");
    rel->SetAttr("Id", "rId" + base::NumberToString(n));
    rel->SetAttr("Target", target);
    const auto type = sample->type.substr(0, sample->type.rfind('/') + 1) + "styles";
    rel->SetAttr("Type", type);
    links.emplace(rel->Attr("Id"), Relationship{type, path, false});
    modified.insert(rels_path);
    modified.insert("[Content_Types].xml");
  }
  return true;
}

bool Model::WriteCellFormats(const DocumentEdits& edits) {
  std::string path;
  if (!EnsureStylesPart(path)) return false;
  auto* styles = package->Part(path);
  if (!styles) return false;
  if (!edits.number_formats.empty()) {
    auto* custom = styles->First(S, "numFmts");
    if (!custom) custom = styles->Add("numFmts", styles->children.empty() ? nullptr : styles->children.front().get());
    const auto existing = custom->All(S, "numFmt");
    std::map<int, std::string> codes;
    for (auto* item : existing) {
      int id;
      if (base::StringToInt(item->Attr("numFmtId"), &id)) codes[id] = item->Attr("formatCode");
    }
    size_t count = existing.size();
    for (const auto& [id, code] : edits.number_formats) {
      if (auto found = codes.find(id); found != codes.end()) {
        if (code != found->second) return false;
        continue;
      }
      auto* item = custom->Add("numFmt", custom->First(S, "extLst"));
      item->SetAttr("numFmtId", base::NumberToString(id));
      item->SetAttr("formatCode", code);
      ++count;
    }
    custom->SetAttr("count", base::NumberToString(count));
  }
  auto* formats = styles->First(S, "cellXfs");
  if (!formats) {
    Node* before = nullptr;
    for (auto name : {"cellStyles", "dxfs", "tableStyles", "colors", "extLst"}) {
      before = styles->First(S, name);
      if (before) break;
    }
    formats = styles->Add("cellXfs", before);
  }
  if (!formats->First(S, "xf")) formats->Add("xf", formats->First(S, "extLst"));
  const auto originals = formats->All(S, "xf");
  auto* parents_node = styles->First(S, "cellStyleXfs");
  const auto parents = parents_node ? parents_node->All(S, "xf") : std::vector<Node*>();
  auto* fonts = styles->First(S, "fonts");
  auto original_fonts = fonts ? fonts->All(S, "font") : std::vector<Node*>();
  // Different number formats or alignments may share the same derived font.
  std::map<std::pair<size_t, CellFontEdit>, size_t> added_fonts;
  auto* fills = styles->First(S, "fills");
  size_t fill_count = fills ? fills->All(S, "fill").size() : 0;
  std::map<SheetPaint, size_t> added_fills;
  auto write_color = [](Node* node, const SheetPaint& paint) {
    if (paint.theme) {
      node->SetAttr("theme", base::NumberToString(paint.theme->slot));
      if (paint.theme->tint != 0) node->SetAttr("tint", base::NumberToString(paint.theme->tint));
    } else if (paint.rgb) node->SetAttr("rgb", base::StringPrintf("FF%06X", *paint.rgb));
    else node->SetAttr("auto", "1");
  };
  std::map<CellStyleEdit, size_t> added;
  for (const auto& [location, format] : edits.cell_formats) {
    const auto& [section, address] = location;
    if (format.original >= originals.size()) return false;
    if (!doc->CanFormatSheetCell(section)) {
      auto input_style = CellStyleEdit{format.original};
      input_style.quote_prefix = format.quote_prefix;
      if (!format.quote_prefix || format != input_style || !doc->CanEditCell(section, address, format.original)) return false;
    }
    auto [entry, insert] = added.try_emplace(format, originals.size() + added.size());
    if (insert) {
      auto xf = originals[format.original]->Clone();
      if (format.quote_prefix) xf->SetAttr("quotePrefix", *format.quote_prefix ? "1" : "0");
      size_t parent_id;
      Node* parent = nullptr;
      if (base::StringToSizeT(xf->Attr("xfId"), &parent_id) && parent_id < parents.size()) parent = parents[parent_id];
      if (format.number) {
        xf->SetAttr("numFmtId", base::NumberToString(*format.number));
        xf->SetAttr("applyNumberFormat", "1");
      }
      if (format.font != CellFontEdit{}) {
        std::string font_id = xf->Attr("fontId");
        if (!SheetFlag(xf.get(), "applyFont", !font_id.empty())) font_id = Attr(parent, "fontId");
        size_t source = 0;
        if (!font_id.empty() && !base::StringToSizeT(font_id, &source)) return false;
        if (!fonts) {
          Node* before = nullptr;
          for (const auto& child : styles->children)
            if (!child->Is(S, "numFmts")) { before = child.get(); break; }
          fonts = styles->Add("fonts", before);
        }
        if (original_fonts.empty()) original_fonts.push_back(fonts->Add("font"));
        if (source >= original_fonts.size()) return false;
        auto [font, create] = added_fonts.try_emplace(
            std::make_pair(source, format.font), original_fonts.size() + added_fonts.size());
        if (create) {
          auto copy = original_fonts[source]->Clone();
          auto change = [&](const char* tag, std::optional<bool> value, const char* on, const char* off) {
            if (!value) return;
            auto* item = copy->First(S, tag);
            if (!item) item = copy->Add(tag, copy->First(S, "extLst"));
            item->SetAttr("val", *value ? on : off);
          };
          change("b", format.font.bold, "1", "0");
          change("i", format.font.italic, "1", "0");
          auto property = [&](const char* tag) {
            auto* item = copy->First(S, tag);
            return item ? item : copy->Add(tag, copy->First(S, "extLst"));
          };
          if (format.font.underline) {
            constexpr std::array names{"none", "single", "double", "singleAccounting", "doubleAccounting"};
            property("u")->SetAttr("val", names[static_cast<size_t>(*format.font.underline)]);
          }
          if (!format.font.family.empty()) {
            property("name")->SetAttr("val", format.font.family);
            if (auto* scheme = copy->First(S, "scheme")) copy->Take(scheme);
          }
          if (format.font.points) property("sz")->SetAttr("val", base::NumberToString(*format.font.points));
          if (format.font.color) {
            if (auto* prior = copy->First(S, "color")) copy->Take(prior);
            write_color(property("color"), *format.font.color);
          }
          fonts->Insert(std::move(copy), fonts->First(S, "extLst"));
          fonts->SetAttr("count", base::NumberToString(original_fonts.size() + added_fonts.size()));
        }
        xf->SetAttr("fontId", base::NumberToString(font->second));
        xf->SetAttr("applyFont", "1");
      }
      if (format.fill) {
        if (!fills) {
          Node* before = nullptr;
          for (const auto& child : styles->children) {
            if (!child->Is(S, "numFmts") && !child->Is(S, "fonts")) { before = child.get(); break; }
          }
          fills = styles->Add("fills", before);
        }
        while (fill_count < 2) {
          auto* fill = fills->Add("fill", fills->First(S, "extLst"));
          fill->Add("patternFill")->SetAttr("patternType", fill_count++ ? "gray125" : "none");
        }
        auto [fill_id, create] = added_fills.try_emplace(*format.fill, fill_count);
        if (create) {
          auto* pattern = fills->Add("fill", fills->First(S, "extLst"))->Add("patternFill");
          pattern->SetAttr("patternType", format.fill->rgb ? "solid" : "none");
          if (format.fill->rgb) write_color(pattern->Add("fgColor"), *format.fill);
          fills->SetAttr("count", base::NumberToString(++fill_count));
        }
        xf->SetAttr("fillId", base::NumberToString(fill_id->second));
        xf->SetAttr("applyFill", "1");
      }
      if (format.wrap || !format.horizontal.empty() || !format.vertical.empty()) {
        auto* alignment = xf->First(S, "alignment");
        if (!SheetFlag(xf.get(), "applyAlignment", alignment && !parent)) {
          if (alignment) xf->Take(alignment);
          auto* inherited = SheetFlag(parent, "applyAlignment", true) ? First(parent, S, "alignment") : nullptr;
          alignment = inherited ? xf->Insert(inherited->Clone(), xf->children.empty() ? nullptr : xf->children.front().get()) : nullptr;
        }
        if (!alignment) alignment = xf->Add("alignment", xf->children.empty() ? nullptr : xf->children.front().get());
        if (format.wrap) alignment->SetAttr("wrapText", *format.wrap ? "1" : "0");
        if (!format.horizontal.empty()) alignment->SetAttr("horizontal", format.horizontal);
        if (!format.vertical.empty()) alignment->SetAttr("vertical", format.vertical);
        xf->SetAttr("applyAlignment", "1");
      }
      formats->Insert(std::move(xf), formats->First(S, "extLst"));
    }
    auto* sheet = package->Part(worksheets[section]);
    Node* row = nullptr;
    auto* cell = EnsureCell(sheet, address, row);
    if (!cell) return false;
    cell->SetAttr("s", base::NumberToString(entry->second));
    if (auto* dimension = sheet->First(S, "dimension")) sheet->Take(dimension);
    std::erase_if(row->attrs, [](const Attribute& a) { return a.uri.empty() && a.name == "spans"; });
    modified.insert(worksheets[section]);
  }
  formats->SetAttr("count", base::NumberToString(originals.size() + added.size()));
  modified.insert(path);
  return true;
}

bool Model::SetTableAppearance(const DocumentEdits::TableAppearance& edit) {
  auto* table = package->Part(edit.part);
  if (!table || !table->Is(S, "table")) return false;
  if (edit.name) {
    bool known = false;
    for (auto [prefix, maximum] : {std::pair{"TableStyleLight", 21}, {"TableStyleMedium", 28}, {"TableStyleDark", 11}}) {
      const std::string_view name(*edit.name);
      int number;
      if (name.starts_with(prefix) && base::StringToInt(name.substr(std::string_view(prefix).size()), &number) &&
          number >= 1 && number <= maximum && *edit.name == prefix + base::NumberToString(number)) known = true;
    }
    if (!known) {
      const auto* styles = Related(links, "styles");
      auto* definitions = styles ? First(package->Part(styles->target), S, "tableStyles") : nullptr;
      if (definitions) for (auto* style : definitions->All(S, "tableStyle"))
        if (style->Attr("name") == *edit.name && SheetFlag(style, "table", true)) known = true;
      if (!known) return false;
    }
  }
  auto* style = chart_xml::Element(table, "tableStyleInfo", " extLst ");
  if (edit.name) style->SetAttr("name", *edit.name);
  for (const auto& [key, value] : edit.flags) style->SetAttr(key, value ? "1" : "0");
  modified.insert(edit.part);
  return true;
}

bool Model::CreateSheetTable(const DocumentEdits::NewSheetTable& edit) {
  if (edit.sheet >= worksheets.size() || !edit.range.IsValid() ||
      edit.columns.size() != static_cast<size_t>(edit.range.Width())) return false;
  const auto& sheet_path = worksheets[edit.sheet];
  auto* sheet = package->Part(sheet_path);
  if (!First(sheet, S, "sheetData") || doc->worksheet_styles[edit.sheet].protected_contents) return false;
  constexpr char kType[] = "application/vnd.openxmlformats-officedocument.spreadsheetml.table+xml";
  std::set<unsigned> ids;
  const auto folded = base::i18n::FoldCase(edit.name);
  for (const auto& [path, bytes] : package->data->parts) {
    if (package->Type(path) != kType) continue;
    auto* existing = package->Part(path);
    unsigned id;
    if (!existing || !base::StringToUint(existing->Attr("id"), &id) ||
        folded == base::i18n::FoldCase(DecodeSheetString(existing->Attr("displayName"))) ||
        folded == base::i18n::FoldCase(DecodeSheetString(existing->Attr("name")))) return false;
    ids.insert(id);
  }
  unsigned id = 1;
  while (ids.contains(id)) ++id;
  const auto path = chart_xml::NewPart(*package, package->main, "tables/table");
  if (!package->AddPart(path, "<table xmlns=\"" + sheet->uri + "\"/>", kType)) return false;
  auto* table = package->Part(path);
  const auto name = EncodeSheetString(edit.name);
  const auto address = edit.range.first.Name() + ":" + edit.range.last.Name();
  table->SetAttr("id", base::NumberToString(id));
  table->SetAttr("name", name);
  table->SetAttr("displayName", name);
  table->SetAttr("ref", address);
  table->SetAttr("totalsRowShown", "0");
  if (edit.headers) table->Add("autoFilter")->SetAttr("ref", address);
  else table->SetAttr("headerRowCount", "0");
  auto* columns = table->Add("tableColumns");
  columns->SetAttr("count", base::NumberToString(edit.columns.size()));
  for (size_t i = 0; i < edit.columns.size(); ++i) {
    auto* column = columns->Add("tableColumn");
    column->SetAttr("id", base::NumberToString(i + 1));
    column->SetAttr("name", EncodeSheetString(edit.columns[i]));
  }
  auto* style = table->Add("tableStyleInfo");
  style->SetAttr("name", "TableStyleMedium2");
  style->SetAttr("showRowStripes", "1");
  auto* parts = chart_xml::Element(sheet, "tableParts", " extLst ");
  auto* ref = parts->Add("tablePart");
  parts->SetAttr("count", base::NumberToString(parts->All(S, "tablePart").size()));
  const std::string rel_ns = sheet->uri.starts_with("http://purl.oclc.org/") ?
      "http://purl.oclc.org/ooxml/officeDocument/relationships" : "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
  if (!chart_xml::LinkPart(*this, sheet_path, ref, rel_ns, "table", path)) return false;
  modified.insert(path);
  modified.insert(sheet_path);
  modified.insert("[Content_Types].xml");
  return true;
}

bool Model::ExtendTable(size_t sheet, CellAddress selection, bool select_row) {
  const auto* table = doc->TableToExtend(sheet, selection);
  if (!table || sheet >= worksheets.size()) return false;
  auto* part = package->Part(table->part);
  auto* worksheet = package->Part(worksheets[sheet]);
  if (!part || !First(worksheet, S, "sheetData")) return false;
  const int last = table->range.last.row;
  const int data_row = last + 1 - table->totals;
  const auto padding = ReadBorderPadding(worksheet, *doc, sheet, data_row, last + 1);
  if (!padding) return false;
  auto resized = [&](Node* element, int bottom) {
    if (!element) return;
    auto range = CellRange::Parse(element->Attr("ref"));
    if (range && range->last.row == bottom) {
      ++range->last.row;
      element->SetAttr("ref", range->first.Name() + ":" + range->last.Name());
    }
  };
  // Resolve implicit cell addresses once, before inserting anything in either
  // row. Rows may still contain packed XML when the workbook is being saved.
  using Cells = std::map<int, Node*>;
  auto index_row = [](Node* row, int number, Cells& cells) {
    if (!row || !row->UnpackRowChildren()) return false;
    int column = -1;
    for (auto* cell : row->All(S, "c")) {
      auto ref = cell->Attr("r");
      if (ref.empty()) {
        cell->SetAttr("r", CellAddress{number, ++column}.Name());
      } else {
        auto address = CellAddress::Parse(ref);
        if (!address || address->row != number || address->column <= column) return false;
        column = address->column;
      }
      cells.emplace(column, cell);
    }
    std::erase_if(row->attrs, [](const auto& a) { return a.uri.empty() && a.name == "spans"; });
    return true;
  };
  auto ensure = [](Node* row, Cells& cells, CellAddress address) {
    auto it = cells.lower_bound(address.column);
    if (it != cells.end() && it->first == address.column) return it->second;
    auto* cell = row->Add("c", it == cells.end() ? row->First(S, "extLst") : it->second);
    cell->SetAttr("r", address.Name());
    cells.emplace_hint(it, address.column, cell);
    return cell;
  };
  auto* row = EnsureRow(worksheet, data_row);
  Cells cells;
  if (!index_row(row, data_row, cells)) return false;
  // Preserve pre-existing values in the extension as calculated-column exceptions.
  // A totals row, when present, needs a vacant destination.
  if (table->totals) {
    auto* bottom = EnsureRow(worksheet, last + 1);
    Cells dest;
    if (!index_row(bottom, last + 1, dest)) return false;
    for (auto it = dest.lower_bound(table->range.first.column); it != dest.end() && it->first <= table->range.last.column; ++it)
      if (!it->second->children.empty()) return false;
    for (auto it = cells.lower_bound(table->range.first.column); it != cells.end() && it->first <= table->range.last.column; ++it) {
      auto [col, from] = *it;
      const CellAddress address{last + 1, col};
      auto* to = ensure(bottom, dest, address);
      auto* f = from->First(S, "f");
      const CellAddress old{last, col};
      if (f && f->Attr("t") == "array") {
        const auto range = CellRange::Parse(f->Attr("ref"));
        if (!range || range->first != old || range->last != old) return false;
        f->SetAttr("ref", address.Name());
      } else if (f && !f->Attr("t").empty() && f->Attr("t") != "normal") return false;
      to->attrs = from->attrs;
      // The destination may have a different namespace scope.
      for (const auto& attr : row->attrs)
        if (attr.uri == "http://www.w3.org/2000/xmlns/" &&
            !std::ranges::any_of(to->attrs, [&](const auto& a) { return a.name == attr.name; }))
          to->SetAttr(attr.name, attr.value, attr.uri);
      to->name = from->name;
      to->SetAttr("r", address.Name());
      for (auto& child : from->children) to->Insert(std::move(child));
      from->children.clear();
      std::erase_if(from->attrs, [](const auto& attr) { return attr.uri.empty() && attr.name != "r"; });
      if (f) {
        formula_changes[{sheet_ids[sheet], old}] = false;
        formula_changes[{sheet_ids[sheet], address}] = true;
      }
    }
  }
  for (const auto& [column, formula] : table->calculated_columns) {
    const CellAddress address{data_row, column};
    auto* cell = ensure(row, cells, address);
    if (cell->First(S, "v") || cell->First(S, "is") || cell->First(S, "f")) continue;
    auto* f = cell->Add("f", cell->First(S, "extLst"));
    if (formula.array) {
      f->SetAttr("t", "array");
      f->SetAttr("ref", address.Name());
    }
    f->SetText(CopyColumnFormula(formula.expression, {table->range.first.row + table->headers, column}, address));
    cell->SetAttr("t", "n");
    formula_changes[{sheet_ids[sheet], address}] = true;
  }
  resized(part, last);
  auto* filter = part->First(S, "autoFilter");
  resized(filter, last - table->totals);
  for (auto* sort : {part->First(S, "sortState"), First(filter, S, "sortState")}) {
    if (!sort) continue;
    resized(sort, last - table->totals);
    for (auto* condition : sort->All(S, "sortCondition")) resized(condition, last - table->totals);
  }
  if (auto* dimension = worksheet->First(S, "dimension")) worksheet->Take(dimension);
  if (!UpdateBorderHeights(worksheet, *doc, sheet, data_row, last + 1, *padding)) return false;
  modified.insert(table->part);
  modified.insert(worksheets[sheet]);
  return !select_row || WriteSheetSelection(sheet, {{data_row, selection.column}, {}, {}, {}});
}

bool Model::ReapplySort(size_t sheet, const WorksheetStyles::Filter& filter) {
  const auto& styles = doc->worksheet_styles[sheet];
  if (!filter.sort_range || filter.sort_keys.empty() || styles.protected_contents || doc->sheet_locked[sheet]) return false;
  CellRange area = *filter.sort_range;
  if (!filter.part.empty()) area.first.row = std::max(area.first.row, filter.range.first.row + 1);
  if (!area.IsValid() || !filter.range.Contains(area.first) || !filter.range.Contains(area.last)) return false;
  auto intersects = [&](const CellRange& r) {
    return r.first.row <= area.last.row && r.last.row >= area.first.row &&
           r.first.column <= area.last.column && r.last.column >= area.first.column;
  };
  if (std::ranges::any_of(styles.merges, intersects) || std::ranges::any_of(doc->reserved_cells[sheet], intersects) ||
      std::ranges::any_of(styles.lookup_arrays, [&](const auto& item) { return intersects(item.second); }) ||
      std::ranges::any_of(styles.pivots, [&](const auto& p) { return intersects(p.result); }) ||
      std::ranges::any_of(styles.notes, [&](const auto& item) { return area.Contains(item.first); })) return false;
  auto* worksheet = package->Part(worksheets[sheet]);
  auto* data = First(worksheet, S, "sheetData");
  if (!data) return false;
  if (auto* hyperlinks = worksheet->First(S, "hyperlinks")) {
    for (auto* link : hyperlinks->All(S, "hyperlink")) {
      auto range = CellRange::Parse(link->Attr("ref"));
      if (!range || intersects(*range)) return false;
    }
  }
  const bool horizontal = filter.sort_columns;
  const int first_track = horizontal ? area.first.column : area.first.row;
  const int last_track = horizontal ? area.last.column : area.last.row;
  const size_t size = last_track - first_track + 1;
  if (size > kMaxDocumentBlocks / filter.sort_keys.size()) return false;
  struct Key {
    int custom = INT_MAX;
    std::variant<double, std::u16string, bool, std::monostate> value = std::monostate{};
  };
  std::vector<std::vector<Key>> keys;
  auto normalize = [&](std::u16string value) { return filter.case_sensitive ? value : base::i18n::FoldCase(value); };
  for (const auto& spec : filter.sort_keys) {
    if (spec.index < (horizontal ? area.first.row : area.first.column) ||
        spec.index > (horizontal ? area.last.row : area.last.column)) return false;
    auto& column = keys.emplace_back(size);
    bool color = spec.by == "cellColor" || spec.by == "fontColor", icon = spec.by == "icon";
    const bool fill = spec.by == "cellColor";
    std::optional<uint32_t> target;
    if (color) {
      if (spec.format < 0 || size_t(spec.format) >= doc->differential_styles.size()) return false;
      const auto& dxf = doc->differential_styles[spec.format];
      target = fill ? dxf.fill : dxf.foreground;
    } else if (!icon && !spec.by.empty() && spec.by != "value") return false;
    auto family = IconFamily(spec.icon_set);
    if (icon && spec.icon != -1 && (!family || spec.icon < 0 || size_t(spec.icon) >= IconLevels(*family))) return false;
    if (color || icon) for (auto& key : column) key.value = icon ? spec.icon != -1 : target.has_value();
    std::map<std::u16string, int> ranks;
    for (const auto& item : base::SplitString(spec.custom_list, u",", base::KEEP_WHITESPACE, base::SPLIT_WANT_NONEMPTY))
      ranks.try_emplace(normalize(item), int(ranks.size()));
    CellRange key_range = area;
    if (horizontal) key_range.first.row = key_range.last.row = spec.index;
    else key_range.first.column = key_range.last.column = spec.index;
    if (!doc->VisitSheetCells(sheet, key_range, [&](const Block& cell) {
      auto& key = column[(horizontal ? cell.column : cell.row) - first_track];
      const auto result = doc->CalculatedValue(cell);
      if (color || icon) {
        const auto style = doc->ConditionalStyle(cell, result);
        if (icon) key.value = spec.icon == -1 ? (style.icon && style.icon->family != CellIcon::kNoIcons) :
            !(style.icon && style.icon->family == *family && style.icon->level == spec.icon);
        else {
          key.value = doc->FilterColor(sheet, {cell.row, cell.column}, &cell, style, fill) != target;
        }
      } else {
        auto text = normalize(doc->FilterValue(cell));
        if (auto it = ranks.find(text); it != ranks.end()) key.custom = it->second;
        if (result && std::holds_alternative<bool>(result->value)) key.value = std::get<bool>(result->value);
        else if (auto number = result ? result->Number() : doc->CellNumber(cell)) key.value = *number;
        else if (cell.IsBooleanValue()) key.value = cell.CellValueText() == u"1" || base::EqualsCaseInsensitiveASCII(text, u"true");
        else if (!text.empty()) key.value = std::move(text);
      }
      return true;
    })) return false;
  }
  std::vector<int> destinations;
  for (int i = first_track; i <= last_track; ++i) {
    auto hidden = styles.hidden_columns.lower_bound(i);
    if (horizontal ? hidden == styles.hidden_columns.end() || hidden->second > i : !styles.RowHidden(i))
      destinations.push_back(i);
  }
  auto order = destinations;
  UErrorCode status = U_ZERO_ERROR;
  const auto locale = filter.sort_method == "stroke" ? icu::Locale("zh@collation=stroke") :
                      filter.sort_method == "pinYin" ? icu::Locale("zh@collation=pinyin") : icu::Locale::getDefault();
  std::unique_ptr<icu::Collator> collator(icu::Collator::createInstance(locale, status));
  std::stable_sort(order.begin(), order.end(), [&](int left, int right) {
    for (size_t k = 0; k < keys.size(); ++k) {
      const auto& a = keys[k][left - first_track];
      const auto& b = keys[k][right - first_track];
      if (a.value.index() != b.value.index() && (a.value.index() == 3 || b.value.index() == 3))
        return b.value.index() == 3;
      const bool reverse = filter.sort_keys[k].descending;
      if (a.custom != b.custom) return reverse ? a.custom > b.custom : a.custom < b.custom;
      if (collator && std::holds_alternative<std::u16string>(a.value) && std::holds_alternative<std::u16string>(b.value)) {
        auto comparison = base::i18n::CompareString16WithCollator(*collator, std::get<std::u16string>(a.value),
                                                                   std::get<std::u16string>(b.value));
        if (comparison != UCOL_EQUAL) return reverse ? comparison == UCOL_GREATER : comparison == UCOL_LESS;
      } else if (a.value != b.value) return reverse ? a.value > b.value : a.value < b.value;
    }
    return false;
  });
  if (order == destinations) return true;
  auto padding = ReadBorderPadding(worksheet, *doc, sheet, area.first.row, area.last.row);
  if (!padding) return false;
  std::map<int, int> moved;
  for (size_t i = 0; i < order.size(); ++i)
    if (order[i] != destinations[i]) moved.emplace(order[i], destinations[i]);
  // Detach every member of a shared group if the sort moves its master or a
  // follower. Cells outside the sort keep the formula for their own address.
  for (const auto& [id, group] : styles.shared_formulas) {
    if (!intersects(group.range)) continue;
    auto it = shared_members.find({sheet, id});
    if (it == shared_members.end()) return false;
    for (auto [addr, cell] : it->second) {
      auto* formula = cell->First(S, "f");
      if (!formula) return false;
      formula->SetText(CopyColumnFormula(group.expression, group.master, addr));
      std::erase_if(formula->attrs, [](const Attribute& a) {
        return a.uri.empty() && (a.name == "t" || a.name == "si" || a.name == "ref");
      });
    }
  }
  using Cells = std::vector<std::unique_ptr<Node>>;
  std::map<int, Cells> incoming;
  std::map<int, Node*> rows;
  std::map<int, Node*> after;
  int number = 0;
  for (auto* row : data->All(S, "row")) {
    int next = number + 1;
    const auto r = row->Attr("r");
    if (!r.empty() && (!base::StringToInt(r, &next) || next <= number)) return false;
    number = next;
    if (r.empty()) row->SetAttr("r", base::NumberToString(number));
    rows.emplace(number, row);
    auto dest = moved.find(number);
    if (horizontal ? number < area.first.row || number > area.last.row : dest == moved.end()) continue;
    if (!row->UnpackRowChildren()) return false;
    int col = -1;
    for (auto* cell : row->All(S, "c")) {
      CellAddress from{number, col + 1};
      if (!cell->Attr("r").empty()) {
        auto ref = CellAddress::Parse(cell->Attr("r"));
        if (!ref || ref->row != number || ref->column <= col) return false;
        from = *ref;
      } else cell->SetAttr("r", from.Name());
      col = from.column;
      if (!area.Contains(from)) {
        if (col > area.last.column) after.try_emplace(number, cell);
        continue;
      }
      const auto dest_col = horizontal ? moved.find(col) : moved.end();
      const CellAddress to{horizontal ? number : dest->second, dest_col == moved.end() ? col : dest_col->second};
      if (auto* formula = cell->First(S, "f")) {
        if (!formula->Attr("t").empty() && formula->Attr("t") != "normal") return false;
        if (from != to) formula->SetText(CopyColumnFormula(formula->Value(), from, to));
        formula_changes[{sheet_ids[sheet], from}] = false;
      }
      for (const auto& attr : row->attrs)
        if (attr.uri == "http://www.w3.org/2000/xmlns/" &&
            !std::ranges::any_of(cell->attrs, [&](const auto& a) { return a.name == attr.name; }))
          cell->SetAttr(attr.name, attr.value, attr.uri);
      cell->SetAttr("r", to.Name());
      incoming[to.row].push_back(row->Take(cell));
    }
    std::erase_if(row->attrs, [](const auto& a) { return a.uri.empty() && a.name == "spans"; });
  }
  for (auto& [destination, cells] : incoming) {
    auto next = rows.lower_bound(destination);
    Node* row;
    if (next != rows.end() && next->first == destination) row = next->second;
    else {
      row = data->Add("row", next == rows.end() ? nullptr : next->second);
      row->SetAttr("r", base::NumberToString(destination));
      rows.emplace_hint(next, destination, row);
    }
    if (horizontal) std::ranges::sort(cells, {}, [](const auto& cell) { return CellAddress::Parse(cell->Attr("r"))->column; });
    auto next_cell = after.find(destination);
    auto* before = next_cell == after.end() ? row->First(S, "extLst") : next_cell->second;
    for (auto& cell : cells) {
      if (cell->First(S, "f")) formula_changes[{sheet_ids[sheet], *CellAddress::Parse(cell->Attr("r"))}] = true;
      row->Insert(std::move(cell), before);
    }
  }
  if (auto* dimension = worksheet->First(S, "dimension")) worksheet->Take(dimension);
  if (!UpdateBorderHeights(worksheet, *doc, sheet, area.first.row, area.last.row, *padding)) return false;
  modified.insert(worksheets[sheet]);
  return true;
}

bool Model::WriteValueFilter(const SheetValueFilter& edit) {
  if (edit.sheet >= worksheets.size()) return false;
  auto& styles = doc->worksheet_styles[edit.sheet];
  if (edit.pivot_item || edit.pivot_selection) {
    if (styles.protected_contents || doc->sheet_locked[edit.sheet]) return false;
    for (auto& report : styles.pivots) for (auto& field : report.page_fields) {
      if (field.button.range.first != edit.header) continue;
      if (edit.pivot_selection && (report.part != edit.pivot_selection->part || field.field != edit.pivot_selection->field))
        continue;
      auto* pivot = package->Part(report.part);
      auto* defs = First(pivot, S, "pivotFields");
      auto* pages = First(pivot, S, "pageFields");
      if (!defs || !pages) return false;
      auto* def = defs->All(S, "pivotField").at(field.field);
      auto items = def->First(S, "items")->All(S, "item");
      Node* page = nullptr;
      for (auto* p : pages->All(S, "pageField"))
        if (p->Attr("fld") == base::NumberToString(field.field)) page = p;
      if (!page) return false;
      size_t selected = 0;
      const WorksheetStyles::PivotTable::PageField::Item* single = nullptr;
      bool matched = edit.pivot_item == -1;
      for (auto& item : field.items) {
        if (edit.pivot_selection) item.selected = edit.pivot_selection->items.contains(item.index);
        else if (*edit.pivot_item == -1) item.selected = true;
        else if (*edit.pivot_item == item.index) { item.selected = !item.selected; matched = true; }
        if (item.selected) { ++selected; single = &item; }
      }
      if (edit.pivot_selection) matched = selected == edit.pivot_selection->items.size();
      if (!matched || !selected) return false;
      const bool multiple = selected > 1 && selected < field.items.size();
      for (const auto& item : field.items) {
        auto* node = items.at(item.index);
        if (multiple && !item.selected) node->SetAttr("h", "1");
        else std::erase_if(node->attrs, [](const auto& attr) { return attr.name == "h"; });
      }
      def->SetAttr("multipleItemSelectionAllowed", multiple ? "1" : "0");
      if (selected == 1) page->SetAttr("item", base::NumberToString(single->index));
      else std::erase_if(page->attrs, [](const auto& attr) { return attr.name == "item"; });
      Node* row = nullptr;
      auto* cell = EnsureCell(package->Part(worksheets[edit.sheet]), edit.header, row);
      if (!cell || cell->First(S, "f")) return false;
      if (cell->Attr("t") == "s" && !strings_part.empty()) {
        ClearSharedStringCounts(package->Part(strings_part));
        modified.insert(strings_part);
      }
      for (auto tag : {"v", "is"}) if (auto* old = cell->First(S, tag)) cell->Take(old);
      cell->SetAttr("t", "inlineStr");
      auto label = selected == 1 ? single->label : multiple ? edit.pivot_multiple : edit.pivot_all;
      cell->Add("is", cell->First(S, "extLst"))->Add("t")->SetText(EncodeSheetString(label), true);
      modified.insert(worksheets[edit.sheet]);
      modified.insert(report.part);
      return true;
    }
    return false;
  }
  auto found = std::ranges::find_if(styles.filters, [&](const auto& filter) {
    return filter.range.first.row == edit.header.row && filter.range.Contains(edit.header) &&
           (edit.worksheet_only ? filter.worksheet_filter : edit.table_part.empty() ? !filter.hidden_buttons.contains(edit.header.column) : filter.part == edit.table_part);
  });
  if (!edit.table_part.empty() && (edit.reapply_sort || !edit.sort_columns.empty())) {
    auto* part = package->Part(edit.table_part);
    const auto table = doc->sheet_tables.find(base::i18n::FoldCase(DecodeSheetString(Attr(part, "displayName"))));
    if (table == doc->sheet_tables.end() || table->second.part != edit.table_part || table->second.sheet != edit.sheet)
      return false;
    auto area = table->second.range;
    area.first.row += table->second.headers;
    area.last.row -= table->second.totals;
    if (!area.IsValid()) return false;
    auto* autofilter = First(part, S, "autoFilter");
    auto* state = First(autofilter, S, "sortState");
    if (!state) state = part->First(S, "sortState");
    if (!edit.reapply_sort) {
      // Keep the sort in the table even when the workbook hides its filter buttons.
      if (state) state->parent->Take(state);
      if (auto* old = part->First(S, "sortState")) part->Take(old);
      auto* before = part->First(S, "tableColumns");
      state = part->Add("sortState", before);
      state->SetAttr("ref", area.first.Name() + ":" + area.last.Name());
      for (auto [column, descending] : edit.sort_columns) {
        if (column < area.first.column || column > area.last.column) return false;
        auto* key = state->Add("sortCondition");
        key->SetAttr("ref", CellAddress{area.first.row, column}.Name() + ":" + CellAddress{area.last.row, column}.Name());
        if (descending) key->SetAttr("descending", "1");
      }
      modified.insert(edit.table_part);
    }
    if (!state || SheetFlag(state, "columnSort")) return false;
    WorksheetStyles::Filter sorted{area, {}};
    sorted.sort_range = CellRange::Parse(state->Attr("ref"));
    if (!sorted.sort_range || sorted.sort_range->first.column != area.first.column ||
        sorted.sort_range->last.column != area.last.column) return false;
    sorted.sort_range->first.row = std::max(sorted.sort_range->first.row, area.first.row);
    sorted.sort_range->last.row = std::min(sorted.sort_range->last.row, area.last.row);
    sorted.sort_keys = ReadSortKeys(state);
    sorted.sort_method = state->Attr("sortMethod");
    sorted.case_sensitive = SheetFlag(state, "caseSensitive");
    return ReapplySort(edit.sheet, sorted);
  }
  if (edit.reapply_sort) {
    for (const auto& f : styles.filters)
      if (f.range.Contains(edit.header) && f.sort_range && !f.sort_keys.empty()) return ReapplySort(edit.sheet, f);
    if (!styles.sheet_sort_range || !styles.sheet_sort_range->Contains(edit.header)) return false;
    WorksheetStyles::Filter sheet_sort{*styles.sheet_sort_range, {}};
    sheet_sort.sort_range = styles.sheet_sort_range;
    sheet_sort.sort_columns = styles.sort_left_to_right;
    auto* worksheet = package->Part(worksheets[edit.sheet]);
    auto* state = First(worksheet, S, "sortState");
    if (!state) state = First(First(worksheet, S, "autoFilter"), S, "sortState");
    sheet_sort.sort_method = Attr(state, "sortMethod");
    sheet_sort.sort_keys = ReadSortKeys(state);
    sheet_sort.case_sensitive = styles.sort_case_sensitive;
    return ReapplySort(edit.sheet, sheet_sort);
  }
  if (!styles.allow_filters || found == styles.filters.end()) return false;
  const auto& path = worksheets[edit.sheet];
  auto* worksheet = package->Part(path);
  auto* data = First(worksheet, S, "sheetData");
  auto* filter = First(package->Part(found->part), S, "autoFilter");
  if (!data || !filter) return false;
  const auto range = found->range;
  const int column = edit.header.column;
  Node* column_node = nullptr;
  Node* before = nullptr;
  int offset = column - range.first.column;
  for (const auto& child : filter->children) {
    if (child->Is(S, "filterColumn")) {
      int id;
      if (!base::StringToInt(child->Attr("colId"), &id)) return false;
      if (id == offset) column_node = child.get();
      if (!before && id > offset) before = child.get();
    } else if (!before && (child->Is(S, "sortState") || child->Is(S, "extLst"))) before = child.get();
  }
  if (!column_node && !edit.value && !edit.color && !edit.exact_values && edit.comparisons.empty() &&
      !edit.rank && !edit.reapply) return true;
  if (!column_node) {
    column_node = filter->Add("filterColumn", before);
    column_node->SetAttr("colId", base::NumberToString(offset));
  }
  auto* values = column_node->First(S, "filters");
  auto old_rule = found->criteria.find(column);
  bool toggle = edit.value && values && old_rule != found->criteria.end() &&
                old_rule->second.kind == AutoFilterColumn::kValues;
  if (edit.reapply) {
    for (auto* node : filter->All(S, "filterColumn")) {
      auto* top = node->First(S, "top10");
      auto* dynamic = node->First(S, "dynamicFilter");
      if (!top && !dynamic) continue;
      int id;
      if (!base::StringToInt(node->Attr("colId"), &id) || id < 0 || id >= range.Width()) return false;
      auto rule = found->criteria.find(range.first.column + id);
      if (rule == found->criteria.end()) return false;
      auto& criterion = rule->second;
      if (top && criterion.kind != AutoFilterColumn::kRank) return false;
      if (dynamic && (criterion.kind == AutoFilterColumn::kCalendarMonths || criterion.kind == AutoFilterColumn::kUnknown)) continue;
      if (!doc->UpdateFilterBounds(edit.sheet, range, criterion)) return false;
      if (dynamic) {
        const bool iso = !dynamic->Attr("valIso").empty() || !dynamic->Attr("maxValIso").empty() ||
                         worksheet->uri.starts_with("http://purl.oclc.org/ooxml/");
        const bool numeric = !iso || !dynamic->Attr("val").empty() || !dynamic->Attr("maxVal").empty();
        std::erase_if(dynamic->attrs, [](const auto& attr) {
          return attr.uri.empty() && (attr.name == "val" || attr.name == "maxVal" || attr.name == "valIso" || attr.name == "maxValIso");
        });
        auto write_bound = [&](const char* number_name, const char* date_name, double bound) {
          auto stamp = iso ? ExcelTimestamp(bound, doc->date1904) : std::nullopt;
          if (stamp) dynamic->SetAttr(date_name, *stamp);
          if (numeric || !stamp) dynamic->SetAttr(number_name, base::NumberToString(bound));
        };
        if (criterion.has_bounds) write_bound("val", "valIso", criterion.threshold);
        if (criterion.kind == AutoFilterColumn::kDynamicInterval)
          write_bound("maxVal", "maxValIso", criterion.upper_bound);
        continue;
      }
      if (rule->second.rank_cutoff) top->SetAttr("filterVal", base::NumberToString(*rule->second.rank_cutoff));
      else std::erase_if(top->attrs, [](const auto& attr) { return attr.uri.empty() && attr.name == "filterVal"; });
    }
  }
  if (!toggle && !edit.reapply) {
    for (auto tag : {"filters", "customFilters", "dynamicFilter", "top10", "colorFilter", "iconFilter"})
      if (auto* old = column_node->First(S, tag)) column_node->Take(old);
    found->criteria.erase(column);
    values = nullptr;
  }
  if (edit.color) {
    const auto [fill, rgb] = *edit.color;
    std::string styles_path;
    if (!EnsureStylesPart(styles_path)) return false;
    auto* sheet_styles = package->Part(styles_path);
    if (!sheet_styles) return false;
    auto* dxfs = sheet_styles->First(S, "dxfs");
    if (!dxfs) {
      Node* next = nullptr;
      for (auto tag : {"tableStyles", "colors", "extLst"}) {
        if ((next = sheet_styles->First(S, tag))) break;
      }
      dxfs = sheet_styles->Add("dxfs", next);
    }
    const auto entries = dxfs->All(S, "dxf");
    size_t id = 0;
    for (; id < entries.size() && id < doc->differential_styles.size(); ++id) {
      const auto& style = doc->differential_styles[id];
      if (entries[id]->First(S, fill ? "fill" : "font") && (fill ? style.fill : style.foreground) == rgb) break;
    }
    if (id == entries.size() || id >= doc->differential_styles.size()) {
      id = entries.size();
      auto* item = dxfs->Add("dxf", dxfs->First(S, "extLst"));
      if (fill) {
        auto* pattern = item->Add("fill")->Add("patternFill");
        if (rgb) pattern->Add("bgColor")->SetAttr("rgb", base::StringPrintf("FF%06X", *rgb));
        else pattern->SetAttr("patternType", "none");
      } else {
        auto* color = item->Add("font")->Add("color");
        if (rgb) color->SetAttr("rgb", base::StringPrintf("FF%06X", *rgb));
        else color->SetAttr("auto", "1");
      }
      dxfs->SetAttr("count", base::NumberToString(id + 1));
      modified.insert(styles_path);
    }
    auto* node = column_node->Add("colorFilter", column_node->First(S, "extLst"));
    node->SetAttr("dxfId", base::NumberToString(id));
    node->SetAttr("cellColor", fill ? "1" : "0");
    auto& rule = found->criteria.try_emplace(column, AutoFilterColumn{column}).first->second;
    rule.kind = AutoFilterColumn::kColor;
    rule.fill_color = fill;
    rule.color = rgb;
  } else if (!edit.comparisons.empty()) {
    auto& rule = found->criteria.try_emplace(column, AutoFilterColumn{column}).first->second;
    rule.kind = AutoFilterColumn::kCustom;
    rule.match_all = edit.match_all;
    auto* custom = column_node->Add("customFilters", column_node->First(S, "extLst"));
    if (edit.match_all) custom->SetAttr("and", "1");
    for (const auto& comparison : edit.comparisons) {
      if (!AddFilterComparison(rule, comparison.comparison, comparison.value)) return false;
      auto* term = custom->Add("customFilter");
      term->SetAttr("operator", comparison.comparison);
      term->SetAttr("val", EncodeSheetString(comparison.value));
    }
  } else if (edit.rank) {
    auto& rule = found->criteria.try_emplace(column, AutoFilterColumn{column}).first->second;
    rule.kind = AutoFilterColumn::kRank;
    rule.top = edit.rank->top;
    rule.percent = edit.rank->percent;
    rule.rank = edit.rank->count;
    if (!doc->UpdateFilterBounds(edit.sheet, range, rule)) return false;
    auto* top = column_node->Add("top10", column_node->First(S, "extLst"));
    top->SetAttr("top", rule.top ? "1" : "0");
    top->SetAttr("percent", rule.percent ? "1" : "0");
    top->SetAttr("val", base::NumberToString(edit.rank->count));
    if (rule.rank_cutoff) top->SetAttr("filterVal", base::NumberToString(*rule.rank_cutoff));
  } else if (edit.exact_values) {
    values = column_node->Add("filters", column_node->First(S, "extLst"));
    auto& rule = found->criteria.emplace(column, AutoFilterColumn{column}).first->second;
    rule.kind = AutoFilterColumn::kValues;
    for (const auto& value : *edit.exact_values) {
      if (value.empty()) {
        rule.blanks = true;
        values->SetAttr("blank", "1");
      } else if (rule.values.insert(base::i18n::FoldCase(value)).second) {
        values->Add("filter")->SetAttr("val", EncodeSheetString(value));
      }
    }
  } else if (edit.value) {
    if (!values) values = column_node->Add("filters", column_node->First(S, "extLst"));
    auto& rule = found->criteria.try_emplace(column, AutoFilterColumn{column}).first->second;
    rule.kind = AutoFilterColumn::kValues;
    if (edit.value->empty()) {
      rule.blanks = !rule.blanks;
      values->SetAttr("blank", rule.blanks ? "1" : "0");
    } else {
      auto key = base::i18n::FoldCase(*edit.value);
      if (rule.values.erase(key)) {
        for (auto* item : values->All(S, "filter"))
          if (base::i18n::FoldCase(DecodeSheetString(item->Attr("val"))) == key) values->Take(item);
      } else {
        rule.values.insert(std::move(key));
        values->Add("filter", values->First(S, "dateGroupItem"))->SetAttr("val", EncodeSheetString(*edit.value));
      }
    }
    if (!rule.blanks && rule.values.empty() && rule.dates.empty()) {
      column_node->Take(values);
      found->criteria.erase(column);
    }
  }
  if (column_node->children.empty() && column_node->attrs.size() == 1) filter->Take(column_node);
  std::vector<int> rows;
  rows.reserve(range.last.row - range.first.row);
  std::map<int, int> collapsed_detail;
  for (const auto& [summary, group] : styles.row_outline) {
    if (!group.collapsed || group.last <= range.first.row || group.first > range.last.row) continue;
    auto& end = collapsed_detail[group.first];
    end = std::max(end, group.last);
  }
  int last_detail = 0;
  for (auto& [first, end] : collapsed_detail) end = last_detail = std::max(last_detail, end);
  auto in_outline = [&](int row) {
    auto it = collapsed_detail.upper_bound(row);
    return it != collapsed_detail.begin() && std::prev(it)->second >= row;
  };
  auto manual = styles.manual_filter_rows;
  std::set<int> previously_hidden;
  for (int row = range.first.row + 1; row <= range.last.row; ++row) {
    rows.push_back(row);
    if (!styles.RowHidden(row)) continue;
    previously_hidden.insert(row);
    const bool outside_filter = edit.previously_filtered_rows ? !std::ranges::binary_search(*edit.previously_filtered_rows, row) :
        !styles.filtered_rows.contains(row) && !styles.uncertain_filter_rows.contains(row);
    if (!in_outline(row) && outside_filter) manual.insert(row);
  }
  auto reset_rows = [&](auto& excluded) {
    excluded.erase(excluded.upper_bound(range.first.row), excluded.upper_bound(range.last.row));
  };
  reset_rows(styles.filtered_rows);
  reset_rows(styles.uncertain_filter_rows);
  reset_rows(styles.sole_filter);
  bool active = false;
  for (size_t i = 0; i < styles.filters.size(); ++i) {
    const auto& other = styles.filters[i];
    active |= !other.criteria.empty();
    for (const auto& [column_index, rule] : other.criteria) {
      const bool fresh_rank = edit.rank && &other == &*found && column_index == column;
      doc->ClassifyFilterRows(edit.sheet, other.range, rows, rule, i, edit.reapply || fresh_rank);
    }
  }
  auto hidden = [&](int row) {
    return in_outline(row) || manual.contains(row) || styles.filtered_rows.contains(row) ||
           (styles.uncertain_filter_rows.contains(row) && previously_hidden.contains(row));
  };
  // Merge newly hidden implicit rows into sheetData in order, keeping packed cells intact.
  auto children = std::move(data->children);
  data->children.clear();
  auto pending = rows.begin();
  auto insert_missing = [&](int limit) {
    while (pending != rows.end() && *pending < limit) {
      int row = *pending++;
      if (!hidden(row)) continue;
      auto* item = data->Add("row");
      item->SetAttr("r", base::NumberToString(row));
      item->SetAttr("hidden", "1");
    }
  };
  int ordinal = 0;
  for (auto& child : children) {
    if (child->Is(S, "row")) {
      ++ordinal;
      const auto ref = child->Attr("r");
      if (!ref.empty() && !base::StringToInt(ref, &ordinal)) return false;
      insert_missing(ordinal);
      if (pending != rows.end() && *pending == ordinal) {
        if (hidden(ordinal) != previously_hidden.contains(ordinal))
          child->SetAttr("hidden", hidden(ordinal) ? "1" : "0");
        ++pending;
      }
    }
    data->Insert(std::move(child));
  }
  insert_missing(range.last.row + 1);
  // Only overlapping manual hides need extra provenance. The standard hidden bit
  // still describes the visible worksheet for readers that ignore this extension.
  std::erase_if(manual, [&](int row) {
    return row > range.first.row && row <= range.last.row && !styles.filtered_rows.contains(row) &&
           !styles.uncertain_filter_rows.contains(row);
  });
  WriteManualRows(worksheet, manual);
  auto* props = worksheet->First(S, "sheetPr");
  if (!props && active) props = worksheet->Add("sheetPr", worksheet->children.empty() ? nullptr : worksheet->children.front().get());
  if (props) props->SetAttr("filterMode", active ? "1" : "0");
  modified.insert(path);
  modified.insert(found->part);
  return true;
}

namespace {
// Sheet qualifiers can be quoted, escaped, three-dimensional, or external.
// Formula string literals and structured-reference column names are opaque.
std::string RenameQualifiers(std::string_view formula, const std::u16string& folded, const std::string& replacement) {
  auto word = [](char c) {
    return base::IsAsciiAlpha(c) || base::IsAsciiDigit(c) || c == '_' || c == '.' ||
           c == '$' || c == '\\' || static_cast<unsigned char>(c) >= 128;
  };
  auto atom = [&](size_t& i) {
    std::string value;
    if (i < formula.size() && formula[i] == '\'') {
      ++i;
      while (i < formula.size()) {
        char c = formula[i++];
        if (c == '\'') {
          if (i == formula.size() || formula[i] != '\'') break;
          ++i;
        }
        value += c;
      }
    } else {
      const size_t start = i;
      while (i < formula.size() && word(formula[i])) ++i;
      value = formula.substr(start, i - start);
    }
    return value;
  };
  std::string result;
  for (size_t i = 0; i < formula.size();) {
    const size_t start = i;
    if (formula[i] == '"') {
      ++i;
      while (i < formula.size()) {
        if (formula[i++] != '"') continue;
        if (i == formula.size() || formula[i] != '"') break;
        ++i;
      }
    } else if (formula[i] == '[') {
      int depth = 1;
      ++i;
      while (i < formula.size() && depth) {
        const char c = formula[i++];
        if (c == '\'' && i < formula.size()) ++i;
        else if (c == '[') ++depth;
        else if (c == ']') --depth;
      }
    } else if (word(formula[i]) || formula[i] == '\'') {
      std::string left = atom(i), right;
      if (i < formula.size() && formula[i] == ':') {
        size_t next = i + 1;
        right = atom(next);
        if (!right.empty() && next < formula.size() && formula[next] == '!') i = next;
        else right.clear();
      }
      if (i < formula.size() && formula[i] == '!' && (start == 0 || formula[start - 1] != ']') &&
          left.find('[') == left.npos && right.find('[') == right.npos) {
        const auto colon = left.find(':');
        if (colon != left.npos && right.empty()) { right = left.substr(colon + 1); left.resize(colon); }
        auto rename = [&](std::string& name) {
          if (name.empty() || base::i18n::FoldCase(base::UTF8ToUTF16(name)) != folded) return false;
          name = replacement;
          return true;
        };
        const bool first = rename(left), last = rename(right);
        if (first || last) {
          if (!right.empty()) left += ":" + right;
          base::ReplaceSubstringsAfterOffset(&left, 0, "'", "''");
          result += "'" + left + "'";
          continue;
        }
      }
    } else {
      ++i;
    }
    result.append(formula.substr(start, i - start));
  }
  return result;
}

bool RenameReferences(Node& node, const std::u16string& old_name, const std::string& name, bool& changed) {
  const auto tag = node.Local();
  const auto ns = Namespace(node.uri);
  const bool sheet = ns == S || ns == Ns::kSheet2010 ||
      node.uri == "http://schemas.microsoft.com/office/excel/2006/main";
  if ((sheet && (tag == "f" || tag == "formula" || tag == "formula1" || tag == "formula2" ||
                 tag == "definedName" || tag == "calculatedColumnFormula" || tag == "totalsRowFormula")) ||
      ((ns == Ns::kChart || ns == Ns::kChart2012 || ns == Ns::kChartEx) && tag == "f")) {
    const auto before = node.Value();
    if (before.find('!') != before.npos) {
      const auto after = RenameQualifiers(before, old_name, name);
      if (before != after) { node.SetText(after); changed = true; }
    }
    return true;
  }
  if (sheet && tag == "hyperlink" && node.Attr("id", Ns::kOfficeRel).empty()) {
    const auto before = node.Attr("location");
    const auto after = RenameQualifiers(before, old_name, name);
    if (before != after) { node.SetAttr("location", after); changed = true; }
  }
  if (sheet && tag == "worksheetSource" && node.Attr("id", Ns::kOfficeRel).empty() &&
      base::i18n::FoldCase(DecodeSheetString(node.Attr("sheet"))) == old_name) {
    node.SetAttr("sheet", EncodeSheetString(base::UTF8ToUTF16(name)));
    changed = true;
  }
  if (node.Is(S, "row") && node.children.size() == 1 && node.children.front()->name == "#packed") {
    if (!node.children.front()->text.contains('!')) return true;
    if (!node.UnpackRowChildren()) return false;
    for (auto& child : node.children) if (!RenameReferences(*child, old_name, name, changed)) return false;
    node.PackRowChildren();
    return true;
  }
  for (auto& child : node.children) if (!RenameReferences(*child, old_name, name, changed)) return false;
  return true;
}
}  // namespace

namespace {

// A collapsed outline and a manually hidden detail share the same OOXML
// hidden bit. Remember pre-existing hidden intervals for groups we collapse.
bool ToggleOutline(Node* sheet, const WorksheetStyles& styles, bool rows, int summary) {
  const auto& groups = rows ? styles.row_outline : styles.column_outline;
  auto selected = groups.find(summary);
  if (selected == groups.end() || styles.protected_contents) return false;
  const auto& group = selected->second;
  std::map<int, int> keep;
  auto remember = [&](int first, int last) {
    auto it = keep.lower_bound(first);
    if (it != keep.begin() && std::prev(it)->second >= first - 1) --it;
    while (it != keep.end() && it->first <= last + 1) {
      first = std::min(first, it->first);
      last = std::max(last, it->second);
      it = keep.erase(it);
    }
    keep.emplace(first, last);
  };
  constexpr char uri[] = "{D9C4B939-0C2B-4614-B963-1970597ECBEA}";
  constexpr char ns[] = "urn:croffice:worksheet:outline";
  auto* list = sheet->First(S, "extLst");
  Node* extension = nullptr;
  if (list) for (auto* ext : list->All(S, "ext")) if (ext->Attr("uri") == uri) extension = ext;
  const auto key = base::NumberToString(summary);
  const std::string axis = rows ? "row" : "column";
  if (extension) for (const auto& entry : extension->children) {
    if (entry->uri != ns || entry->Attr("axis") != axis || entry->Attr("summary") != key) continue;
    const auto intervals = entry->Attr("keep");
    for (auto range : base::SplitStringPiece(intervals, " ", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
      const auto dash = range.find('-');
      int first, last;
      if (dash != range.npos && base::StringToInt(range.substr(0, dash), &first) &&
          base::StringToInt(range.substr(dash + 1), &last) && first >= group.first && last <= group.last && first <= last)
        remember(first, last);
    }
    extension->Take(entry.get());
    break;
  }
  if (group.collapsed) {
    for (auto it = groups.lower_bound(group.first); it != groups.end() && it->first <= group.last; ++it) {
      const auto& nested = it->second;
      if (nested.collapsed) remember(nested.first, nested.last);
    }
  }
  auto hidden = [&](int index) {
    auto it = keep.upper_bound(index);
    return !group.collapsed || (it != keep.begin() && std::prev(it)->second >= index) ||
        (rows && (styles.manual_filter_rows.contains(index) || styles.filtered_rows.contains(index) ||
                  styles.uncertain_filter_rows.contains(index)));
  };
  if (rows) {
    auto* marker = EnsureRow(sheet, summary);
    if (!marker) return false;
    marker->SetAttr("collapsed", group.collapsed ? "0" : "1");
    int index = 0;
    for (auto* row : sheet->First(S, "sheetData")->All(S, "row")) {
      ++index;
      if (!row->Attr("r").empty() && !base::StringToInt(row->Attr("r"), &index)) return false;
      if (index < group.first || index > group.last) continue;
      if (!group.collapsed && SheetFlag(row, "hidden") && (styles.manual_filter_rows.contains(index) ||
          (!styles.filtered_rows.contains(index) && !styles.uncertain_filter_rows.contains(index)))) remember(index, index);
      row->SetAttr("hidden", hidden(index) ? "1" : "0");
    }
  } else {
    auto* marker = EnsureColumn(sheet, summary);
    if (!marker) return false;
    for (auto* cols : sheet->All(S, "cols")) {
      for (auto* col : cols->All(S, "col")) {
        int first, last;
        if (!base::StringToInt(col->Attr("min"), &first) || !base::StringToInt(col->Attr("max"), &last)) return false;
        if (first < group.first || last > group.last) continue;
        if (!group.collapsed && SheetFlag(col, "hidden")) remember(first, last);
        // Excel may coalesce adjacent column definitions while all are hidden.
        // Split only where the saved visibility actually changes.
        int start = first;
        while (start <= last) {
          auto next = keep.upper_bound(start);
          int end = last;
          if (group.collapsed) {
            if (next != keep.end()) end = std::min(end, next->first - 1);
            if (next != keep.begin() && std::prev(next)->second >= start) end = std::min(end, std::prev(next)->second);
          }
          auto* piece = end == last ? col : cols->Insert(col->Clone(), col);
          piece->SetAttr("min", base::NumberToString(start));
          piece->SetAttr("max", base::NumberToString(end));
          piece->SetAttr("hidden", hidden(start) ? "1" : "0");
          start = end + 1;
        }
      }
    }
    marker->SetAttr("collapsed", group.collapsed ? "0" : "1");
  }
  if (!group.collapsed && !keep.empty()) {
    if (!list) list = sheet->Add("extLst");
    if (!extension) {
      extension = list->Add("ext");
      extension->SetAttr("uri", uri);
    }
    auto* saved = extension->Add("group");
    saved->name = "cr:group";
    saved->uri = ns;
    saved->SetAttr("xmlns:cr", ns, "http://www.w3.org/2000/xmlns/");
    saved->SetAttr("axis", axis);
    saved->SetAttr("summary", key);
    std::string refs;
    for (auto [first, last] : keep) {
      if (!refs.empty()) refs += ' ';
      refs += base::NumberToString(first) + "-" + base::NumberToString(last);
    }
    saved->SetAttr("keep", refs);
  } else if (extension && extension->children.empty()) {
    list->Take(extension);
    if (list->children.empty()) sheet->Take(list);
  }
  return true;
}

}  // namespace

namespace {
std::string ValidationAddress(CellRange r) {
  return r.first == r.last ? r.first.Name() : r.first.Name() + ":" + r.last.Name();
}

// Keep up to four disjoint strips, in reading order, around the replacement.
bool SubtractValidationArea(CellRange area, CellRange replace, std::vector<CellRange>& kept) {
  const int top = std::max(area.first.row, replace.first.row), bottom = std::min(area.last.row, replace.last.row);
  const int left = std::max(area.first.column, replace.first.column), right = std::min(area.last.column, replace.last.column);
  if (top > bottom || left > right) {
    kept.push_back(area);
    return false;
  }
  if (area.first.row < top) kept.push_back({area.first, {top - 1, area.last.column}});
  if (area.first.column < left) kept.push_back({{top, area.first.column}, {bottom, left - 1}});
  if (right < area.last.column) kept.push_back({{top, right + 1}, {bottom, area.last.column}});
  if (bottom < area.last.row) kept.push_back({{bottom + 1, area.first.column}, area.last});
  return true;
}

bool TrimValidationRules(Node* list, Ns ns, CellRange replace, bool& trimmed) {
  if (!list) return true;
  bool changed = false;
  for (auto* rule : list->All(ns, "dataValidation")) {
    auto* extended_refs = rule->First(Ns::kExcel2006, "sqref");
    auto refs = ns == S ? rule->Attr("sqref") : Value(extended_refs);
    std::erase(refs, '$');
    std::vector<CellRange> kept;
    std::optional<CellAddress> origin;
    bool overlaps = false;
    for (auto token : base::SplitStringPiece(refs, base::kWhitespaceASCII, base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
      const auto area = CellRange::Parse(token);
      if (!area) return false;
      if (!origin) origin = area->first;
      overlaps |= SubtractValidationArea(*area, replace, kept);
    }
    if (!overlaps) continue;
    changed = true;
    if (kept.empty()) {
      list->Take(rule);
      continue;
    }
    if (origin != kept.front().first) {
      for (const char* key : {"formula1", "formula2"}) {
        Node* formula = rule->First(ns, key);
        if (ns != S) formula = First(formula, Ns::kExcel2006, "f");
        if (formula) formula->SetText(CopyColumnFormula(formula->Value(), *origin, kept.front().first));
      }
    }
    std::string remaining;
    for (CellRange r : kept) {
      if (!remaining.empty()) remaining += ' ';
      remaining += ValidationAddress(r);
    }
    if (ns == S) rule->SetAttr("sqref", remaining);
    else extended_refs->SetText(remaining);
  }
  trimmed |= changed;
  if (changed) list->SetAttr("count", base::NumberToString(list->All(ns, "dataValidation").size()));
  return true;
}

Node* WorksheetViewForEdit(Node* sheet, size_t window) {
  auto* views = sheet->First(S, "sheetViews");
  if (!views) {
    Node* before = nullptr;
    for (const auto& child : sheet->children) {
      if (Namespace(child->uri) == S && !child->Is(S, "sheetPr") && !child->Is(S, "dimension")) { before = child.get(); break; }
    }
    views = sheet->Add("sheetViews", before);
  }
  return SheetViewForWindow(views, window, true);
}
}  // namespace

bool Model::WriteConditional(const DocumentEdits::ConditionalEdit& edit) {
  if (edit.sheet >= worksheets.size() || doc->sheet_locked[edit.sheet] ||
      doc->worksheet_styles[edit.sheet].protected_contents || !edit.range.IsValid() || (!edit.fill && !edit.color)) return false;
  auto* sheet = package->Part(worksheets[edit.sheet]);
  if (!sheet || !sheet->Is(S, "worksheet")) return false;
  // Append at lowest precedence, including priorities assigned to extension rules.
  int highest = 0;
  auto priorities = [&](auto& visit, Node* node) -> void {
    if (node->Is(S, "cfRule") || node->Is(Ns::kSheet2010, "cfRule")) {
      int priority;
      if (base::StringToInt(node->Attr("priority"), &priority)) highest = std::max(highest, priority);
    }
    for (auto& child : node->children) visit(visit, child.get());
  };
  for (auto& child : sheet->children)
    if (child->Is(S, "conditionalFormatting") || child->Is(S, "extLst")) priorities(priorities, child.get());
  std::string path;
  if (highest == std::numeric_limits<int>::max() || !EnsureStylesPart(path)) return false;
  auto* styles = package->Part(path);
  if (!styles) return false;
  auto* dxfs = styles->First(S, "dxfs");
  if (!dxfs) {
    Node* before = nullptr;
    for (auto tag : {"tableStyles", "colors", "extLst"}) if ((before = styles->First(S, tag))) break;
    dxfs = styles->Add("dxfs", before);
  }
  const auto id = dxfs->All(S, "dxf").size();
  auto* dxf = dxfs->Add("dxf", dxfs->First(S, "extLst"));
  if (edit.color) dxf->Add("font")->Add("color")->SetAttr("rgb", base::StringPrintf("FF%06X", *edit.color));
  if (edit.fill) dxf->Add("fill")->Add("patternFill")->Add("bgColor")->SetAttr("rgb", base::StringPrintf("FF%06X", *edit.fill));
  dxfs->SetAttr("count", base::NumberToString(id + 1));
  Node* before = nullptr;
  for (auto tag : {"dataValidations", "hyperlinks", "printOptions", "pageMargins", "pageSetup", "headerFooter", "rowBreaks",
                   "colBreaks", "customProperties", "cellWatches", "ignoredErrors", "smartTags", "drawing", "legacyDrawing",
                   "legacyDrawingHF", "drawingHF", "picture", "oleObjects", "controls", "webPublishItems", "tableParts", "extLst"})
    if ((before = sheet->First(S, tag))) break;
  auto* group = sheet->Add("conditionalFormatting", before);
  group->SetAttr("sqref", edit.range.first.Name() + ":" + edit.range.last.Name());
  auto* rule = group->Add("cfRule");
  rule->SetAttr("type", edit.type);
  rule->SetAttr("priority", base::NumberToString(highest + 1));
  rule->SetAttr("dxfId", base::NumberToString(id));
  if (edit.value) {
    rule->SetAttr("operator", edit.comparison);
    rule->Add("formula")->SetText(base::NumberToString(*edit.value));
  }
  modified.insert(path);
  modified.insert(worksheets[edit.sheet]);
  return true;
}

bool Model::WriteSheetHyperlink(const DocumentEdits::SheetHyperlinkEdit& edit) {
  if (edit.sheet >= worksheets.size() || doc->sheet_locked[edit.sheet] ||
      doc->worksheet_styles[edit.sheet].protected_contents) return false;
  const auto& part = worksheets[edit.sheet];
  auto* sheet = package->Part(part);
  if (!sheet || !sheet->Is(S, "worksheet")) return false;
  const CellRange cell{edit.cell, edit.cell};
  auto* list = sheet->First(S, "hyperlinks");
  std::set<std::string> removed_ids;
  if (list) {
    for (auto* link : list->All(S, "hyperlink")) {
      const auto ref = ReferenceRange(link->Attr("ref"), edit.sheet);
      const auto area = ref ? ref->Resolve({}, {}) : std::nullopt;
      std::vector<CellRange> kept;
      if (!area || !SubtractValidationArea(*area, cell, kept)) continue;
      for (const auto& strip : kept) {
        auto copy = link->Clone();
        copy->SetAttr("ref", ValidationAddress(strip));
        list->Insert(std::move(copy), link);
      }
      auto rid = link->Attr("id", Ns::kOfficeRel);
      if (!rid.empty()) removed_ids.insert(rid);
      list->Take(link);
      modified.insert(part);
    }
  }
  if (!removed_ids.empty()) {
    // A range split or another worksheet node can still use the relationship.
    auto retain = [&](auto&& self, const Node& node) -> void {
      for (const auto& attr : node.attrs)
        if (Namespace(attr.uri) == Ns::kOfficeRel) removed_ids.erase(attr.value);
      if (!removed_ids.empty()) for (const auto& child : node.children) self(self, *child);
    };
    retain(retain, *sheet);
    const auto path = package->RelationshipPart(part);
    if (!path.empty()) {
      auto* rels = package->Part(path);
      if (!rels) return false;
      for (auto* rel : rels->All(Ns::kPackageRel, "Relationship"))
        if (removed_ids.contains(rel->Attr("Id")) && rel->Attr("Type").ends_with("/hyperlink")) {
          rels->Take(rel);
          modified.insert(path);
        }
    }
  }
  if (edit.location.empty() && edit.url.empty()) {
    if (list && list->All(S, "hyperlink").empty()) sheet->Take(list);
    return true;
  }
  if (!list) {
    auto* before = chart_xml::Before(sheet, " printOptions pageMargins pageSetup headerFooter rowBreaks colBreaks customProperties cellWatches ignoredErrors smartTags drawing legacyDrawing legacyDrawingHF drawingHF picture oleObjects controls webPublishItems tableParts extLst ");
    list = sheet->Add("hyperlinks", before);
  }
  auto* link = list->Add("hyperlink");
  link->SetAttr("ref", edit.cell.Name());
  if (!edit.location.empty()) {
    WorksheetStyles::Hyperlink target{cell};
    if (!ResolveCellLink(edit.location, *doc, edit.sheet, target)) return false;
    link->SetAttr("location", edit.location);
  } else {
    const std::string ns = sheet->uri.starts_with("http://purl.") ? "http://purl.oclc.org/ooxml/officeDocument/relationships" :
        "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
    if (ExternalOfficeLink(edit.url).empty() || !chart_xml::LinkPart(*this, part, link, ns, "hyperlink", edit.url, "id", true)) return false;
  }
  modified.insert(part);
  return true;
}

bool Model::WriteValidation(const DocumentEdits::ValidationEdit& edit) {
  if (edit.sheet >= worksheets.size() || doc->sheet_locked[edit.sheet] ||
      doc->worksheet_styles[edit.sheet].protected_contents || !edit.range.IsValid()) return false;
  if (edit.type == "list") {
    if (!edit.clear && edit.choices.empty()) return false;
  } else if (!edit.clear) {
    if ((edit.type != "whole" && edit.type != "decimal" && edit.type != "textLength") ||
        !std::isfinite(edit.minimum) || !std::isfinite(edit.maximum) || edit.minimum > edit.maximum ||
        (edit.type != "decimal" && (std::trunc(edit.minimum) != edit.minimum || std::trunc(edit.maximum) != edit.maximum)) ||
        (edit.type == "textLength" && edit.minimum < 0)) return false;
  }
  auto* sheet = package->Part(worksheets[edit.sheet]);
  if (!sheet || !sheet->Is(S, "worksheet")) return false;
  std::u16string csv;
  for (const auto& choice : edit.choices) {
    if (choice.empty() || std::ranges::any_of(choice, [](char16_t ch) { return ch < 32 || ch == u','; })) return false;
    if (!csv.empty()) csv += u',';
    for (char16_t ch : choice) {
      if (ch == u'"') csv += u'"';
      csv += ch;
    }
    if (csv.size() > 255) return false;
  }
  bool trimmed = false;
  if (auto* extensions = sheet->First(S, "extLst")) {
    for (auto* ext : extensions->All(S, "ext")) {
      auto* rules = ext->First(Ns::kSheet2010, "dataValidations");
      bool changed = false;
      if (!TrimValidationRules(rules, Ns::kSheet2010, edit.range, changed)) return false;
      trimmed |= changed;
      if (changed && rules->All(Ns::kSheet2010, "dataValidation").empty()) {
        ext->Take(rules);
        if (std::ranges::none_of(ext->children, [](const auto& node) { return !node->name.empty(); })) extensions->Take(ext);
      }
    }
  }
  auto* rules = sheet->First(S, "dataValidations");
  bool changed = false;
  if (!TrimValidationRules(rules, S, edit.range, changed)) return false;
  if (edit.clear) {
    if (changed && rules->All(S, "dataValidation").empty()) sheet->Take(rules);
    if (changed || trimmed) modified.insert(worksheets[edit.sheet]);
    return true;
  }
  if (!rules) {
    constexpr std::string_view following[] = {"hyperlinks", "printOptions", "pageMargins", "pageSetup", "headerFooter",
        "rowBreaks", "colBreaks", "customProperties", "cellWatches", "ignoredErrors", "smartTags", "drawing",
        "legacyDrawing", "legacyDrawingHF", "drawingHF", "picture", "oleObjects", "controls", "webPublishItems", "tableParts", "extLst"};
    Node* before = nullptr;
    for (const auto& child : sheet->children)
      if (Namespace(child->uri) == S && std::ranges::contains(following, child->Local())) { before = child.get(); break; }
    rules = sheet->Add("dataValidations", before);
  }
  auto* rule = rules->Add("dataValidation");
  rule->SetAttr("type", edit.type);
  rule->SetAttr("sqref", ValidationAddress(edit.range));
  rule->SetAttr("allowBlank", edit.allow_blank ? "1" : "0");
  rule->SetAttr("showErrorMessage", "1");
  rule->SetAttr("errorStyle", "stop");
  if (edit.type == "list") {
    rule->Add("formula1")->SetText("\"" + EncodeSheetString(csv) + "\"");
  } else {
    rule->SetAttr("operator", "between");
    rule->Add("formula1")->SetText(base::NumberToString(edit.minimum));
    rule->Add("formula2")->SetText(base::NumberToString(edit.maximum));
  }
  rules->SetAttr("count", base::NumberToString(rules->All(S, "dataValidation").size()));
  modified.insert(worksheets[edit.sheet]);
  return true;
}

bool Model::WriteFreezePanes(const DocumentEdits::FreezePanes& edit) {
  if (edit.sheet >= worksheets.size() || !doc->can_save_workbook_view || edit.rows < 0 ||
      edit.rows >= 1048576 || edit.columns < 0 || edit.columns >= 16384) return false;
  auto* sheet = package->Part(worksheets[edit.sheet]);
  if (!sheet || !sheet->Is(S, "worksheet")) return false;
  const auto& styles = doc->worksheet_styles[edit.sheet];
  auto* view = WorksheetViewForEdit(sheet, doc->workbook_view_id);
  auto* pane = view->First(S, "pane");
  const bool freeze = edit.rows || edit.columns;
  const auto origin = edit.origin.value_or(styles.pane_origin.value_or(CellAddress{1,0}));
  const CellAddress first{std::max(edit.rows + 1, origin.row), std::max(edit.columns, origin.column)};
  if (!CellRange{first, first}.IsValid()) return false;
  const auto cell = styles.active_cell;
  const bool right = edit.columns && cell.column >= edit.columns;
  const bool bottom = edit.rows && cell.row > edit.rows;
  const char* side = bottom ? (right ? "bottomRight" : "bottomLeft") : (right ? "topRight" : "topLeft");
  auto previous_side = Attr(pane, "activePane");
  if (previous_side.empty()) previous_side = "topLeft";
  auto selections = view->All(S, "selection");
  Node* active = nullptr;
  for (auto* item : selections) {
    const auto name = item->Attr("pane");
    if (!active && (name.empty() ? "topLeft" : name) == previous_side) active = item;
    else view->Take(item);
  }
  if (!active) {
    auto* before = view->First(S, "pivotSelection");
    active = view->Add("selection", before ? before : view->First(S, "extLst"));
    active->SetAttr("activeCell", cell.Name());
    active->SetAttr("sqref", cell.Name());
  }
  active->SetAttr("pane", side);
  if (freeze) {
    if (!pane) pane = view->Add("pane", view->children.front().get());
    pane->SetAttr("state", "frozen");
    pane->SetAttr("xSplit", base::NumberToString(edit.columns));
    pane->SetAttr("ySplit", base::NumberToString(edit.rows));
    pane->SetAttr("activePane", side);
    pane->SetAttr("topLeftCell", first.Name());
    std::erase_if(view->attrs, [](const Attribute& attr) { return attr.name == "topLeftCell" && attr.uri.empty(); });
  } else {
    if (pane) view->Take(pane);
    view->SetAttr("topLeftCell", first.Name());
  }
  modified.insert(worksheets[edit.sheet]);
  return true;
}

namespace {
// Replace only the settings owned by a custom view. Keep all source definitions
// intact so the user can switch between the saved views repeatedly.
void CopyViewChild(Node* from, Node* to, const char* tag, std::string_view following) {
  for (auto* old : to->All(S, tag)) to->Take(old);
  auto* before = chart_xml::Before(to, following);
  for (auto* child : from->All(S, tag)) {
    auto copy = child->Clone();
    // The saved view may declare prefixes locally (e.g. r:id in pageSetup).
    for (const auto& attr : from->attrs)
      if ((attr.name == "xmlns" || attr.name.starts_with("xmlns:")) &&
          std::ranges::none_of(copy->attrs, [&](const Attribute& own) { return own.name == attr.name; }))
        copy->SetAttr(attr.name, attr.value, attr.uri);
    to->Insert(std::move(copy), before);
  }
}

bool RestoreViewVisibility(Model& model, size_t index, Node* sheet, Node* custom,
                           const std::map<std::string, Node*>& names) {
  auto& doc = *model.doc;
  auto& styles = doc.worksheet_styles[index];
  auto* data = sheet->First(S, "sheetData");
  if (!data || styles.protected_contents) return false;
  std::set<int> rows;
  std::vector<bool> columns(16384);
  for (bool row_axis : {true, false}) {
    if (!SheetFlag(custom, row_axis ? "hiddenRows" : "hiddenColumns")) continue;
    auto it = names.find(row_axis ? "rows" : "cols");
    if (it == names.end()) return false;
    auto areas = ReadPrintAreas(it->second->Value(), index, doc);
    if (areas.empty()) return false;
    for (const auto& area : areas) {
      if (row_axis) {
        if (area.first.column != 0 || area.last.column != 16383 || area.Height() > static_cast<int>(kMaxDocumentBlocks)) return false;
        for (int n = area.first.row; n <= area.last.row; ++n) rows.insert(n);
        if (rows.size() > kMaxDocumentBlocks) return false;
      } else {
        if (area.first.row != 1 || area.last.row != 1048576) return false;
        std::fill(columns.begin() + area.first.column, columns.begin() + area.last.column + 1, true);
      }
    }
  }
  CopyViewChild(custom, sheet, "autoFilter", " sortState dataConsolidate customSheetViews mergeCells phoneticPr conditionalFormatting dataValidations hyperlinks printOptions pageMargins pageSetup headerFooter rowBreaks colBreaks customProperties cellWatches ignoredErrors smartTags drawing legacyDrawing legacyDrawingHF picture oleObjects controls webPublishItems tableParts extLst ");
  styles.filters.clear();
  styles.filtered_rows.clear();
  styles.uncertain_filter_rows.clear();
  styles.sole_filter.clear();
  ReadFilterVisibility(doc, index, sheet->First(S, "autoFilter"), model.worksheets[index]);
  bool active = false;
  for (const auto& filter : styles.filters) {
    if (filter.criteria.empty()) continue;
    active = true;
    if (filter.range.Height() > static_cast<int>(kMaxDocumentBlocks)) return false;
    std::vector<int> candidates;
    for (int n = filter.range.first.row + 1; n <= filter.range.last.row; ++n) candidates.push_back(n);
    for (const auto& [column, rule] : filter.criteria) doc.ClassifyFilterRows(index, filter.range, candidates, rule);
    if (!styles.uncertain_filter_rows.empty()) return false;
  }
  std::set<int> overlapping;
  std::ranges::set_intersection(rows, styles.filtered_rows, std::inserter(overlapping, overlapping.end()));
  WriteManualRows(sheet, overlapping);
  rows.insert(styles.filtered_rows.begin(), styles.filtered_rows.end());
  auto* properties = sheet->First(S, "sheetPr");
  if (!properties && active) properties = sheet->Add("sheetPr", sheet->children.empty() ? nullptr : sheet->children.front().get());
  if (properties) properties->SetAttr("filterMode", active ? "1" : "0");
  if (auto* format = sheet->First(S, "sheetFormatPr"); SheetFlag(format, "zeroHeight")) format->SetAttr("zeroHeight", "0");
  auto pending = rows.begin();
  auto append = [&](int before) {
    while (pending != rows.end() && *pending < before) {
      auto* node = data->Add("row");
      node->SetAttr("r", base::NumberToString(*pending++));
      node->SetAttr("hidden", "1");
    }
  };
  auto children = std::move(data->children);
  data->children.clear();
  int ordinal = 0;
  for (auto& child : children) {
    if (child->Is(S, "row")) {
      ++ordinal;
      if (!child->Attr("r").empty() && !base::StringToInt(child->Attr("r"), &ordinal)) return false;
      append(ordinal);
      const bool hide = pending != rows.end() && *pending == ordinal;
      if (hide) ++pending;
      if (hide != SheetFlag(child.get(), "hidden")) child->SetAttr("hidden", hide ? "1" : "0");
    }
    data->Insert(std::move(child));
  }
  append(1048577);
  // Split existing column definitions only at visibility boundaries. This
  // preserves widths/styles and represents a run of empty hidden columns once.
  auto* group = sheet->First(S, "cols");
  if (!group && std::find(columns.begin(), columns.end(), true) != columns.end())
    group = sheet->Add("cols", data);
  if (group) {
    int next = 1;
    auto gap = [&](int limit, Node* before) {
      while (next < limit) {
        if (!columns[next - 1]) { ++next; continue; }
        int first = next++;
        while (next < limit && columns[next - 1]) ++next;
        auto* col = group->Add("col", before);
        col->SetAttr("min", base::NumberToString(first));
        col->SetAttr("max", base::NumberToString(next - 1));
        col->SetAttr("hidden", "1");
      }
    };
    for (auto* col : group->All(S, "col")) {
      int first, last;
      if (!base::StringToInt(col->Attr("min"), &first) || !base::StringToInt(col->Attr("max"), &last) ||
          first < next || first > last || last > 16384) return false;
      gap(first, col);
      while (next <= last) {
        const int start = next++;
        while (next <= last && columns[next - 1] == columns[start - 1]) ++next;
        auto* piece = next > last ? col : group->Insert(col->Clone(), col);
        piece->SetAttr("min", base::NumberToString(start));
        piece->SetAttr("max", base::NumberToString(next - 1));
        if (SheetFlag(piece, "hidden") != columns[start - 1]) piece->SetAttr("hidden", columns[start - 1] ? "1" : "0");
      }
    }
    gap(16385, nullptr);
  }
  return true;
}

bool ApplyCustomWorkbookView(Model& model, Node* root, size_t selection) {
  auto& doc = *model.doc;
  if (selection >= doc.custom_workbook_views.size() || !doc.sheet_tables.empty()) return false;
  const auto& guid = doc.custom_workbook_views[selection].first;
  auto* views = root->First(S, "customWorkbookViews");
  Node* saved = nullptr;
  for (auto* item : views->All(S, "customWorkbookView"))
    if (item->Attr("guid") == guid) { saved = item; break; }
  if (!saved) return false;
  std::string prefix = "z" + base::ToLowerASCII(guid) + ".wvu.";
  for (char& c : prefix) if (c == '{' || c == '}' || c == '-') c = '_';
  auto* definitions = root->First(S, "definedNames");
  auto tabs = root->First(S, "sheets")->All(S, "sheet");
  bool applied = false;
  for (size_t i = 0; i < model.worksheets.size(); ++i) {
    auto* sheet = model.package->Part(model.worksheets[i]);
    auto* list = First(sheet, S, "customSheetViews");
    if (!list || !sheet->Is(S, "worksheet")) continue;
    for (auto* custom : list->All(S, "customSheetView")) {
      if (!base::EqualsCaseInsensitiveASCII(custom->Attr("guid"), guid)) continue;
      auto tab = std::ranges::find_if(tabs, [&](Node* t) { return t->Attr("sheetId") == model.sheet_ids[i]; });
      if (tab == tabs.end()) return false;
      const auto scope = base::NumberToString(tab - tabs.begin());
      std::map<std::string, Node*> names;
      if (definitions) for (auto* entry : definitions->All(S, "definedName")) {
        if (entry->Attr("localSheetId") != scope) continue;
        const auto key = base::ToLowerASCII(entry->Attr("name"));
        if (key.starts_with(prefix)) names.emplace(key.substr(prefix.size()), entry);
      }
      if (SheetFlag(saved, "includeHiddenRowCol", true) && !RestoreViewVisibility(model, i, sheet, custom, names)) return false;
      if (SheetFlag(saved, "includePrintSettings", true)) {
        constexpr std::string_view order = " printOptions pageMargins pageSetup headerFooter rowBreaks colBreaks customProperties cellWatches ignoredErrors smartTags drawing legacyDrawing legacyDrawingHF drawingHF picture oleObjects controls webPublishItems tableParts extLst ";
        for (const char* tag : {"printOptions", "pageMargins", "pageSetup", "headerFooter", "rowBreaks", "colBreaks"})
          CopyViewChild(custom, sheet, tag, order.substr(order.find(tag) + std::string_view(tag).size()));
        auto* sheet_props = sheet->First(S, "sheetPr");
        if (!sheet_props && SheetFlag(custom, "fitToPage"))
          sheet_props = sheet->Add("sheetPr", sheet->children.empty() ? nullptr : sheet->children.front().get());
        if (sheet_props && (sheet_props->First(S, "pageSetUpPr") || SheetFlag(custom, "fitToPage")))
          chart_xml::Element(sheet_props, "pageSetUpPr")->SetAttr("fitToPage", SheetFlag(custom, "fitToPage") ? "1" : "0");
        if (auto scale = custom->Attr("scale"); !scale.empty()) {
          auto* setup = chart_xml::Element(sheet, "pageSetup", order.substr(order.find("pageSetup") + 9));
          setup->SetAttr("scale", scale);
        }
        for (auto [key, builtin] : {std::pair{"printarea", "_xlnm.Print_Area"}, {"printtitles", "_xlnm.Print_Titles"}}) {
          if (!definitions) continue;
          Node* current = nullptr;
          for (auto* entry : definitions->All(S, "definedName"))
            if (entry->Attr("localSheetId") == scope && base::EqualsCaseInsensitiveASCII(entry->Attr("name"), builtin)) { current = entry; break; }
          auto it = names.find(key);
          if (it == names.end()) {
            if (std::string_view(key) == "printarea" && SheetFlag(custom, "printArea")) return false;
            if (current) definitions->Take(current);
            continue;
          }
          if (!current) current = definitions->Add("definedName");
          current->SetAttr("name", builtin);
          current->SetAttr("localSheetId", scope);
          current->SetText(it->second->Value());
        }
      }
      auto* view = WorksheetViewForEdit(sheet, doc.workbook_view_id);
      for (auto [source, target] : {std::pair{"showFormulas", "showFormulas"}, {"showGridLines", "showGridLines"},
           {"showRowCol", "showRowColHeaders"}, {"zeroValues", "showZeros"}, {"outlineSymbols", "showOutlineSymbols"},
           {"showRuler", "showRuler"}, {"view", "view"}, {"topLeftCell", "topLeftCell"}, {"colorId", "colorId"}}) {
        std::erase_if(view->attrs, [&](const Attribute& a) { return a.uri.empty() && a.name == target; });
        if (auto value = custom->Attr(source); !value.empty()) view->SetAttr(target, value);
      }
      CopyViewChild(custom, view, "pane", " selection pivotSelection extLst ");
      CopyViewChild(custom, view, "selection", " pivotSelection extLst ");
      model.modified.insert(model.worksheets[i]);
      applied = true;
      break;
    }
  }
  const auto active = std::ranges::find(model.sheet_ids, saved->Attr("activeSheetId"));
  if (active != model.sheet_ids.end()) {
    const size_t index = active - model.sheet_ids.begin();
    if (std::ranges::find(doc.visible_sheets, index) != doc.visible_sheets.end() &&
        !model.WriteWorkbookTabs(root, {index, index})) return false;
  }
  auto* book_views = root->First(S, "bookViews");
  if (!book_views) book_views = root->Add("bookViews", root->First(S, "sheets"));
  auto windows = book_views->All(S, "workbookView");
  auto* window = windows.empty() ? book_views->Add("workbookView") : windows.at(doc.workbook_view_id);
  for (auto key : {"showSheetTabs", "showHorizontalScroll", "showVerticalScroll", "tabRatio"}) {
    std::erase_if(window->attrs, [&](const Attribute& a) { return a.uri.empty() && a.name == key; });
    if (auto value = saved->Attr(key); !value.empty()) window->SetAttr(key, value);
  }
  model.modified.insert(model.package->main);
  return applied;
}
}  // namespace

bool Model::WriteSheetAction(Node* root, const DocumentEdits::SheetAction& action) {
  using Kind = DocumentEdits::SheetAction::Kind;
  if (package->signed_package || action.sheet >= worksheets.size()) return false;
  if (action.kind == Kind::kCustomView) return ApplyCustomWorkbookView(*this, root, action.destination);
  auto* list = root->First(S, "sheets");
  const auto tabs = list->All(S, "sheet");
  auto tab_for = [&](size_t sheet) {
    return std::ranges::find_if(tabs, [&](Node* tab) { return tab->Attr("sheetId") == sheet_ids[sheet]; });
  };
  const auto found = tab_for(action.sheet);
  if (found == tabs.end()) return false;
  Node* source = *found;
  if (action.kind == Kind::kRowOutline || action.kind == Kind::kColumnOutline) {
    const auto& path = worksheets[action.sheet];
    auto* sheet = package->Part(path);
    if (!sheet || doc->sheet_locked[action.sheet] || action.destination > 1048576 ||
        !ToggleOutline(sheet, doc->worksheet_styles[action.sheet], action.kind == Kind::kRowOutline, action.destination)) return false;
    auto& styles = doc->worksheet_styles[action.sheet];
    auto& group = (action.kind == Kind::kRowOutline ? styles.row_outline : styles.column_outline).at(action.destination);
    group.collapsed = !group.collapsed;
    modified.insert(path);
    return true;
  }
  const bool appearance = action.kind == Kind::kGrid || action.kind == Kind::kView || action.kind == Kind::kColor;
  if (!appearance && doc->workbook_structure_locked) return false;
  if (appearance) {
    const auto& path = worksheets[action.sheet];
    auto* part = package->Part(path);
    if (!part) return false;
    if (action.kind == Kind::kColor) {
      auto* props = part->First(S, "sheetPr");
      if (!props && action.color) props = part->Add("sheetPr", part->children.empty() ? nullptr : part->children.front().get());
      if (!props) return true;
      auto* color = props->First(S, "tabColor");
      if (!color && !action.color) return true;
      if (color) props->Take(color);
      if (action.color) {
        color = props->Add("tabColor", props->children.empty() ? nullptr : props->children.front().get());
        color->SetAttr("rgb", base::StringPrintf("FF%06X", *action.color & 0xffffff));
      }
    } else {
      if (doc->worksheet_styles[action.sheet].chart_sheet) return false;
      auto* view = WorksheetViewForEdit(part, doc->workbook_view_id);
      if (action.kind == Kind::kView) {
        const auto& styles = doc->worksheet_styles[action.sheet];
        constexpr std::array kinds{"normal", "pageLayout", "pageBreakPreview"};
        if (action.destination >= kinds.size()) return false;
        view->SetAttr(styles.zoom_attributes[static_cast<size_t>(styles.view)], base::NumberToString(styles.zoom_percent));
        view->SetAttr("view", kinds[action.destination]);
        view->SetAttr("zoomScale", base::NumberToString(styles.view_zoom[action.destination]));
      } else view->SetAttr("showGridLines", doc->worksheet_styles[action.sheet].show_gridlines ? "0" : "1");
    }
    modified.insert(path);
    return true;
  }
  if (action.kind == Kind::kRename) {
    const auto& name = action.name;
    if (!OfficeDocument::ValidWorksheetName(name)) return false;
    const auto folded = base::i18n::FoldCase(name);
    for (auto* tab : tabs)
      if (tab != source && base::i18n::FoldCase(DecodeSheetString(tab->Attr("name"))) == folded) return false;
    const auto old = DecodeSheetString(source->Attr("name"));
    if (old == name) return true;
    const auto old_folded = base::i18n::FoldCase(old);
    std::string replacement;
    if (!base::UTF16ToUTF8(name.data(), name.size(), &replacement)) return false;
    for (const auto& [path, bytes] : package->data->parts) {
      const auto type = package->Type(path);
      if (path != package->main && !type.ends_with(".worksheet+xml") && !type.ends_with(".table+xml") &&
          !type.ends_with(".chart+xml") && type != "application/vnd.ms-office.chartex+xml" && !type.ends_with(".pivotCacheDefinition+xml") &&
          !type.ends_with(".chartsheet+xml")) continue;
      auto* part = package->Part(path);
      bool changed = false;
      if (!part || !RenameReferences(*part, old_folded, replacement, changed)) return false;
      if (changed) modified.insert(path);
    }
    source->SetAttr("name", EncodeSheetString(name));
  } else if (action.kind == Kind::kMove) {
    if (action.destination >= worksheets.size()) return false;
    const auto to = tab_for(action.destination);
    if (to == tabs.end() || found == to) return false;
    auto item = list->Take(source);
    list->Insert(std::move(item), found < to ? (*to)->Next() : *to);
    const auto ordered = list->All(S, "sheet");
    auto remap = [&](Node* node, const char* attr, bool implicit_zero) {
      const auto value = node->Attr(attr);
      size_t old = 0;
      if (value.empty() ? !implicit_zero : !base::StringToSizeT(value, &old)) return;
      if (old >= tabs.size()) return;
      const size_t index = std::ranges::find(ordered, tabs[old]) - ordered.begin();
      if (index != old) node->SetAttr(attr, base::NumberToString(index));
    };
    if (auto* names = root->First(S, "definedNames"))
      for (auto* name : names->All(S, "definedName")) remap(name, "localSheetId", false);
    if (auto* views = root->First(S, "bookViews"))
      for (auto* view : views->All(S, "workbookView")) {
        remap(view, "firstSheet", true);
        remap(view, "activeTab", true);
      }
  } else {
    const bool hide = action.kind == Kind::kHide;
    const auto& visible = doc->visible_sheets;
    const auto it = std::ranges::find(visible, action.sheet);
    if (hide) {
      if (it == visible.end() || visible.size() <= 1) return false;
      const size_t adjacent = std::next(it) == visible.end() ? *std::prev(it) : *std::next(it);
      const size_t active = doc->opening_sheet.value_or(action.sheet);
      const size_t next = active == action.sheet ? adjacent : active;
      const size_t first = visible[std::min(doc->opening_tab_slot.value_or(0), visible.size() - 1)];
      if (!WriteWorkbookTabs(root, {next, first == action.sheet ? adjacent : first})) return false;
      // Other saved windows must also open on a visible tab.
      const size_t old_tab = found - tabs.begin();
      const size_t fallback = tab_for(adjacent) - tabs.begin();
      if (auto* views = root->First(S, "bookViews")) {
        for (auto* view : views->All(S, "workbookView")) {
          for (const char* attr : {"firstSheet", "activeTab"}) {
            const auto value = view->Attr(attr);
            size_t index = 0;
            if ((value.empty() || base::StringToSizeT(value, &index)) && index == old_tab)
              view->SetAttr(attr, base::NumberToString(fallback));
          }
        }
      }
      auto* part = package->Part(worksheets[action.sheet]);
      if (!part) return false;
      if (auto* views = part->First(S, "sheetViews"))
        for (auto* view : views->All(S, "sheetView"))
          if (SheetFlag(view, "tabSelected")) {
            view->SetAttr("tabSelected", "0");
            modified.insert(worksheets[action.sheet]);
          }
    } else {
      if (source->Attr("state") != "hidden") return false;
      if (!WriteWorkbookTabs(root, {action.sheet, visible.empty() ? action.sheet : visible.front()})) return false;
    }
    source->SetAttr("state", hide ? "hidden" : "visible");
  }
  modified.insert(package->main);
  return true;
}

bool Model::WriteWorkbookTabs(Node* root, DocumentEdits::WorkbookTabs tabs) {
  if (tabs.active >= sheet_ids.size() || tabs.first >= sheet_ids.size()) return false;
  auto* sheets = root->First(S, "sheets");
  auto list = sheets->All(S, "sheet");
  auto index = [&](size_t sheet) {
    return std::ranges::find_if(list, [&](Node* tab) { return tab->Attr("sheetId") == sheet_ids[sheet]; }) - list.begin();
  };
  const size_t active = index(tabs.active), first = index(tabs.first);
  if (active >= list.size() || first >= list.size()) return false;
  auto* views = root->First(S, "bookViews");
  if (!views) views = root->Add("bookViews", sheets);
  const auto windows = views->All(S, "workbookView");
  auto* view = windows.empty() ? views->Add("workbookView") : windows.at(doc->workbook_view_id);
  if (doc->opening_sheet != tabs.active) {
    for (size_t i = 0; i < list.size(); ++i) {
      auto rel = links.find(list[i]->Attr("id", Ns::kOfficeRel));
      if (rel == links.end()) return false;
      if (!rel->second.Is("worksheet") && !rel->second.Is("chartsheet")) continue;
      auto* part = package->Part(rel->second.target);
      if (!part) return false;
      auto* sheet_views = part->First(S, "sheetViews");
      if (i == active && !sheet_views) {
        Node* before = nullptr;
        for (const auto& child : part->children)
          if (Namespace(child->uri) == S && !child->Is(S, "sheetPr") && !child->Is(S, "dimension")) { before = child.get(); break; }
        sheet_views = part->Add("sheetViews", before);
      }
      if (!sheet_views) continue;
      auto* selected = SheetViewForWindow(sheet_views, doc->workbook_view_id, i == active);
      if (selected && SheetFlag(selected, "tabSelected") != (i == active)) {
        selected->SetAttr("tabSelected", i == active ? "1" : "0");
        modified.insert(rel->second.target);
      }
    }
  }
  if (doc->opening_sheet != tabs.active) view->SetAttr("activeTab", base::NumberToString(active));
  const size_t original_slot = doc->opening_tab_slot.value_or(0);
  if (original_slot >= doc->visible_sheets.size() || tabs.first != doc->visible_sheets[original_slot])
    view->SetAttr("firstSheet", base::NumberToString(first));
  modified.insert(package->main);
  return true;
}

namespace {
constexpr char kNoteVml[] = "urn:schemas-microsoft-com:vml";
constexpr char kNoteClient[] = "urn:schemas-microsoft-com:office:excel";

struct NoteDrawing {
  std::string path;
  raw_ptr<Node> root = nullptr;
  std::map<CellAddress, Node*> shapes;
  std::set<std::string> ids;
  std::string type;
  unsigned next_id = 1025;

  bool Open(Model& model, const std::string& owner, Node* worksheet, const std::string& rel_ns, bool create) {
    auto* drawing = worksheet->First(S, "legacyDrawing");
    if (drawing) {
      path = chart_xml::LinkedPart(*model.package, owner, drawing, "vmlDrawing");
      if (path.empty()) return false;
    } else if (create) {
      path = chart_xml::NewPart(*model.package, model.package->main, "drawings/vmlDrawing", ".vml");
      if (!model.package->AddPart(path, "<xml/>", "application/vnd.openxmlformats-officedocument.vmlDrawing")) return false;
      drawing = worksheet->Add("legacyDrawing", chart_xml::Before(worksheet,
          " legacyDrawingHF drawingHF picture oleObjects controls webPublishItems tableParts extLst "));
      if (!chart_xml::LinkPart(model, owner, drawing, rel_ns, "vmlDrawing", path)) return false;
      model.modified.insert(owner);
      model.modified.insert("[Content_Types].xml");
    } else return true;
    root = model.package->Part(path);
    if (!root) return false;
    auto index = [&](auto& visit, Node* node) -> bool {
      const auto id = node->Attr("id");
      if (!id.empty()) ids.insert(id);
      if (node->uri == kNoteVml && node->Local() == "shapetype" &&
          std::ranges::any_of(node->attrs, [](const auto& attribute) {
            return attribute.uri == "urn:schemas-microsoft-com:office:office" && attribute.name.ends_with(":spt") && attribute.value == "202";
          })) type = id;
      if (node->uri == kNoteClient && node->Local() == "ClientData" && node->Attr("ObjectType") == "Note" &&
          node->parent && node->parent->uri == kNoteVml && node->parent->Local() == "shape") {
        int row = -1, column = -1;
        for (const auto& child : node->children) {
          if (child->uri != kNoteClient) continue;
          if (child->Local() == "Row") base::StringToInt(child->Value(), &row);
          if (child->Local() == "Column") base::StringToInt(child->Value(), &column);
        }
        if (row >= 0 && row < 1048576 && column >= 0 && column < 16384 &&
            !shapes.emplace(CellAddress{row + 1, column}, node->parent.get()).second) return false;
      }
      for (const auto& child : node->children) if (!visit(visit, child.get())) return false;
      return true;
    };
    return index(index, root);
  }

  void Add(CellAddress cell) {
    if (type.empty()) {
      type = "_x0000_t202";
      while (!ids.insert(type).second) type += "_";
      auto* definition = chart_xml::Foreign(root, "v:shapetype", kNoteVml);
      definition->SetAttr("id", type);
      definition->SetAttr("coordsize", "21600,21600");
      definition->SetAttr("xmlns:o", "urn:schemas-microsoft-com:office:office", "http://www.w3.org/2000/xmlns/");
      definition->SetAttr("o:spt", "202", "urn:schemas-microsoft-com:office:office");
      definition->SetAttr("path", "m,l,21600r21600,l21600,xe");
    }
    auto* shape = chart_xml::Foreign(root, "v:shape", kNoteVml);
    std::string id;
    do { id = "_x0000_s" + base::NumberToString(next_id++); } while (!ids.insert(id).second);
    shape->SetAttr("id", id);
    shape->SetAttr("type", "#" + type);
    shape->SetAttr("style", "position:absolute;width:108pt;height:54pt;visibility:hidden");
    shape->SetAttr("fillcolor", "#ffffe1");
    chart_xml::Foreign(shape, "v:textbox", kNoteVml);
    auto* data = chart_xml::Foreign(shape, "x:ClientData", kNoteClient);
    data->SetAttr("ObjectType", "Note");
    data->Add("MoveWithCells");
    data->Add("SizeWithCells");
    const int left = std::min(cell.column + 1, 16381), top = std::clamp(cell.row - 2, 0, 1048571);
    data->Add("Anchor")->SetText(base::StringPrintf("%d, 8, %d, 2, %d, 8, %d, 2", left, top, left + 2, top + 4));
    data->Add("Row")->SetText(base::NumberToString(cell.row - 1));
    data->Add("Column")->SetText(base::NumberToString(cell.column));
  }
};
}  // namespace

bool Model::WriteSheetNotes(const DocumentEdits::SheetNoteTexts& edits) {
  std::map<std::string, size_t> owners;
  for (const auto& worksheet : worksheets) {
    Relationships relations;
    if (!package->ReadLinks(worksheet, relations)) return false;
    for (const auto& [rid, rel] : relations)
      if (rel.Is("comments") || rel.Is("vmlDrawing")) ++owners[rel.target];
  }
  for (const auto& [sheet, values] : edits) {
    if (sheet >= worksheets.size() || doc->sheet_locked[sheet] || doc->worksheet_styles[sheet].protected_contents) return false;
    const auto& notes = doc->worksheet_styles[sheet].notes;
    if (std::ranges::none_of(values, [&](const auto& item) {
          auto found = notes.find(item.first);
          return item.second.author || (found == notes.end() ? item.second.text.has_value() :
              found->second.thread || !item.second.text || found->second.comment.text != *item.second.text);
        })) continue;
    const auto& owner = worksheets[sheet];
    auto* worksheet = package->Part(owner);
    Relationships sheet_links;
    if (!worksheet || !package->ReadLinks(owner, sheet_links)) return false;
    const std::string rel_ns = worksheet->uri.starts_with("http://purl.") ? "http://purl.oclc.org/ooxml/officeDocument/relationships" :
        "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
    const bool adding = std::ranges::any_of(values, [](const auto& item) { return item.second.author.has_value(); });
    const bool removing = std::ranges::any_of(values, [](const auto& item) { return !item.second.text.has_value(); });
    const auto* legacy = worksheet->First(S, "legacyDrawing");
    const auto drawing_id = legacy ? legacy->Attr("id", Ns::kOfficeRel) : std::string();
    for (auto& [rid, relationship] : sheet_links) {
      const bool drawing = (adding || removing) && rid == drawing_id && relationship.Is("vmlDrawing");
      if ((!drawing && !relationship.Is("comments")) || owners[relationship.target] <= 1) continue;
      const auto copy = chart_xml::CopyPeer(*this, relationship.target, drawing ? "vmlDrawing" : "comments");
      const auto rels_path = package->RelationshipPart(owner);
      auto* relations = package->Part(rels_path);
      if (copy.empty() || !relations) return false;
      for (auto* item : relations->All(Ns::kPackageRel, "Relationship"))
        if (item->Attr("Id") == rid) item->SetAttr("Target", "/" + copy);
      --owners[relationship.target];
      relationship.target = copy;
      modified.insert(rels_path);
    }
    const auto* rel = Related(sheet_links, "comments");
    std::string path;
    if (rel) path = rel->target;
    else if (adding) {
      path = chart_xml::NewPart(*package, package->main, "comments");
      if (!package->AddPart(path, "<comments xmlns=\"" + worksheet->uri + "\"><authors/><commentList/></comments>",
                            "application/vnd.openxmlformats-officedocument.spreadsheetml.comments+xml") ||
          !chart_xml::LinkPart(*this, owner, nullptr, rel_ns, "comments", path)) return false;
      modified.insert("[Content_Types].xml");
    } else {
      if (std::ranges::any_of(values, [](const auto& item) { return item.second.text.has_value(); })) return false;
      continue;
    }
    auto* comments = package->Part(path);
    auto* list = First(comments, S, "commentList");
    auto* authors = First(comments, S, "authors");
    if (!list || !authors) return false;
    std::map<std::u16string, size_t> author_ids;
    size_t next_author = 0;
    for (auto* name : authors->All(S, "author")) author_ids.try_emplace(DecodeSheetString(name->Value()), next_author++);
    std::map<CellAddress, Node*> records;
    for (auto* item : list->All(S, "comment")) {
      auto cell = CellAddress::Parse(item->Attr("ref"));
      if (cell && values.contains(*cell) && !records.emplace(*cell, item).second) return false;
    }
    NoteDrawing drawing;
    if ((adding || removing) && !drawing.Open(*this, owner, worksheet, rel_ns, adding)) return false;
    for (const auto& [cell, edit] : values) {
      auto old = notes.find(cell);
      if (old != notes.end() && old->second.thread) return false;
      auto it = records.find(cell);
      Node* record = it == records.end() ? nullptr : it->second;
      if (!edit.text) {
        if (record) {
          list->Take(record);
          modified.insert(path);
        }
        if (auto shape = drawing.shapes.find(cell); shape != drawing.shapes.end()) {
          shape->second->parent->Take(shape->second);
          modified.insert(drawing.path);
        }
        continue;
      }
      if (edit.text->size() > 32767 || (!record && !edit.author)) return false;
      if (edit.author) {
        if (edit.author->empty() || edit.author->size() > 32767) return false;
        if (!record) {
          record = list->Add("comment");
          record->SetAttr("ref", cell.Name());
          record->Add("text");
        }
        auto [author, inserted] = author_ids.try_emplace(*edit.author, next_author);
        if (inserted) {
          authors->Add("author")->SetText(EncodeSheetString(*edit.author), true);
          ++next_author;
        }
        record->SetAttr("authorId", base::NumberToString(author->second));
        if (!drawing.shapes.contains(cell)) {
          drawing.Add(cell);
          modified.insert(drawing.path);
        }
      } else if (old != notes.end() && old->second.comment.text == *edit.text) continue;
      auto* rich = record->First(S, "text");
      if (!rich) return false;
      rich->children.clear();
      rich->Add("t")->SetText(EncodeSheetString(*edit.text), true);
      modified.insert(path);
    }
    if (removing && !list->First(S, "comment") && rel) {
      const auto rels_path = package->RelationshipPart(owner);
      auto* relations = package->Part(rels_path);
      auto* types = package->Part("[Content_Types].xml");
      if (!relations || !types) return false;
      for (auto* entry : relations->All(Ns::kPackageRel, "Relationship")) {
        const auto it = sheet_links.find(entry->Attr("Id"));
        if (it != sheet_links.end() && &it->second == rel) relations->Take(entry);
      }
      const auto comment_rels = package->RelationshipPart(path);
      for (auto* entry : types->All(Ns::kTypes, "Override")) {
        const auto part = entry->Attr("PartName");
        if (base::EqualsCaseInsensitiveASCII(part, "/" + path) ||
            (!comment_rels.empty() && base::EqualsCaseInsensitiveASCII(part, "/" + comment_rels))) types->Take(entry);
      }
      modified.insert({rels_path, "[Content_Types].xml"});
      modified.erase(path);
      package->removed_parts.insert(path);
      if (!comment_rels.empty()) {
        modified.erase(comment_rels);
        package->removed_parts.insert(comment_rels);
      }
    }
  }
  return true;
}

bool Model::WriteSheetSelection(size_t sheet, const DocumentEdits::SheetSelection& state) {
  const auto address = state.address;
  if (sheet >= worksheets.size() || !CellRange{address, address}.IsValid()) return false;
  auto* root = package->Part(worksheets[sheet]);
  if (!root) return false;
  auto* views = root->First(S, "sheetViews");
  if (!views) {
    Node* before = nullptr;
    for (const auto& child : root->children)
      if (Namespace(child->uri) == S && !child->Is(S, "sheetPr") && !child->Is(S, "dimension")) { before = child.get(); break; }
    views = root->Add("sheetViews", before);
  }
  auto* view = SheetViewForWindow(views, doc->workbook_view_id, true);
  if (state.zoom) {
    if (*state.zoom < 10 || *state.zoom > 400) return false;
    const auto zoom = base::NumberToString(*state.zoom);
    const auto kind = view->Attr("view");
    view->SetAttr("zoomScale", zoom);
    view->SetAttr(kind == "pageLayout" ? "zoomScalePageLayoutView" :
                  kind == "pageBreakPreview" ? "zoomScaleSheetLayoutView" : "zoomScaleNormal", zoom);
    modified.insert(worksheets[sheet]);
    if (!state.write_selection) return true;
  }
  auto* split = view->First(S, "pane");
  auto pane = Attr(split, "activePane");
  const auto& styles = doc->worksheet_styles[sheet];
  if (split && (styles.frozen_rows || styles.frozen_columns)) {
    const bool right = styles.frozen_columns && address.column >= styles.frozen_columns;
    const bool bottom = styles.frozen_rows && address.row > styles.frozen_rows;
    pane = bottom ? (right ? "bottomRight" : "bottomLeft") : (right ? "topRight" : "topLeft");
    split->SetAttr("activePane", pane);
  }
  if (split && (styles.split_x || styles.split_y) && !state.pane.empty()) {
    if (state.leading) view->SetAttr("topLeftCell", state.leading->Name());
    if (state.trailing) split->SetAttr("topLeftCell", state.trailing->Name());
    pane = state.pane;
    split->SetAttr("activePane", pane);
  }
  if (pane.empty()) pane = "topLeft";
  auto write_pane = [&](const std::string& side_name, CellAddress cell, const std::vector<CellRange>& ranges) {
    Node* selection = nullptr;
    for (auto* item : view->All(S, "selection")) {
      auto side = item->Attr("pane");
      if ((side.empty() ? "topLeft" : side) == side_name) { selection = item; break; }
    }
    if (!selection) {
      auto* before = view->First(S, "pivotSelection");
      selection = view->Add("selection", before ? before : view->First(S, "extLst"));
      if (side_name != "topLeft") selection->SetAttr("pane", side_name);
    }
    selection->SetAttr("activeCell", cell.Name());
    std::string refs;
    size_t active_range = 0;
    size_t previous_range = 0;
    base::StringToSizeT(selection->Attr("activeCellId"), &previous_range);
    for (size_t i = 0; i < ranges.size(); ++i) {
      const auto& range = ranges[i];
      if (!range.IsValid()) return false;
      if (!refs.empty()) refs += ' ';
      refs += range.first.Name();
      if (range.first != range.last) refs += ":" + range.last.Name();
      if (range.Contains(cell)) active_range = i;
    }
    if (previous_range < ranges.size() && ranges[previous_range].Contains(cell)) active_range = previous_range;
    selection->SetAttr("sqref", refs.empty() ? cell.Name() : refs);
    std::erase_if(selection->attrs, [](const auto& attr) { return attr.name == "activeCellId" && attr.uri.empty(); });
    if (active_range) selection->SetAttr("activeCellId", base::NumberToString(active_range));
    return true;
  };
  for (const auto& [name, local] : state.panes)
    if (name != pane && (!styles.panes.contains(name) || styles.panes.at(name) != local) &&
        !write_pane(name, local.address, local.ranges)) return false;
  if (!write_pane(pane, address, state.ranges)) return false;
  modified.insert(worksheets[sheet]);
  return true;
}

bool Model::WriteTrackSize(SheetTrack track, double size, bool automatic) {
  if (!doc->CanResizeTrack(track) || !std::isfinite(size) || size <= 0 ||
      size > (track.axis == SheetAxis::kRow ? 409.5 : 255.)) return false;
  const auto& path = worksheets.at(track.sheet);
  auto* sheet = package->Part(path);
  if (track.axis == SheetAxis::kRow) {
    auto* row = EnsureRow(sheet, track.index);
    if (!row) return false;
    row->SetAttr("ht", base::NumberToString(size));
    row->SetAttr("customHeight", automatic ? "0" : "1");
    if (automatic) std::erase_if(row->attrs, [](const Attribute& attr) {
      return Namespace(attr.uri) == Ns::kSheetAc && attr.name.ends_with(":dyDescent");
    });
  } else {
    const int column = track.index + 1;
    auto* target = EnsureColumn(sheet, column);
    if (!target) return false;
    target->SetAttr("width", base::NumberToString(size));
    target->SetAttr("customWidth", "1");
    if (automatic) target->SetAttr("bestFit", "1");
    else std::erase_if(target->attrs, [](const Attribute& a) { return a.uri.empty() && a.name == "bestFit"; });
  }
  modified.insert(path);
  return true;
}

bool Model::ResizePivot(size_t sheet, CellRange old, CellRange result, int data_row, int data_column,
                        const std::vector<PivotTrack>& rows, const std::vector<PivotTrack>& columns) {
  auto* worksheet = package->Part(worksheets[sheet]);
  auto& styles = doc->worksheet_styles[sheet];
  const int first_changed = std::min(old.first.row, result.first.row);
  const int last_changed = std::max(old.last.row, result.last.row);
  const auto padding = ReadBorderPadding(worksheet, *doc, sheet, first_changed, last_changed);
  if (!padding) return false;
  std::map<CellAddress, std::unique_ptr<Node>> originals;
  for (int r = old.first.row; r <= old.last.row; ++r) {
    for (int c = old.first.column; c <= old.last.column; ++c) {
      Node* row = nullptr;
      auto* cell = EnsureCell(worksheet, {r, c}, row);
      if (!cell || cell->First(S, "f")) return false;
      originals.emplace(CellAddress{r, c}, cell->Clone());
      cell->children.clear();
      std::erase_if(cell->attrs, [](const Attribute& attr) { return attr.name == "t" || attr.name == "s"; });
    }
  }
  bool shared_strings_used = false;
  for (const auto& [address, cell] : originals) shared_strings_used |= cell->Attr("t") == "s";
  for (size_t r = 0; r < rows.size(); ++r) {
    for (size_t c = 0; c < columns.size(); ++c) {
      CellAddress dest{result.first.row + int(r), result.first.column + int(c)};
      Node* row = nullptr;
      auto* cell = EnsureCell(worksheet, dest, row);
      if (!cell) return false;
      if (!old.Contains(dest) && (cell->First(S, "f") || cell->First(S, "v") || cell->First(S, "is") ||
          styles.InPivot(dest) || styles.MergeAt(dest) ||
          std::ranges::any_of(doc->reserved_cells[sheet], [&](const auto& range) { return range.Contains(dest); }) ||
          std::ranges::any_of(doc->sheet_tables, [&](const auto& entry) {
            return entry.second.sheet == sheet && entry.second.range.Contains(dest);
          }))) return false;
      const auto& source = originals.at({old.first.row + rows[r].original, old.first.column + columns[c].original});
      cell->attrs = source->attrs;
      cell->SetAttr("r", dest.Name());
      cell->children.clear();
      const auto* track = int(c) == data_column - rows[r].label_offset ? &rows[r] : int(r) == data_row - columns[c].label_offset ? &columns[c] : nullptr;
      const auto* parent = int(c) == data_column - 2 && rows[r].parent_label ? &rows[r] :
                           int(r) == data_row - 2 && columns[c].parent_label ? &columns[c] : nullptr;
      const auto* label = parent ? &*parent->parent_label : track && track->label ? &*track->label : nullptr;
      std::string_view error = parent ? parent->parent_error : track ? std::string_view(track->error) : std::string_view();
      if (auto it = rows[r].axis_labels.find(int(c)); it != rows[r].axis_labels.end()) {
        label = &it->second.first;
        error = it->second.second;
      }
      if (auto it = columns[c].axis_labels.find(int(r)); it != columns[c].axis_labels.end()) {
        label = &it->second.first;
        error = it->second.second;
      }
      if (!error.empty()) {
        cell->SetAttr("t", "e");
        cell->Add("v")->SetText(std::string(error));
      } else if (label) {
        if (auto* text = std::get_if<std::u16string>(label)) {
          cell->SetAttr("t", "inlineStr");
          cell->Add("is")->Add("t")->SetText(EncodeSheetString(*text), true);
        } else if (auto* number = std::get_if<double>(label)) {
          cell->SetAttr("t", "n");
          cell->Add("v")->SetText(base::NumberToString(*number));
        } else if (auto* flag = std::get_if<bool>(label)) {
          cell->SetAttr("t", "b");
          cell->Add("v")->SetText(*flag ? "1" : "0");
        } else cell->SetAttr("t", "n");
      } else for (const auto& child : source->children) cell->Insert(child->Clone());
      std::erase_if(row->attrs, [](const Attribute& attr) { return attr.name == "spans"; });
    }
  }
  if (auto* merged = worksheet->First(S, "mergeCells")) {
    auto spans = [](const std::vector<PivotTrack>& tracks, int first, int last, int origin) {
      std::vector<std::pair<int, int>> runs;
      for (size_t i = 0; i < tracks.size(); ++i) {
        const int source = origin + tracks[i].original;
        if (source < first || source > last) continue;
        if (runs.empty() || runs.back().second + 1 != origin + int(i) ||
            (first == last || tracks[i].group != tracks[i - 1].group))
          runs.emplace_back(origin + i, origin + i);
        else runs.back().second = origin + i;
      }
      return runs;
    };
    std::vector<CellRange> ranges;
    for (auto* entry : merged->All(S, "mergeCell")) {
      auto range = CellRange::Parse(entry->Attr("ref"));
      if (!range) return false;
      if (range->first.row > old.last.row || range->last.row < old.first.row ||
          range->first.column > old.last.column || range->last.column < old.first.column) {
        ranges.push_back(*range);
        continue;
      }
      if (!old.Contains(range->first) || !old.Contains(range->last)) return false;
      auto row_spans = spans(rows, range->first.row, range->last.row, old.first.row);
      auto col_spans = spans(columns, range->first.column, range->last.column, old.first.column);
      merged->Take(entry);
      for (auto [top, bottom] : row_spans) for (auto [left, right] : col_spans) {
        CellRange projected{{top, left}, {bottom, right}};
        // If the old leading category disappeared, the copied first cell
        // can be an empty merge continuation. Recover the original heading.
        const auto& row_track = rows[top - result.first.row];
        const auto& col_track = columns[left - result.first.column];
        const bool new_heading = col_track.axis_labels.contains(top - result.first.row) ||
                                 row_track.axis_labels.contains(left - result.first.column) ||
                                 (row_track.parent_label && left == result.first.column + data_column - 2) ||
                                 (row_track.label && left == result.first.column + data_column - row_track.label_offset) ||
                                 (col_track.parent_label && top == result.first.row + data_row - 2) ||
                                 (col_track.label && top == result.first.row + data_row - col_track.label_offset);
        if (!new_heading && (old.first.row + row_track.original != range->first.row ||
                             old.first.column + col_track.original != range->first.column)) {
          Node* row = nullptr;
          auto* cell = EnsureCell(worksheet, projected.first, row);
          if (!cell) return false;
          const auto& original = originals.at(range->first);
          cell->attrs = original->attrs;
          cell->SetAttr("r", projected.first.Name());
          cell->children.clear();
          for (const auto& child : original->children) cell->Insert(child->Clone());
        }
        if (projected.first == projected.last) continue;
        merged->Add("mergeCell")->SetAttr("ref", projected.first.Name() + ":" + projected.last.Name());
        ranges.push_back(projected);
      }
    }
    styles.merges = std::move(ranges);
    styles.IndexMerges();
    if (styles.merges.empty()) worksheet->Take(merged);
    else merged->SetAttr("count", base::NumberToString(styles.merges.size()));
  }
  if (shared_strings_used && !strings_part.empty()) {
    ClearSharedStringCounts(package->Part(strings_part));
    modified.insert(strings_part);
  }
  if (!UpdateBorderHeights(worksheet, *doc, sheet, first_changed, last_changed, *padding)) return false;
  if (auto* dim = worksheet->First(S, "dimension")) worksheet->Take(dim);
  modified.insert(worksheets[sheet]);
  return true;
}

// Read the refreshed cells from the package. The document's sparse cell index
// still describes the report before new members and labels were projected.
bool Model::FitPivotTracks(size_t sheet, CellRange range) {
  auto* worksheet = package->Part(worksheets[sheet]);
  auto* data = First(worksheet, S, "sheetData");
  if (!data) return false;
  const auto& styles = doc->worksheet_styles[sheet];
  const int digit = doc->SheetDigitWidth();
  std::map<size_t, gfx::FontList> fonts;
  std::map<int, double> widths;
  int r = 0;
  for (auto* row : data->All(S, "row")) {
    ++r;
    if (!row->Attr("r").empty() && !base::StringToInt(row->Attr("r"), &r)) return false;
    if (r < range.first.row || styles.RowHidden(r)) continue;
    if (r > range.last.row) break;
    if (!row->UnpackRowChildren()) return false;
    double needed = 0;
    int c = -1;
    for (auto* cell : row->All(S, "c")) {
      ++c;
      if (const auto ref = cell->Attr("r"); !ref.empty()) {
        auto at = CellAddress::Parse(ref);
        if (!at) return false;
        c = at->column;
      }
      if (c > range.last.column) break;
      const CellAddress at{r, c};
      if (c < range.first.column || styles.Hidden(at) || styles.MergeAt(at)) continue;
      size_t style = styles.At(at);
      if (!cell->Attr("s").empty() && !base::StringToSizeT(cell->Attr("s"), &style)) return false;
      if (style >= doc->cell_styles.size()) return false;
      auto value = Value(cell->First(S, "v"));
      const auto type = cell->Attr("t");
      auto* rich = cell->First(S, "is");
      if (type == "s" && !value.empty()) {
        size_t id;
        if (!base::StringToSizeT(value, &id) || id >= shared_strings.size()) return false;
        rich = shared_strings[id];
      }
      std::u16string text;
      if (rich) {
        for (auto* leaf : RichLeaves(rich)) text += DecodeSheetString(leaf->Value());
      } else if (type == "b") text = value == "1" || value == "true" ? u"TRUE" : u"FALSE";
      else {
        text = DecodeSheetString(value);
        if (type.empty() || type == "n") {
          if (auto number = ParseSheetNumber(value))
            text = OfficeDocument::FormatNumberCode(*number, doc->CellFormatCode(style), doc->date1904).value_or(text);
        }
      }
      if (text.empty()) continue;
      auto font = fonts.find(style);
      if (font == fonts.end()) font = fonts.emplace(style, doc->SheetCellFont(style)).first;
      const auto& xf = doc->cell_styles[style];
      const double width = OfficeDocument::ColumnWidthForText(text, font->second, digit);
      widths[c] = std::max(widths[c], std::min(255., width));
      const int lines = 1 + std::ranges::count(text, u'\n');
      const double height = xf.stacked_text ? xf.StackedHeight(text, doc->normal_font_points, 0) :
          font->second.GetHeight() * .75 * lines;
      needed = std::max(needed, height);
    }
    if (!SheetFlag(row, "customHeight") && needed > styles.row_geometry.Height(r) &&
        !WriteTrackSize({sheet, SheetAxis::kRow, r}, std::min(409.5, needed), true)) return false;
  }
  for (auto [col, width] : widths)
    if (!WriteTrackSize({sheet, SheetAxis::kColumn, col}, width, true)) return false;
  modified.insert(worksheets[sheet]);
  return true;
}

bool Model::WritePivotValue(size_t sheet, CellAddress address, std::optional<double> value, const std::string& error) {
  const auto& path = worksheets[sheet];
  Node* row = nullptr;
  auto* cell = EnsureCell(package->Part(path), address, row);
  if (!cell || cell->First(S, "f") || cell->First(S, "is")) return false;
  auto* old = cell->First(S, "v");
  if (!error.empty()) {
    if (old && old->Value() == error && cell->Attr("t") == "e") return true;
    if (!old) old = cell->Add("v", cell->First(S, "extLst"));
    old->SetText(error);
    cell->SetAttr("t", "e");
    modified.insert(path);
    return true;
  }
  if (!value && !old) return true;
  if (old && value && ParseSheetNumber(old->Value()) == value &&
      (cell->Attr("t").empty() || cell->Attr("t") == "n")) return true;
  if (value) {
    cell->SetAttr("t", "n");
    if (!old) old = cell->Add("v", cell->First(S, "extLst"));
    old->SetText(base::NumberToString(*value));
  } else {
    cell->Take(old);
    cell->SetAttr("t", "n");
  }
  modified.insert(path);
  return true;
}

bool Model::WriteChartCaches(const DocumentEdits& edits, bool all_sources, std::string_view only_part) {
  if (chart_sources.empty() || (edits.blocks.empty() && edits.lookup_arrays.empty() && !edits.refresh_pivots && !all_sources)) return true;
  using Key = std::pair<size_t, CellAddress>;
  std::set<Key> changed;
  std::vector<std::pair<size_t, CellRange>> large_changes;
  for (const auto& [key, array] : edits.lookup_arrays) {
    const auto& arrays = doc->worksheet_styles[key.first].lookup_arrays;
    auto old = arrays.find(key.second);
    for (size_t i = 0; i < array.values.size(); ++i)
      changed.emplace(key.first, array.AddressAt(key.second, int(i)));
    if (array.sequence) large_changes.emplace_back(key.first, array.Range(key.second));
    if (old != arrays.end() && old->second.CellCount() > int64_t(kMaxDocumentBlocks))
      large_changes.emplace_back(key.first, old->second);
    else if (old != arrays.end()) {
      for (int i = 0; i < old->second.CellCount(); ++i)
        changed.emplace(key.first, old->second.AddressAt(i));
    }
  }
  for (const auto& [index, edit] : edits.blocks) {
    if (edit.sheet_formula && edit.sheet_formula->command.target) {
      const auto sheet = edit.sheet_formula->sheet;
      changed.emplace(sheet, doc->worksheet_styles[sheet].Anchor(*edit.sheet_formula->command.target));
    } else if (edit.new_cell) changed.insert(*edit.new_cell);
    else if (index < doc->blocks.size()) {
      const auto& cell = doc->blocks[index];
      changed.emplace(cell.section, CellAddress{cell.row, cell.column});
    }
  }
  constexpr auto chart_ns = Ns::kChart;
  struct Point { std::optional<std::string> text, number, display; bool format_label = false; };
  std::map<Key, Point> points;
  std::vector<const ChartSource*> sources;
  auto visit_range = [](const SheetCommand::RangeArgument& range, auto visit) {
    auto first = range.cells.first, last = range.cells.last;
    int i = 0;
    for (int row = first.row; row <= last.row; ++row) for (int col = first.column; col <= last.column; ++col)
      visit(Key{range.sheet, {row, col}}, i++);
  };
  for (const auto& [node, source] : chart_sources) {
    if (!only_part.empty() && source.part != only_part) continue;
    if (!all_sources && !modified.contains(worksheets[source.range.sheet])) continue;
    const bool multi = node->Is(chart_ns, "multiLvlStrRef");
    const bool label = multi || node->Is(Ns::kChart2012, "datalabelsRange");
    const auto& range = source.range.cells;
    for (const auto& [sheet, area] : large_changes) {
      if (sheet != source.range.sheet) continue;
      auto overlap = area.Intersection(range);
      if (overlap.IsValid()) visit_range(SheetCommand::RangeArgument{sheet, overlap},
          [&](const Key& key, int) { changed.insert(key); });
    }
    const auto end = changed.upper_bound({source.range.sheet, range.last});
    bool affected = false;
    for (auto it = changed.lower_bound({source.range.sheet, range.first}); it != end; ++it) {
      if (!range.Contains(it->second)) continue;
      points[*it].format_label |= label;
      affected = true;
    }
    if (!affected && !edits.refresh_pivots && !all_sources) continue;
    sources.push_back(&source);
    const auto ns = Namespace(node->uri);
    const std::string_view cache_tag = ns == Ns::kChart2012 ? "dlblRangeCache" : node->Is(chart_ns, "numRef") ? "numCache" : "strCache";
    if (multi || ns == Ns::kChartEx || all_sources || edits.refresh_pivots || !node->First(ns, cache_tag))
      visit_range(source.range, [&](const Key& key, int) { points[key].format_label |= label; });
  }
  // Read final worksheet XML, including newly written formula results and pivot cells.
  for (size_t sheet = 0; sheet < worksheets.size(); ++sheet) {
    auto point = points.lower_bound({sheet, {1, 0}});
    if (point == points.end() || point->first.first != sheet) continue;
    auto* data = First(package->Part(worksheets[sheet]), S, "sheetData");
    if (!data) return false;
    int row_number = 0;
    for (auto* row : data->All(S, "row")) {
      ++row_number;
      auto row_ref = row->Attr("r");
      if (!row_ref.empty() && !base::StringToInt(row_ref, &row_number)) return false;
      point = points.lower_bound({sheet, {row_number, 0}});
      if (point == points.end() || point->first.first != sheet) break;
      if (point->first.second.row != row_number) continue;
      const bool packed = row->children.size() == 1 && row->children.front()->name == "#packed";
      if (!row->UnpackRowChildren()) return false;
      int column = -1;
      for (auto* cell : row->All(S, "c")) {
        ++column;
        auto ref = cell->Attr("r");
        if (!ref.empty()) {
          auto address = CellAddress::Parse(ref);
          if (!address) return false;
          column = address->column;
        }
        auto found = points.find({sheet, {row_number, column}});
        if (found == points.end()) continue;
        auto& output = found->second;
        auto* v = cell->First(S, "v");
        auto value = Value(v);
        auto type = cell->Attr("t");
        Node* rich = cell->First(S, "is");
        if (type == "s" && !value.empty()) {
          size_t index;
          if (!base::StringToSizeT(value, &index) || index >= shared_strings.size()) return false;
          rich = shared_strings[index];
        }
        if (rich) {
          std::u16string text;
          for (auto* leaf : RichLeaves(rich)) text += DecodeSheetString(leaf->Value());
          output.text = EncodeSheetString(text);
        } else if (v) {
          output.text = value;
          if ((type.empty() || type == "n") && ParseSheetNumber(value)) output.number = value;
          else if (type == "e") output.number = value;
          else if (type == "d") {
            if (auto serial = ExcelDateSerial(value, doc->date1904)) output.number = base::NumberToString(*serial);
          }
          if (!output.format_label) continue;
          if (type == "b") output.display = value == "1" || value == "true" ? "TRUE" : "FALSE";
          if (output.number && type != "e") {
            size_t style = doc->worksheet_styles[sheet].At({row_number, column});
            const auto xf = cell->Attr("s");
            if ((xf.empty() || base::StringToSizeT(xf, &style)) && style < doc->cell_styles.size()) {
              if (auto n = ParseSheetNumber(*output.number)) {
                auto formatted = OfficeDocument::FormatNumberCode(*n, doc->CellFormatCode(style), doc->date1904);
                if (formatted) output.display = EncodeSheetString(*formatted);
              }
            }
          }
        }
      }
      if (packed) row->PackRowChildren();
    }
  }
  for (const auto& [key, array] : edits.lookup_arrays) {
    if (!array.sequence) continue;
    const auto area = array.Range(key.second);
    for (auto it = points.lower_bound(key); it != points.end() && it->first.first == key.first &&
         it->first.second <= area.last; ++it) {
      const auto address = it->first.second;
      if (!area.Contains(address)) continue;
      auto value = array.SequenceValue(key.second, address);
      auto& point = it->second;
      point.text = point.number = value.Serialize();
      if (point.format_label && value.Number()) {
        auto style = doc->worksheet_styles[key.first].At(address);
        if (auto display = OfficeDocument::FormatNumberCode(*value.Number(), doc->CellFormatCode(style), doc->date1904))
          point.display = EncodeSheetString(*display);
      }
    }
  }
  for (const auto* source : sources) {
    auto* ref = source->reference.get();
    if (ref->Is(chart_ns, "multiLvlStrRef")) {
      std::map<CellAddress, std::u16string> labels;
      visit_range(source->range, [&](const Key& key, int) {
        const auto& point = points.at(key);
        const auto& text = point.display ? point.display : point.text;
        if (text && !text->empty()) labels.emplace(key.second, DecodeSheetString(*text));
      });
      bool touched = false;
      if (!WriteCategoryLevels(ref, source->range, *doc, labels, touched)) return false;
      if (touched) modified.insert(source->part);
      continue;
    }
    if (Namespace(ref->uri) == Ns::kChartEx) {
      const bool hierarchy = IsHierarchyCategoryDimension(ref);
      const auto& range = source->range.cells;
      const bool vertical = Attr(ref->First(Ns::kChartEx, "f"), "dir") != "row";
      const int depth = hierarchy ? (vertical ? range.Width() : range.Height()) : 1;
      const auto length = range.CellCount() / depth;
      auto levels = ref->All(Ns::kChartEx, "lvl");
      if (hierarchy) while (int(levels.size()) > depth) {
        ref->Take(levels.back());
        levels.pop_back();
      }
      while (int(levels.size()) < depth) levels.push_back(ref->Add("lvl"));
      for (int layer = 0; layer < depth; ++layer) {
        std::erase_if(levels[layer]->children, [](const auto& node) { return node->Is(Ns::kChartEx, "pt"); });
        levels[layer]->SetAttr("ptCount", base::NumberToString(length));
      }
      const bool numeric = ref->Is(Ns::kChartEx, "numDim");
      visit_range(source->range, [&](const Key& key, int i) {
        const auto& point = points.at(key);
        const auto& text = numeric ? point.number : point.text;
        if (!text || (numeric && !ParseSheetNumber(*text))) return;
        const int layer = !hierarchy ? 0 : vertical ? range.last.column - key.second.column : range.last.row - key.second.row;
        const int index = !hierarchy ? i : vertical ? key.second.row - range.first.row : key.second.column - range.first.column;
        auto* pt = levels[layer]->Add("pt");
        pt->SetAttr("idx", base::NumberToString(index));
        if (numeric) {
          pt->SetText(*text);
        } else {
          auto label = DecodeSheetString(*text);
          // ChartEx stores plain XML strings. Some escaped worksheet characters have no XML representation.
          std::ranges::replace_if(label, [](char16_t ch) {
            return (ch < 32 && ch != u'\t' && ch != u'\n' && ch != u'\r') || ch == 0xfffe || ch == 0xffff;
          }, u'\ufffd');
          pt->SetText(base::UTF16ToUTF8(label), true);
        }
      });
      modified.insert(source->part);
      continue;
    }
    const bool numeric = ref->Is(chart_ns, "numRef");
    const auto ns = Namespace(ref->uri);
    std::string_view tag = ns == Ns::kChart2012 ? "dlblRangeCache" : numeric ? "numCache" : "strCache";
    auto* cache = ref->First(ns, tag);
    const bool complete = !cache || edits.refresh_pivots || all_sources;
    if (!cache) cache = ref->Add(tag, ref->First(chart_ns, "extLst"));
    // CT_StrData children use the base chart namespace even under c15:dlblRangeCache.
    auto add_point_element = [&](std::string_view name, Node* before) {
      auto* child = cache->Add(name, before);
      if (ns == Ns::kChart2012) {
        auto* owner = ref->parent.get();
        while (owner && Namespace(owner->uri) != chart_ns) owner = owner->parent.get();
        if (owner) {
          child->name = "c:" + std::string(name);
          child->uri = owner->uri;
          child->SetAttr("xmlns:c", owner->uri);
        }
      }
      return child;
    };
    auto* count = cache->First(chart_ns, "ptCount");
    bool touched = false;
    const auto& range = source->range.cells;
    const auto length = base::NumberToString(1 + range.last.row - range.first.row + range.last.column - range.first.column);
    std::map<int, Node*> entries;
    for (auto* pt : cache->All(chart_ns, "pt")) {
      int index;
      if (base::StringToInt(pt->Attr("idx"), &index)) entries.emplace(index, pt);
    }
    auto* ext = cache->First(chart_ns, "extLst");
    if (!count) count = add_point_element("ptCount", entries.empty() ? ext : entries.begin()->second);
    if (count->Attr("val") != length) { count->SetAttr("val", length); touched = true; }
    visit_range(source->range, [&](const Key& key, int i) {
      if (!complete && !changed.contains(key)) return;
      const auto& point = points.at(key);
      const auto& value = numeric ? point.number : ns == Ns::kChart2012 && point.display ? point.display : point.text;
      auto it = entries.lower_bound(i);
      auto* pt = it != entries.end() && it->first == i ? it->second : nullptr;
      if (!value) {
        if (pt) { entries.erase(it); cache->Take(pt); touched = true; }
        return;
      }
      if (!pt) {
        pt = add_point_element("pt", it == entries.end() ? ext : it->second);
        pt->SetAttr("idx", base::NumberToString(i));
        entries.emplace_hint(it, i, pt);
      }
      auto* leaf = pt->First(chart_ns, "v");
      if (leaf && leaf->Value() == *value) return;
      if (!leaf) leaf = pt->Add("v");
      leaf->SetText(*value);
      touched = true;
    });
    if (touched) modified.insert(source->part);
  }
  return true;
}

bool Model::FinishWorkbook(bool completed, bool sparse_cache) {
  completed &= !sparse_cache;
  if (!UpdateCalculationChain()) return false;
  if (doc->manual_calculation && !completed && !sparse_cache) return true;
  Node* root = package->Part(package->main);
  Node* calc = root->First(S, "calcPr");
  if (!calc) {
    constexpr std::string_view later[] = {"oleSize", "customWorkbookViews", "pivotCaches",
        "smartTagPr", "smartTagTypes", "webPublishing", "fileRecoveryPr", "webPublishObjects", "extLst"};
    Node* before = nullptr;
    for (const auto& node : root->children)
      if (Namespace(node->uri) == S && std::ranges::contains(later, node->Local())) { before = node.get(); break; }
    calc = root->Add("calcPr", before);
  }
  // Keep other applications' last calculated values, including external links.
  calc->SetAttr("calcCompleted", completed ? "1" : "0");
  calc->SetAttr("fullCalcOnLoad", completed ? "0" : "1");
  if (completed) for (size_t i = 0; i < worksheets.size(); ++i) {
    if (!doc->worksheet_styles[i].recalc_on_load) continue;
    auto* sheet = package->Part(worksheets[i]);
    auto* props = First(sheet, S, "sheetCalcPr");
    if (!props) return false;
    props->SetAttr("fullCalcOnLoad", "0");
    modified.insert(worksheets[i]);
  }
  modified.insert(package->main);
  return true;
}
}  // namespace croffice::ooxml
