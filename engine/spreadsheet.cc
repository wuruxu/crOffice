#include "crOffice/engine/model.h"

#include <algorithm>
#include <array>
#include <cmath>
#include "base/strings/stringprintf.h"

#include "ui/gfx/color_utils.h"

#include "base/i18n/case_conversion.h"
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
      else block.sheet_value = SheetValue::kFormula;
    }
  }
}

bool SheetFlag(Node* node, std::string_view name, bool fallback = false) {
  const auto value = Attr(node, name);
  return value.empty() ? fallback : value == "1" || value == "true";
}

std::vector<WorksheetStyles::SortKey> ReadSortKeys(Node* state) {
  std::vector<WorksheetStyles::SortKey> result;
  if (!state) return result;
  const bool by_row = SheetFlag(state, "columnSort");
  int priority = 0;
  for (auto* key : state->All(S, "sortCondition")) {
    ++priority;
    auto range = CellRange::Parse(key->Attr("ref"));
    if (range) result.push_back({by_row ? range->first.row : range->first.column, priority, SheetFlag(key, "descending")});
  }
  return result;
}

void ReadFilterVisibility(OfficeDocument& doc, size_t sheet, Node* filter, const std::string& part, base::span<const int> hidden_rows) {
  if (!filter) return;
  auto range = CellRange::Parse(filter->Attr("ref"));
  if (!range) return;
  auto& saved = doc.worksheet_styles[sheet].filters.emplace_back(WorksheetStyles::Filter{*range, part});
  auto* state = First(filter, S, "sortState");
  if (!state && filter->parent) state = filter->parent->First(S, "sortState");
  if (!SheetFlag(state, "columnSort")) saved.sort_keys = ReadSortKeys(state);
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
      static constexpr std::pair<std::string_view, std::u16string_view> operators[] = {
          {"", u"="}, {"equal", u"="}, {"notEqual", u"<>"}, {"greaterThan", u">"},
          {"greaterThanOrEqual", u">="}, {"lessThan", u"<"}, {"lessThanOrEqual", u"<="}};
      auto terms = custom->All(S, "customFilter");
      for (auto* item : terms) {
        auto op = std::ranges::find(operators, item->Attr("operator"), [](const auto& entry) { return entry.first; });
        if (op == std::end(operators)) break;
        rule.comparisons.push_back(std::u16string(op->second) + DecodeSheetString(item->Attr("val")));
      }
      if (!terms.empty() && rule.comparisons.size() == terms.size()) rule.kind = AutoFilterColumn::kCustom;
    } else if (auto* dynamic = column->First(S, "dynamicFilter")) {
      const auto type = dynamic->Attr("type");
      auto bound = [&](const char* numeric, const char* iso) {
        auto value = ParseSheetNumber(dynamic->Attr(numeric));
        return value ? value : ExcelDateSerial(dynamic->Attr(iso), doc.date1904);
      };
      if (type.starts_with("M") || type.starts_with("Q")) {
        const bool quarter = type.front() == 'Q';
        int index;
        if (base::StringToInt(std::string_view(type).substr(1), &index) &&
            index >= 1 && index <= (quarter ? 4 : 12) && type.substr(1) == base::NumberToString(index)) {
          rule.kind = AutoFilterColumn::kCalendarMonths;
          rule.calendar_months = quarter ? 7u << (3 * (index - 1)) : 1u << (index - 1);
        }
      } else if (auto low = bound("val", "valIso")) {
        rule.threshold = *low;
        if (type == "aboveAverage") rule.kind = AutoFilterColumn::kAboveAverage;
        else if (type == "belowAverage") rule.kind = AutoFilterColumn::kBelowAverage;
        else {
          constexpr std::array<std::string_view, 16> intervals{"today", "yesterday", "tomorrow",
              "thisWeek", "lastWeek", "nextWeek", "thisMonth", "lastMonth", "nextMonth", "thisQuarter",
              "lastQuarter", "nextQuarter", "thisYear", "lastYear", "nextYear", "yearToDate"};
          auto high = bound("maxVal", "maxValIso");
          if (high && *high > *low && std::ranges::contains(intervals, type)) {
            rule.kind = AutoFilterColumn::kDynamicInterval;
            rule.upper_bound = *high;
          }
        }
      }
    } else if (auto* top = column->First(S, "top10")) {
      auto cutoff = top->Attr("filterVal");
      if (ParseSheetNumber(cutoff)) {
        rule.kind = AutoFilterColumn::kCustom;
        rule.comparisons.push_back((SheetFlag(top, "top", true) ? u">=" : u"<=") + base::UTF8ToUTF16(cutoff));
      }
    } else if (std::ranges::none_of(column->children, [](const auto& item) {
                 return !item->name.empty() && item->name.front() != '#' && !item->Is(S, "extLst");
               })) continue;
    doc.ClassifyFilterRows(sheet, *range, hidden_rows, rule, doc.worksheet_styles[sheet].filters.size() - 1);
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

void ReadSheetNotes(Package& package, const std::string& path, Node* worksheet, WorksheetStyles& styles) {
  Relationships links;
  if (!package.ReadLinks(path, links)) return;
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
    for (const auto& child : rich->children) {
      auto* t = child->Is(S, "r") ? child->First(S, "t") : child->Is(S, "t") ? child.get() : nullptr;
      if (t) note.text += DecodeSheetString(t->Value());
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
      }
    }
  }
}

struct SheetColors {
  raw_ptr<Node> scheme = nullptr;
  std::vector<Node*> palette;
  explicit SheetColors(Model& model) {
    auto* link = Related(model.links, "styles");
    auto* styles = link ? model.package->Part(link->target) : nullptr;
    if (auto* theme = Related(model.links, "theme"))
      scheme = First(First(model.package->Part(theme->target), A, "themeElements"), A, "clrScheme");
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
  std::optional<uint32_t> operator()(Node* n) const {
    if (!n) return {};
    const double tint = ParseSheetNumber(n->Attr("tint")).value_or(0);
    size_t index;
    if (base::StringToSizeT(n->Attr("theme"), &index)) return Theme(index, tint);
    auto value = n->Attr("rgb");
    if (base::StringToSizeT(n->Attr("indexed"), &index)) {
      constexpr std::array defaults{
          "000000", "FFFFFF", "FF0000", "00FF00", "0000FF", "FFFF00", "FF00FF", "00FFFF",
          "000000", "FFFFFF", "FF0000", "00FF00", "0000FF", "FFFF00", "FF00FF", "00FFFF",
          "800000", "008000", "000080", "808000", "800080", "008080", "C0C0C0", "808080",
          "9999FF", "993366", "FFFFCC", "CCFFFF", "660066", "FF8080", "0066CC", "CCCCFF",
          "000080", "FF00FF", "FFFF00", "00FFFF", "800080", "800000", "008080", "0000FF",
          "00CCFF", "CCFFFF", "CCFFCC", "FFFF99", "99CCFF", "FF99CC", "CC99FF", "FFCC99",
          "3366FF", "33CCCC", "99CC00", "FFCC00", "FF9900", "FF6600", "666699", "969696",
          "003366", "339966", "003300", "333300", "993300", "993366", "333399", "333333"};
      if (index < palette.size()) value = palette[index]->Attr("rgb");
      else if (palette.empty() && index < defaults.size()) value = defaults[index];
      else return {};
    }
    return Tinted(value, tint);
  }
};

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
                       name.starts_with("medium") ? 12 : name == "hair" ? 3 : 6;
  auto lower = base::ToLowerASCII(name);
  edge.kind = name == "double" ? CellBorder::kDouble : name == "dotted" ? CellBorder::kDotted :
              lower.ends_with("dashdotdot") ? CellBorder::kDotDotDash :
              lower.ends_with("dashdot") ? CellBorder::kDotDash :
              lower.ends_with("dashed") ? CellBorder::kDashed : CellBorder::kSingle;
  return edge;
}

void ReadTableAppearance(Model& model, Node* table, WorksheetStyles& styles, const SheetColors& colors) {
  auto range = CellRange::Parse(Attr(table, "ref"));
  auto* info = First(table, S, "tableStyleInfo");
  if (!range) return;
  auto* link = Related(model.links, "styles");
  auto* style_sheet = link ? model.package->Part(link->target) : nullptr;
  auto* definitions = First(style_sheet, S, "tableStyles");
  auto name = Attr(info, "name");
  auto& parsed = styles.tables.emplace_back(SheetTableStyle{*range, table->Attr("headerRowCount") != "0",
      table->Attr("totalsRowCount") == "1", SheetFlag(info, "showRowStripes"), SheetFlag(info, "showColumnStripes"),
      SheetFlag(info, "showFirstColumn"), SheetFlag(info, "showLastColumn")});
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
    for (const auto& [attr, region] : {std::pair{"dataDxfId", SheetTableStyle::kDataRegion},
             std::pair{"headerRowDxfId", SheetTableStyle::kHeaderRegion},
             std::pair{"totalsRowDxfId", SheetTableStyle::kTotalRegion}}) {
      SheetTableStyle::Element element;
      if (read_dxf(node->Attr(attr), element))
        parsed.overrides.emplace(std::pair{col, region}, std::move(element));
    }
  };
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
  if (!style && !BuiltinTableStyle(name, parsed, colors)) {
    const auto fallback = Attr(definitions, "defaultTableStyle");
    style = custom_style(fallback);
    if (!style) BuiltinTableStyle(fallback, parsed, colors);
  }
  if (style) {
    constexpr std::array<std::string_view, SheetTableStyle::kAreaCount> areas{
        "wholeTable", "firstColumnStripe", "secondColumnStripe", "firstRowStripe", "secondRowStripe", "lastColumn",
        "firstColumn", "headerRow", "totalRow", "firstHeaderCell", "lastHeaderCell", "firstTotalCell", "lastTotalCell"};
    for (auto* element : style->All(S, "tableStyleElement")) {
      auto it = std::ranges::find(areas, element->Attr("type"));
      if (it == areas.end()) continue;
      auto& target = parsed.elements[it - areas.begin()];
      if (!read_dxf(element->Attr("dxfId"), target)) continue;
      target.size = Units(element->Attr("size"), 1, 1, 1, 1048576);
    }
  }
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
    auto appearance = [&](Node* font, Node* fill, bool differential) {
      DifferentialStyle result;
      result.foreground = rgb(First(font, S, "color"));
      if (auto* b = First(font, S, "b")) result.bold = SheetFlag(b, "val", true);
      if (auto* i = First(font, S, "i")) result.italic = SheetFlag(i, "val", true);
      auto* pattern = First(fill, S, "patternFill");
      if (Attr(pattern, "patternType") == "solid" || (differential && Attr(pattern, "patternType").empty())) {
        result.fill = rgb(First(pattern, S, "fgColor"));
        if (!result.fill) result.fill = rgb(First(pattern, S, "bgColor"));
      }
      return result;
    };
    if (auto* dxfs = styles->First(S, "dxfs"))
      for (auto* item : dxfs->All(S, "dxf")) {
        auto style = appearance(item->First(S, "font"), item->First(S, "fill"), true);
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
          if (auto* u = font->First(S, "u")) style.underline = u->Attr("val") != "none";
          if (auto* strike = font->First(S, "strike")) style.strike = SheetFlag(strike, "val", true);
        }
        if (auto* align = item->First(S, "alignment")) {
          style.horizontal = align->Attr("horizontal");
          style.vertical = align->Attr("vertical");
          if (!align->Attr("wrapText").empty()) style.wrap = SheetFlag(align, "wrapText");
        }
        doc.differential_styles.push_back(std::move(style));
      }
    auto* font_list = styles->First(S, "fonts");
    auto* border_list = styles->First(S, "borders");
    auto borders = border_list ? border_list->All(S, "border") : std::vector<Node*>();
    auto* fill_list = styles->First(S, "fills");
    auto fonts = font_list ? font_list->All(S, "font") : std::vector<Node*>();
    auto fills = fill_list ? fill_list->All(S, "fill") : std::vector<Node*>();
    if (auto* cells = styles->First(S, "cellXfs")) {
      for (Node* xf : cells->All(S, "xf")) {
        size_t id = 0;
        Node* parent = nullptr;
        if (!xf->Attr("xfId").empty() && base::StringToSizeT(xf->Attr("xfId"), &id) && id < parents.size())
          parent = parents[id];
        auto* protection = xf->First(S, "protection");
        auto format = xf->Attr("numFmtId");
        if (!SheetFlag(xf, "applyProtection", protection != nullptr))
          protection = SheetFlag(parent, "applyProtection", true) ? First(parent, S, "protection") : nullptr;
        if (!SheetFlag(xf, "applyNumberFormat", !format.empty()))
          format = SheetFlag(parent, "applyNumberFormat", true) ? Attr(parent, "numFmtId") : "";
        auto& style = doc.cell_styles.emplace_back();
        auto* alignment = xf->First(S, "alignment");
        if (!SheetFlag(xf, "applyAlignment", alignment && !parent))
          alignment = SheetFlag(parent, "applyAlignment", true) ? First(parent, S, "alignment") : nullptr;
        style.horizontal = Attr(alignment, "horizontal");
        style.vertical = Attr(alignment, "vertical");
        style.wrap_text = SheetFlag(alignment, "wrapText");
        style.explicit_wrap = !Attr(alignment, "wrapText").empty();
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
        style.appearance = appearance(font, part(fills, "fillId", "applyFill"), false);
        const bool direct_font = font && (normal_font_id >= fonts.size() || font != fonts[normal_font_id]);
        style.explicit_family = direct_font && font->First(S, "name");
        style.explicit_size = direct_font && font->First(S, "sz");
        style.explicit_underline = direct_font && font->First(S, "u");
        style.explicit_strike = direct_font && font->First(S, "strike");
        style.explicit_font_color = direct_font && style.appearance.foreground.has_value();
        style.font_name = Attr(First(font, S, "name"), "val");
        if (auto pt = ParseSheetNumber(Attr(First(font, S, "sz"), "val"))) {
          style.font_points = std::clamp(*pt, 1., 409.);
          style.font_size = static_cast<int>(style.font_points * 4 / 3 + .5);
        }
        if (auto* u = First(font, S, "u")) style.underline = u->Attr("val") != "none";
        if (auto* strike = First(font, S, "strike")) style.strike = SheetFlag(strike, "val", true);
        style.locked = SheetFlag(protection, "locked", true);
        style.hidden = SheetFlag(protection, "hidden");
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
  auto child = [root](Node* parent, std::string_view key) -> Node* {
    if (parent) for (auto& item : parent->children)
      if (item->uri == root->uri && item->Local() == key) return item.get();
    return nullptr;
  };
  auto marker = [&](Node* node, SheetDrawing::Marker& out) {
    int c, r;
    if (!base::StringToInt(Value(child(node, "col")), &c) || c < 0 || c > 16383 ||
        !base::StringToInt(Value(child(node, "row")), &r) || r < 0 || r > 1048575) return false;
    out = {{r + 1, c}, {Units(Value(child(node, "colOff")), 9525, 0, -32768, 32768),
                         Units(Value(child(node, "rowOff")), 9525, 0, -32768, 32768)}};
    return true;
  };
  auto paint = [&](Node* container) -> std::optional<uint32_t> {
    if (!container) return {};
    Node* source = First(container, A, "schemeClr");
    std::optional<uint32_t> rgb;
    if (source) {
      constexpr std::array names{"lt1", "dk1", "lt2", "dk2", "accent1", "accent2", "accent3", "accent4",
                                 "accent5", "accent6", "hlink", "folHlink"};
      auto slot = source->Attr("val");
      if (slot == "tx1") slot = "dk1";
      if (slot == "tx2") slot = "dk2";
      if (slot == "bg1") slot = "lt1";
      if (slot == "bg2") slot = "lt2";
      auto it = std::ranges::find(names, slot);
      if (it != names.end()) rgb = colors.Theme(it - names.begin());
    } else {
      source = First(container, A, "srgbClr");
      if (source) rgb = SheetColors::Tinted(source->Attr("val"), 0);
      else if ((source = First(container, A, "sysClr"))) rgb = SheetColors::Tinted(source->Attr("lastClr"), 0);
    }
    return rgb ? std::optional(ApplyDrawingColorTransforms(source, SK_ColorBLACK | *rgb)) : std::nullopt;
  };
  for (auto& entry : root->children) {
    Node* anchor = entry.get();
    if (anchor->uri != root->uri) continue;
    SheetDrawing d;
    auto kind = anchor->Local();
    if (kind != "oneCellAnchor" && kind != "twoCellAnchor" && kind != "absoluteAnchor") continue;
    d.two_cell = kind == "twoCellAnchor";
    d.fixed_origin = kind == "absoluteAnchor" || anchor->Attr("editAs") == "absolute";
    d.fixed_size = kind != "twoCellAnchor" || d.fixed_origin || anchor->Attr("editAs") == "oneCell";
    if (kind != "absoluteAnchor" && !marker(child(anchor, "from"), d.from)) continue;
    if (kind == "twoCellAnchor" && !marker(child(anchor, "to"), d.to)) continue;
    auto* pic = child(anchor, "pic");
    auto* shape = pic ? pic : child(anchor, "sp");
    auto* frame = child(anchor, "graphicFrame");
    if (!shape) shape = frame;
    if (!shape) continue;
    auto* props = child(shape, "spPr");
    auto* xfrm = frame ? child(frame, "xfrm") : First(props, A, "xfrm");
    auto* ext = child(anchor, "ext");
    if (!ext) ext = First(xfrm, A, "ext");
    d.extent = {Units(Attr(ext, "cx"), 9525, 0, 0, 1000000), Units(Attr(ext, "cy"), 9525, 0, 0, 1000000)};
    auto* pos = kind == "absoluteAnchor" ? child(anchor, "pos") : First(xfrm, A, "off");
    d.absolute = {Units(Attr(pos, "x"), 9525, 0, 0, INT_MAX / 2), Units(Attr(pos, "y"), 9525, 0, 0, INT_MAX / 2)};
    auto* nv = child(child(shape, pic ? "nvPicPr" : frame ? "nvGraphicFramePr" : "nvSpPr"), "cNvPr");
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
      d.picture.chart = ReadChart(model, assets, First(data, Ns::kChart, "chart"), [&](Node* fill, size_t accent) {
        if (fill) return paint(fill);
        auto color = colors.Theme(4 + accent);
        return color ? std::optional(SK_ColorBLACK | *color) : std::nullopt;
      }, section);
      if (!d.picture.chart) continue;
    } else if (pic) {
      auto* fill = child(pic, "blipFill");
      auto image = assets.find(Attr(First(fill, A, "blip"), "embed", Ns::kOfficeRel));
      if (image == assets.end() || !image->second.Is("image")) continue;
      auto type = model.package->Type(image->second.target);
      if (type != "image/png" && type != "image/jpeg" && type != "image/gif") continue;
      d.picture.part = image->second.target;
      d.picture.source = PictureSource(fill);
    } else {
      auto preset = Attr(First(props, A, "prstGeom"), "prst");
      if (preset != "rect" && preset != "roundRect") continue;
      d.rounded = preset == "roundRect";
      auto* style = child(shape, "style");
      auto color = [&](Node* pr, const char* ref) {
        auto* direct = First(pr, A, "solidFill");
        auto* theme = First(style, A, ref);
        return paint(direct ? direct : !First(pr, A, "noFill") && Attr(theme, "idx") != "0" ? theme : nullptr);
      };
      d.fill = color(props, "fillRef");
      auto* bevel = First(First(props, A, "sp3d"), A, "bevelT");
      if (Attr(bevel, "prst") == "coolSlant")
        d.bevel = {Units(Attr(bevel, "w"), 9525, 8, 0, 4096), Units(Attr(bevel, "h"), 9525, 8, 0, 4096)};
      auto* line = First(props, A, "ln");
      d.stroke = color(line, "lnRef");
      d.stroke_width = Units(Attr(line, "w"), 9525, 1, 1, 512);
      auto* body = child(shape, "txBody");
      auto* bp = First(body, A, "bodyPr");
      auto inset = [&](const char* key, int fallback) { return Units(Attr(bp, key), 9525, fallback, 0, 32768); };
      d.insets = gfx::Insets::TLBR(inset("tIns", 5), inset("lIns", 10), inset("bIns", 5), inset("rIns", 10));
      d.vertical = Attr(bp, "anchor");
      d.wrap_text = Attr(bp, "wrap") != "none";
      d.overflow_text = Attr(bp, "vertOverflow") != "clip" && Attr(bp, "vertOverflow") != "ellipsis";
      if (body) for (auto* para : body->All(A, "p")) {
        if (!d.runs.empty()) d.runs.emplace_back().text = u"\n";
        d.alignment = Attr(First(para, A, "pPr"), "algn");
        for (const auto& item : para->children) {
          if (item->Is(A, "br")) { d.runs.emplace_back().text = u"\n"; continue; }
          if (!item->Is(A, "r")) continue;
          auto& run = d.runs.emplace_back();
          run.text = base::UTF8ToUTF16(Value(First(item.get(), A, "t")));
          auto* rp = First(item.get(), A, "rPr");
          run.family = Attr(First(rp, A, "latin"), "typeface");
          run.size = Units(Attr(rp, "sz"), 75, 15, 1, 512);
          run.bold = SheetFlag(rp, "b");
          run.italic = SheetFlag(rp, "i");
          run.sheet_underline = !Attr(rp, "u").empty() && Attr(rp, "u") != "none";
          run.rgb = paint(First(rp, A, "solidFill"));
        }
      }
    }
    styles.drawings.push_back(std::move(d));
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

void ReadPrintPage(Node* worksheet, WorksheetStyles::PrintPage& page) {
  auto* setup = worksheet->First(S, "pageSetup");
  auto* options = worksheet->First(S, "printOptions");
  page.gridlines = SheetFlag(options, "gridLines") && SheetFlag(options, "gridLinesSet", true);
  page.fit = SheetFlag(First(worksheet->First(S, "sheetPr"), S, "pageSetUpPr"), "fitToPage");
  page.fit_width = Units(Attr(setup, "fitToWidth"), 1, 1, 0, 65535);
  page.fit_height = Units(Attr(setup, "fitToHeight"), 1, 1, 0, 65535);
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
  // Paper dimensions in 96-DPI document units.
  switch (paper) {
    case 3: case 17: page.paper = {1056, 1632}; break;
    case 4: page.paper = {1632, 1056}; break;
    case 5: page.paper = {816, 1344}; break;
    case 6: page.paper = {528, 816}; break;
    case 7: page.paper = {696, 1008}; break;
    case 8: page.paper = {1123, 1587}; break;
    case 9: case 10: page.paper = {794, 1123}; break;
    case 11: page.paper = {559, 794}; break;
    case 12: page.paper = {971, 1376}; break;
    case 13: page.paper = {688, 971}; break;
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
      if (auto* h = hf->First(S, prefix + "Header")) pair.header = DecodeSheetString(h->Value());
      if (auto* f = hf->First(S, prefix + "Footer")) pair.footer = DecodeSheetString(f->Value());
    }
  }
  page.scale = Units(Attr(setup, "scale"), 1, 100, 10, 400);
}

std::optional<CellValidation::ListSource> ReferenceRange(std::string_view ref, size_t sheet) {
  auto colon = ref.find(':');
  auto first = CellBoundReference::Parse(ref.substr(0, colon));
  auto last = colon == ref.npos ? first : CellBoundReference::Parse(ref.substr(colon + 1));
  if (!first || !last) return {};
  return CellValidation::ListSource{sheet, *first, *last};
}

std::optional<SheetCommand::RangeArgument> FixedRange(std::string_view ref, size_t sheet) {
  auto source = ReferenceRange(ref, sheet);
  if (!source || !source->first.fixed_row || !source->first.fixed_column ||
      !source->last.fixed_row || !source->last.fixed_column) return {};
  auto range = source->Resolve({}, {});
  return range ? std::optional(SheetCommand::RangeArgument{sheet, *range}) : std::nullopt;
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
  auto formula = Value(item->First(S, "formula1"));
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
    std::string_view ref = formula;
    size_t source = sheet;
    auto named = doc.TableRange(ref);
    if (!named) {
      if (!ResolveSheetQualifier(ref, doc, source)) return false;
      rule.list_source = ReferenceRange(ref, source);
      if (!rule.list_source) named = doc.DefinedRange(source, ref);
    }
    if (named)
      rule.list_source = CellValidation::ListSource{named->sheet, {named->cells.first, true, true},
                                                   {named->cells.last, true, true}};
    if (!rule.list_source) return false;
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
      auto other = bound(Value(item->First(S, "formula2")), rule.second_ref, rule.upper_expression);
      if (!other) return false;
      rule.second = *other;
    }
  } else return false;
  return true;
}

void ReadValidations(Node* worksheet, WorksheetStyles& styles, const OfficeDocument& doc, size_t sheet) {
  auto* rules = worksheet->First(S, "dataValidations");
  if (!rules) return;
  for (auto* item : rules->All(S, "dataValidation")) {
    CellValidation rule;
    rule.show_error = SheetFlag(item, "showErrorMessage");
    if (SheetFlag(item, "showInputMessage")) {
      rule.prompt = DecodeSheetString(item->Attr("promptTitle"));
      auto body = DecodeSheetString(item->Attr("prompt"));
      if (!rule.prompt.empty() && !body.empty()) rule.prompt += u"\n";
      rule.prompt += body;
    }
    auto refs = item->Attr("sqref");
    std::erase(refs, '$');
    for (auto ref : base::SplitStringPiece(refs, base::kWhitespaceASCII, base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY))
      if (auto range = CellRange::Parse(ref)) rule.ranges.push_back(*range);
    if (rule.ranges.empty()) continue;
    if (!ReadValidationCriteria(item, doc, sheet, rule)) {
      if (rule.prompt.empty()) continue;
      rule.type = CellValidation::Type::kAny;
      rule.show_error = false;
    }
    rule.show_list = rule.type == CellValidation::Type::kList && !SheetFlag(item, "showDropDown");
    if (!rule.show_error && !rule.show_list && rule.prompt.empty()) continue;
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
  const size_t style_count = doc.differential_styles.size();
  for (auto* group : worksheet->All(S, "conditionalFormatting")) {
    auto refs = group->Attr("sqref");
    std::erase(refs, '$');
    std::vector<CellRange> ranges;
    for (auto ref : base::SplitStringPiece(refs, base::kWhitespaceASCII, base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY))
      if (auto range = CellRange::Parse(ref)) ranges.push_back(*range);
    if (ranges.empty()) continue;
    const auto origin = ranges.front().first;
    size_t group_index = styles.conditional_ranges.size();
    styles.conditional_ranges.push_back(std::move(ranges));
    for (auto* rule : group->All(S, "cfRule")) {
      ConditionalCellRule condition{};
      if (!base::StringToInt(rule->Attr("priority"), &condition.priority) || condition.priority < 1) continue;
      size_t id;
      if (base::StringToSizeT(rule->Attr("dxfId"), &id) && id < style_count) condition.style = id;
      auto formulas = rule->All(S, "formula");
      auto formula = [&](size_t i, std::string& out) {
        if (i >= formulas.size()) return false;
        auto raw = formulas[i]->Value();
        auto expr = base::TrimWhitespaceASCII(std::string_view(raw), base::TRIM_ALL);
        if (expr.starts_with('=')) expr.remove_prefix(1);
        if (!ParseCellArithmetic(expr, doc, sheet, true, origin)) return false;
        out = expr;
        return true;
      };
      const auto type = rule->Attr("type");
      if (type == "expression" || type == "timePeriod") {
        if (!formula(0, condition.expression)) continue;
      } else if (type == "cellIs") {
        condition.comparison = rule->Attr("operator");
        if (!formula(0, condition.first)) continue;
        if ((condition.comparison == "between" || condition.comparison == "notBetween") &&
            !formula(1, condition.second)) continue;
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
        auto* scale = rule->First(S, type);
        if (!scale) continue;
        auto limits = scale->All(S, "cfvo"), colors = scale->All(S, "color");
        if (type == "iconSet") {
          auto name = scale->Attr("iconSet");
          if (name == "3Arrows") condition.icons = CellIcon::kArrows;
          else if (name == "5Quarters") condition.icons = CellIcon::kQuarters;
          else if (name == "3Symbols2") condition.icons = CellIcon::kSymbols;
          else if (name.empty() || name == "3TrafficLights1") condition.icons = CellIcon::kLights;
          else continue;
          if (limits.size() != (*condition.icons == CellIcon::kQuarters ? 5u : 3u)) continue;
          condition.show_value = SheetFlag(scale, "showValue", true);
          condition.reverse_icons = SheetFlag(scale, "reverse");
        } else if (condition.data_bar) {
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
          if (kind == "min") stop.type = Stop::kMin;
          else if (kind == "max") stop.type = Stop::kMax;
          else if (kind == "formula") {
            const auto raw = limits[i]->Attr("val");
            auto expression = base::TrimWhitespaceASCII(std::string_view(raw), base::TRIM_ALL);
            if (expression.starts_with('=')) expression.remove_prefix(1);
            stop.formula = ParseCellArithmetic(expression, doc, sheet, true, origin);
            if (!stop.formula) break;
            stop.type = Stop::kFormula;
          }
          else {
            auto n = ParseSheetNumber(limits[i]->Attr("val"));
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
      condition.stop = SheetFlag(rule, "stopIfTrue");
      condition.range_group = group_index;
      styles.conditions.push_back(std::move(condition));
    }
  }
  std::stable_sort(styles.conditions.begin(), styles.conditions.end(),
      [](const auto& a, const auto& b) { return a.priority < b.priority; });
}

void ClearSharedStringCounts(Node* table) {
  std::erase_if(table->attrs, [](const Attribute& a) {
    return a.uri.empty() && (a.name == "count" || a.name == "uniqueCount");
  });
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

Node* EnsureCell(Node* sheet, CellAddress dest, Node*& row) {
  row = EnsureRow(sheet, dest.row);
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
}  // namespace

bool Model::Workbook(Node* root) {
  doc->workbook_structure_locked = package->signed_package || SheetFlag(root->First(S, "workbookProtection"), "lockStructure");
  const SheetColors rgb(*this);
  if (!ReadCellStyles(*this, rgb)) return false;
  auto* calc = root->First(S, "calcPr");
  doc->full_precision = SheetFlag(calc, "fullPrecision", true);
  doc->manual_calculation = Attr(calc, "calcMode") == "manual";
  doc->calculate_on_save = SheetFlag(calc, "calcOnSave", true);
  doc->calculation_complete = SheetFlag(calc, "calcCompleted", true) &&
      !SheetFlag(calc, "fullCalcOnLoad") && !SheetFlag(calc, "forceFullCalc");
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
  doc->date1904 = SheetFlag(root->First(S, "workbookPr"), "date1904");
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
  auto* view = First(root->First(S, "bookViews"), S, "workbookView");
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
    if (link == links.end() || (!link->second.Is("worksheet") && !link->second.Is("chartsheet"))) {
      doc->other_tab_names.insert(base::i18n::FoldCase(DecodeSheetString(sheet->Attr("name"))));
      continue;
    }
    sheet_for_tab[tab] = worksheet_index;
    const size_t index = worksheet_index++;
    const auto tab_name = base::i18n::FoldCase(DecodeSheetString(sheet->Attr("name")));
    if (link->second.Is("chartsheet")) doc->other_tab_names.insert(tab_name);
    else doc->sheet_by_name.emplace(tab_name, index);
    if (preview) {
      const auto state = sheet->Attr("state");
      if (use_saved_tab && state != "hidden" && state != "veryHidden" &&
          (!preview->section || tab == active_tab)) preview->section = index;
      continue;
    }
    if (link->second.Is("chartsheet")) continue;
    // Formulas on an earlier sheet may refer to a table on a later sheet.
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
        for (auto* column : columns->All(S, "tableColumn")) {
          if (auto* f = column->First(S, "calculatedColumnFormula")) {
            auto expression = f->Value();
            if (!expression.empty())
              definition.calculated_columns.emplace(col, SheetTable::Formula{std::move(expression), SheetFlag(f, "array")});
          }
          definition.columns.emplace(base::i18n::FoldCase(DecodeSheetString(column->Attr("name"))), col++);
        }
        if (col == range->last.column + 1 && static_cast<int>(definition.columns.size()) == col - range->first.column)
          doc->sheet_tables.emplace(std::move(name), std::move(definition));
      }
    }
  }
  std::map<size_t, std::vector<CellRange>> print_areas;
  std::map<size_t, WorksheetStyles::PrintPage::Titles> print_titles;
  if (auto* definitions = root->First(S, "definedNames")) {
    for (auto* name : definitions->All(S, "definedName")) {
      size_t scope = SIZE_MAX;
      const auto local = name->Attr("localSheetId");
      if (!local.empty()) {
        size_t tab;
        if (!base::StringToSizeT(local, &tab) || tab >= tabs.size() || sheet_for_tab[tab] == SIZE_MAX) continue;
        scope = sheet_for_tab[tab];
      }
      auto key = std::pair{scope, base::i18n::FoldCase(DecodeSheetString(name->Attr("name")))};
      const auto value = name->Value();
      if (scope != SIZE_MAX && key.second == u"_xlnm.print_titles")
        print_titles[scope] = ReadPrintTitles(value, scope, *doc);
      if (scope != SIZE_MAX && key.second == u"_xlnm.print_area")
        print_areas[scope] = ReadPrintAreas(value, scope, *doc);
      std::string_view ref = value;
      size_t source = scope;
      auto range = doc->TableRange(ref);
      if (!range && ResolveSheetQualifier(ref, *doc, source)) range = FixedRange(ref, source);
      doc->defined_ranges.try_emplace(key, range);
    }
  }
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
    if (sheet->Attr("state") != "hidden" && sheet->Attr("state") != "veryHidden") {
      if (has_first_tab && !doc->opening_tab_slot && tab - 1 >= first_tab)
        doc->opening_tab_slot = doc->visible_sheets.size();
      doc->visible_sheets.push_back(section);
      if (active || !doc->opening_sheet) doc->opening_sheet = section;
    }
    auto& styles = doc->worksheet_styles.emplace_back();
    styles.chart_sheet = chart_sheet;
    if (!preview && !chart_sheet && !ReadPivotTables(path, styles)) return false;
    worksheets.push_back(path);
    sheet_ids.push_back(sheet->Attr("sheetId"));
    doc->sheet_locked.push_back(chart_sheet || package->signed_package || preview.has_value());
    auto& reserved = doc->reserved_cells.emplace_back();
    if (preview && preview->section != section) continue;
    auto* worksheet = package->Part(path, !saving);
    if (!worksheet || !worksheet->Is(S, chart_sheet ? "chartsheet" : "worksheet")) return false;
    styles.tab_color = rgb(First(worksheet->First(S, "sheetPr"), S, "tabColor"));
    if (chart_sheet) {
      ReadSheetDrawings(*this, worksheet, path, section, rgb, styles);
      ReadPrintPage(worksheet, styles.print_page);
      continue;
    }
    ReadSheetNotes(*package, path, worksheet, styles);
    ReadSheetDrawings(*this, worksheet, path, section, rgb, styles);
    ReadPrintPage(worksheet, styles.print_page);
    if (auto areas = print_areas.find(section); areas != print_areas.end()) styles.print_page.areas = std::move(areas->second);
    if (auto title = print_titles.find(section); title != print_titles.end()) styles.print_page.titles = title->second;
    auto* data = worksheet->First(S, "sheetData");
    if (!data) return false;
    WorksheetStyles::ScalarMap::container_type scalars;
    styles.scalar_text = text_pool;
    if (auto* views = worksheet->First(S, "sheetViews")) {
      for (auto* sheet_view : views->All(S, "sheetView")) {
        unsigned view_id = 0;
        auto id = sheet_view->Attr("workbookViewId");
        if (!id.empty() && (!base::StringToUint(id, &view_id) || view_id)) continue;
        if (sheet_view->Attr("view") == "pageLayout") styles.view = WorksheetStyles::View::kPageLayout;
        if (sheet_view->Attr("view") == "pageBreakPreview") styles.view = WorksheetStyles::View::kPageBreakPreview;
        styles.right_to_left = SheetFlag(sheet_view, "rightToLeft", false);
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
        auto pane = Attr(split, "activePane");
        if (pane.empty()) pane = "topLeft";
        for (auto* selection : sheet_view->All(S, "selection")) {
          auto selected = selection->Attr("pane");
          if ((selected.empty() ? "topLeft" : selected) != pane) continue;
          auto refs = selection->Attr("sqref");
          std::erase(refs, '$');
          styles.selected_ranges.clear();
          for (auto ref : base::SplitStringPiece(refs, base::kWhitespaceASCII, base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY))
            if (auto range = CellRange::Parse(ref)) styles.selected_ranges.push_back(*range);
          if (auto address = CellAddress::Parse(selection->Attr("activeCell"))) styles.active_cell = *address;
          else if (!styles.selected_ranges.empty()) {
            size_t index;
            if (!base::StringToSizeT(selection->Attr("activeCellId"), &index) || index >= styles.selected_ranges.size()) index = 0;
            styles.active_cell = styles.selected_ranges[index].first;
          }
          break;
        }
      }
    }
    if (styles.selected_ranges.empty() || (styles.selected_ranges.size() == 1 &&
        styles.selected_ranges.front() == CellRange{styles.active_cell, styles.active_cell}))
      styles.saved_single_selection = styles.active_cell;
    if (!preview) ReadConditionalFormats(worksheet, styles, *doc, section, rgb);
    auto* defaults = worksheet->First(S, "sheetFormatPr");
    styles.base_column_width = Units(Attr(defaults, "baseColWidth"), 1, 8, 0, 255);
    if (auto w = ParseSheetNumber(Attr(defaults, "defaultColWidth"))) styles.default_column_width = std::clamp(*w, 0., 255.);
    const double default_height = std::clamp(ParseSheetNumber(Attr(defaults, "defaultRowHeight")).value_or(15.), 0., 409.5);
    if (!preview) ReadValidations(worksheet, styles, *doc, section);
    styles.recalc_on_load = SheetFlag(worksheet->First(S, "sheetCalcPr"), "fullCalcOnLoad");
    const bool default_hidden = SheetFlag(defaults, "zeroHeight");
    styles.row_geometry.AppendSpan(1, default_height, default_hidden);
    auto* protection = worksheet->First(S, "sheetProtection");
    styles.protected_contents = SheetFlag(protection, "sheet");
    styles.allow_filters = !doc->sheet_locked.back() && (!styles.protected_contents || !SheetFlag(protection, "autoFilter", true));
    styles.select_locked = !styles.protected_contents || !SheetFlag(protection, "selectLockedCells");
    styles.select_unlocked = !styles.protected_contents || !SheetFlag(protection, "selectUnlockedCells");
    styles.format_cells_allowed = !styles.protected_contents || !SheetFlag(protection, "formatCells", true);
    styles.format_rows_allowed = !styles.protected_contents || !SheetFlag(protection, "formatRows", true);
    styles.format_columns_allowed = !styles.protected_contents || !SheetFlag(protection, "formatColumns", true);
    for (auto* cols : worksheet->All(S, "cols")) {
      for (auto* col : cols->All(S, "col")) {
        int first, last;
        if (!base::StringToInt(col->Attr("min"), &first) || !base::StringToInt(col->Attr("max"), &last) ||
            first < 1 || first > last || last > 16384) return false;
        if (auto width = ParseSheetNumber(col->Attr("width")))
          styles.column_widths[last - 1] = {first - 1, std::clamp(*width, 0., 255.)};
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
        block.editable = doc->CanEditCell(section, block.cell_style);
        block.sheet_value = SheetValue::kBlank;
        set_anchor(block, anchor->second);
        if (!Add(std::move(block), Binding{path})) return false;
        ++anchor;
      }
      return true;
    };
    std::vector<int> hidden_rows;
    int previous_row = 0;
    auto& xml = *package->xml.at(path);
    discard_row_bindings = xml.streamed_rows && !saving;
    auto read_header = [&](Node* row) {
      int row_index = previous_row + 1;
      if ((!row->Attr("r").empty() && !base::StringToInt(row->Attr("r"), &row_index)) ||
          row_index <= previous_row || row_index > 1048576) return false;
      if (row_index > previous_row + 1)
        styles.row_geometry.AppendSpan(previous_row + 1, default_height, default_hidden);
      previous_row = row_index;
      const bool hidden = SheetFlag(row, "hidden");
      const double height = std::clamp(ParseSheetNumber(row->Attr("ht")).value_or(default_height), 0., 409.5);
      styles.row_geometry.AppendSpan(row_index, height, hidden);
      if (hidden && !preview) hidden_rows.push_back(row_index);
      if (SheetFlag(row, "customFormat") && !row->Attr("s").empty()) {
        size_t style;
        if (!base::StringToSizeT(row->Attr("s"), &style) || style >= doc->cell_styles.size()) return false;
        styles.rows[row_index] = style;
      }
      return true;
    };
    auto read_cells = [&](Node* row, base::span<const WorksheetCellView> cells, int row_index) {
      const size_t previous_blocks = doc->blocks.size();
      bool has_edit_binding = false;
      int column = 0;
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
        const auto type = input.type;
        const auto value = input.value.value_or(std::string_view());
        auto* formula = First(cell, S, "f");
        Node* rich = nullptr;
        size_t index = 0;
        if (type == "s" && (!formula || !value.empty())) {
          if (!base::StringToSizeT(value, &index) || index >= shared_strings.size()) return false;
          rich = shared_strings[index];
        } else if (type == "inlineStr") rich = First(cell, S, "is");
        const bool number = type.empty() || type == "n";
        const bool plain_string = rich && rich->children.size() == 1 && rich->children.front()->Is(S, "t");
        if (xml.streamed_rows && !formula && !merged_anchor && doc->blocks.size() != first_block &&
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
        if (formula && (formula->Attr("t") == "array" || formula->Attr("t") == "dataTable" ||
                        formula->Attr("t") == "shared")) {
          std::string range = formula->Attr("ref");
          if (!range.empty()) {
            if (auto span = CellRange::Parse(range)) {
              reserved.push_back(*span);
              if (formula->Attr("t") != "shared") styles.array_results.push_back(*span);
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
        block.editable = !formula && doc->CanEditCell(section, block.cell_style) &&
            (type.empty() || type == "n" || type == "d" || type == "b" || type == "s" || type == "str" || type == "inlineStr");
        binding.leaves = RichLeaves(binding.rich);
        block.boolean_cell = type == "b";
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
            if (expression.empty()) {
              if (visible) block.shared_formula_id = id;
            } else if (auto range = CellRange::Parse(formula->Attr("ref")); range && range->Contains(address)) {
              auto inserted = styles.shared_formulas.try_emplace(id, address, *range, std::move(expression));
              if (visible && inserted.second) block.shared_formula_id = id;
            }
          }
          if (visible && !expression.empty()) {
            block.formula_text = base::UTF8ToUTF16("=" + expression);
            block.editable = (formula->Attr("t").empty() || formula->Attr("t") == "normal") &&
                             doc->CanEditCell(section, block.cell_style);
          }
        }
        if (binding.rich) {
          for (auto* t : binding.leaves) {
            auto& run = block.runs.emplace_back();
            run.text = DecodeSheetString(t->Value());
            auto* props = First(t->parent, S, "rPr");
            if (!props) continue;
            if (auto* b = props->First(S, "b")) run.sheet_bold = SheetFlag(b, "val", true);
            if (auto* i = props->First(S, "i")) run.sheet_italic = SheetFlag(i, "val", true);
            if (auto* u = props->First(S, "u")) run.sheet_underline = u->Attr("val") != "none";
            if (auto* strike = props->First(S, "strike")) run.sheet_strike = SheetFlag(strike, "val", true);
            run.family = Attr(props->First(S, "rFont"), "val");
            if (auto pts = ParseSheetNumber(Attr(props->First(S, "sz"), "val")))
              run.size = static_cast<int>(std::clamp(*pts, 1., 409.) * 4 / 3 + .5);
            run.rgb = rgb(props->First(S, "color"));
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
                spans.push_back({i, start, end});
            }
          }
        }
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
    auto finish_geometry = [&] {
      if (previous_row < SheetRowGeometry::kLastRow)
        styles.row_geometry.AppendSpan(previous_row + 1, default_height, default_hidden);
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
      std::set<int> extra_rows{styles.active_cell.row};
      std::erase_if(anchors, [&](const auto& entry) {
        const auto& merge = entry.second;
        if (merge.first.row <= frozen_end || merge.Contains(styles.active_cell) ||
            (merge.first.row <= preview->last_row && merge.last.row >= preview->first_row)) {
          extra_rows.insert(merge.first.row);
          return false;
        }
        return true;
      });
      anchor = anchors.begin();
      std::vector<size_t> selected;
      for (size_t i = 0; i < numbers.size(); ++i) {
        const int r = numbers[i];
        const bool visible = r <= frozen_end || (r >= preview->first_row && r <= preview->last_row);
        if ((visible && !geometry.Hidden(r)) || extra_rows.contains(r)) selected.push_back(i);
      }
      size_t next = 0;
      if (!package->ReadWorksheetRows(path, *data, false, [&](Node* row, base::span<const WorksheetCellView> cells) {
        return read_cells(row, cells, numbers[selected[next++]]);
      }, base::span(selected))) return false;
      styles.last_cell.row = std::max(styles.last_cell.row, previous_row);
      if (auto range = CellRange::Parse(Attr(worksheet->First(S, "dimension"), "ref")))
        styles.last_cell.column = std::max(styles.last_cell.column, range->last.column);
    } else {
      if (!package->ReadWorksheetRows(path, *data, saving, [&](Node* row, base::span<const WorksheetCellView> cells) {
        return read_header(row) && read_cells(row, cells, previous_row);
      })) return false;
      finish_geometry();
    }
    if (!scalars.empty()) styles.scalars = std::make_shared<const WorksheetStyles::ScalarMap>(base::sorted_unique, std::move(scalars));
    discard_row_bindings = false;
    if (!add_missing({1048577, 0})) return false;
    ProtectRanges(edges, doc->blocks, first_block, false);
    ProtectRanges(covered, doc->blocks, first_block, true);
    {
      ReadFilterVisibility(*doc, section, worksheet->First(S, "autoFilter"), path, hidden_rows);
      if (auto* state = worksheet->First(S, "sortState"))
        (SheetFlag(state, "columnSort") ? styles.sorted_rows : styles.sorted_columns) = ReadSortKeys(state);
      ReadManualRows(worksheet, hidden_rows, styles);
      if (auto* tables = worksheet->First(S, "tableParts")) {
        Relationships sheet_links;
        if (!package->ReadLinks(path, sheet_links)) return false;
        for (auto* ref : tables->All(S, "tablePart")) {
          auto rel = sheet_links.find(ref->Attr("id", Ns::kOfficeRel));
          if (rel == sheet_links.end() || !rel->second.Is("table")) continue;
          auto* table = package->Part(rel->second.target);
          ReadTableAppearance(*this, table, styles, rgb);
          ReadFilterVisibility(*doc, section, First(table, S, "autoFilter"), rel->second.target, hidden_rows);
        }
      }
    }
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
      if (!block.editable || block.sheet_value != SheetValue::kFormula) continue;
      block.original_formula_value = block.Text();
      block.runs.assign(1, Run{});
      block.runs.front().text = block.formula_text;
      block.original = block.runs;
    }
  }
  if (has_first_tab && !doc->opening_tab_slot && !doc->visible_sheets.empty())
    doc->opening_tab_slot = doc->visible_sheets.size() - 1;
  if (preview && (!preview->section || !std::ranges::binary_search(doc->visible_sheets, *preview->section))) return false;
  if (!preview) AddValidationInputs();
  return true;
}

bool Model::AppendWorksheets(Node* root, size_t count) {
  if (!count) return true;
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
  for (size_t i = 0; i < count; ++i) {
    while (ids.contains(sheet_id)) ++sheet_id;
    std::string target, path, rid;
    do {
      target = "worksheets/sheet" + base::NumberToString(part_number++) + ".xml";
      path = dir + target;
    } while (!package->FindPart(path).empty());
    do { rid = "rId" + base::NumberToString(rel_number++); } while (links.contains(rid));
    const std::string mime = "application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml";
    if (!package->AddPart(path, "<worksheet xmlns=\"" + root->uri + "\"><sheetData/></worksheet>", mime) ||
        !doc->AddWorksheet()) return false;
    auto* tab = sheets->Add("sheet");
    tab->SetAttr("name", base::UTF16ToUTF8(doc->sections.back()));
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
      const bool editable = !styles.InPivot(address) && doc->CanEditCell(sheet, style) &&
          !std::ranges::any_of(doc->reserved_cells[sheet], [&](const auto& r) { return r.Contains(address); });
      if (!editable && address != opening) continue;
      Block block;
      block.editable = editable;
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

bool Model::UpdateCell(Binding& binding, const Block& block, const std::vector<Run>& runs) {
  std::u16string text;
  for (const auto& run : runs) text += run.text;
  if (!FitsExcelCell(text)) return false;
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
    if (cell->Attr("t") == "s") {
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
  if (cell->Attr("t") == "s") {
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
  formula->SetText(cmd.StorageFormula());
  // Both hints are optional. Let readers derive the extent from actual cells.
  if (auto* dimension = sheet->First(S, "dimension")) sheet->Take(dimension);
  std::erase_if(row->attrs, [](const Attribute& a) { return a.uri.empty() && a.name == "spans"; });
  modified.insert(worksheets[edit.sheet]);
  formula_changes[{sheet_ids[edit.sheet], dest}] = true;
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

bool Model::WriteCellFormats(const DocumentEdits& edits) {
  const auto* link = Related(links, "styles");
  std::string path;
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
    rel->SetAttr("Type", sample->type.substr(0, sample->type.rfind('/') + 1) + "styles");
    modified.insert(rels_path);
    modified.insert("[Content_Types].xml");
  }
  auto* styles = package->Part(path);
  if (!styles) return false;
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
  std::map<uint32_t, size_t> added_fills;
  std::map<CellStyleEdit, size_t> added;
  for (const auto& [location, format] : edits.cell_formats) {
    const auto& [section, address] = location;
    if (!doc->CanFormatSheetCell(section) || format.original >= originals.size()) return false;
    auto [entry, insert] = added.try_emplace(format, originals.size() + added.size());
    if (insert) {
      auto xf = originals[format.original]->Clone();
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
          change("u", format.font.underline, "single", "none");
          auto property = [&](const char* tag) {
            auto* item = copy->First(S, tag);
            return item ? item : copy->Add(tag, copy->First(S, "extLst"));
          };
          if (!format.font.family.empty()) {
            property("name")->SetAttr("val", format.font.family);
            if (auto* scheme = copy->First(S, "scheme")) copy->Take(scheme);
          }
          if (format.font.points) property("sz")->SetAttr("val", base::NumberToString(*format.font.points));
          if (format.font.color) {
            if (auto* prior = copy->First(S, "color")) copy->Take(prior);
            property("color")->SetAttr("rgb", base::StringPrintf("FF%06X", *format.font.color));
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
          pattern->SetAttr("patternType", "solid");
          pattern->Add("fgColor")->SetAttr("rgb", base::StringPrintf("FF%06X", *format.fill));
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

bool Model::ExtendTable(size_t sheet, CellAddress selection) {
  const auto* table = doc->TableToExtend(sheet, selection);
  if (!table || sheet >= worksheets.size()) return false;
  auto* part = package->Part(table->part);
  auto* worksheet = package->Part(worksheets[sheet]);
  if (!part || !First(worksheet, S, "sheetData")) return false;
  const int last = table->range.last.row;
  const int data_row = last + 1 - table->totals;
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
      if (f && !f->Attr("t").empty() && f->Attr("t") != "normal") return false;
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
        formula_changes[{sheet_ids[sheet], {last, col}}] = false;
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
  modified.insert(table->part);
  return WriteSheetSelection(sheet, {data_row, selection.column});
}

bool Model::WriteValueFilter(const SheetValueFilter& edit) {
  if (edit.sheet >= worksheets.size()) return false;
  auto& styles = doc->worksheet_styles[edit.sheet];
  auto found = std::ranges::find_if(styles.filters, [&](const auto& filter) {
    return filter.range.first.row == edit.header.row && filter.range.Contains(edit.header) &&
           !filter.hidden_buttons.contains(edit.header.column);
  });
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
  if (!column_node && !edit.value) return true;
  if (!column_node) {
    column_node = filter->Add("filterColumn", before);
    column_node->SetAttr("colId", base::NumberToString(offset));
  }
  auto* values = column_node->First(S, "filters");
  auto old_rule = found->criteria.find(column);
  bool toggle = edit.value && values && old_rule != found->criteria.end() &&
                old_rule->second.kind == AutoFilterColumn::kValues;
  if (!toggle) {
    for (auto tag : {"filters", "customFilters", "dynamicFilter", "top10", "colorFilter", "iconFilter"})
      if (auto* old = column_node->First(S, tag)) column_node->Take(old);
    found->criteria.erase(column);
    values = nullptr;
  }
  if (edit.value) {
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
  auto manual = styles.manual_filter_rows;
  std::set<int> previously_hidden;
  for (int row = range.first.row + 1; row <= range.last.row; ++row) {
    rows.push_back(row);
    if (!styles.RowHidden(row)) continue;
    previously_hidden.insert(row);
    if (!styles.filtered_rows.contains(row) && !styles.uncertain_filter_rows.contains(row)) manual.insert(row);
  }
  styles.filtered_rows.clear();
  styles.uncertain_filter_rows.clear();
  bool active = false;
  for (const auto& other : styles.filters) {
    active |= !other.criteria.empty();
    for (const auto& [unused, rule] : other.criteria) doc->ClassifyFilterRows(edit.sheet, other.range, rows, rule);
  }
  auto hidden = [&](int row) {
    return manual.contains(row) || styles.filtered_rows.contains(row) ||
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
  auto* view = views->First(S, "workbookView");
  if (!view) view = views->Add("workbookView");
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
      Node* selected = nullptr;
      for (auto* v : sheet_views->All(S, "sheetView"))
        if (v->Attr("workbookViewId").empty() || v->Attr("workbookViewId") == "0") { selected = v; break; }
      if (i == active && !selected) {
        selected = sheet_views->Add("sheetView", sheet_views->First(S, "extLst"));
        selected->SetAttr("workbookViewId", "0");
      }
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

bool Model::WriteSheetSelection(size_t sheet, CellAddress address) {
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
  Node* view = nullptr;
  for (auto* candidate : views->All(S, "sheetView"))
    if (candidate->Attr("workbookViewId").empty() || candidate->Attr("workbookViewId") == "0") { view = candidate; break; }
  if (!view) {
    view = views->Add("sheetView", views->First(S, "extLst"));
    view->SetAttr("workbookViewId", "0");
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
  if (pane.empty()) pane = "topLeft";
  Node* selection = nullptr;
  for (auto* item : view->All(S, "selection")) {
    auto side = item->Attr("pane");
    if ((side.empty() ? "topLeft" : side) == pane) { selection = item; break; }
  }
  if (!selection) {
    auto* before = view->First(S, "pivotSelection");
    selection = view->Add("selection", before ? before : view->First(S, "extLst"));
    if (pane != "topLeft") selection->SetAttr("pane", pane);
  }
  selection->SetAttr("activeCell", address.Name());
  selection->SetAttr("sqref", address.Name());
  std::erase_if(selection->attrs, [](const auto& attr) { return attr.name == "activeCellId" && attr.uri.empty(); });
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
    row->SetAttr("customHeight", "1");
  } else {
    const int column = track.index + 1;
    Node* group = nullptr;
    Node* next = nullptr;
    Node* target = nullptr;
    for (auto* cols : sheet->All(S, "cols")) {
      group = cols;
      for (auto* col : cols->All(S, "col")) {
        int first, last;
        if (!base::StringToInt(col->Attr("min"), &first) ||
            !base::StringToInt(col->Attr("max"), &last)) return false;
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
          styles.InPivot(dest) || std::ranges::any_of(styles.merges, [&](const auto& m) { return m.Contains(dest); }) ||
          std::ranges::any_of(doc->reserved_cells[sheet], [&](const auto& range) { return range.Contains(dest); }) ||
          std::ranges::any_of(doc->sheet_tables, [&](const auto& entry) {
            return entry.second.sheet == sheet && entry.second.range.Contains(dest);
          }))) return false;
      const auto& source = originals.at({old.first.row + rows[r].original, old.first.column + columns[c].original});
      cell->attrs = source->attrs;
      cell->SetAttr("r", dest.Name());
      cell->children.clear();
      const auto* track = int(c) == data_column - 1 ? &rows[r] : int(r) == data_row - 1 ? &columns[c] : nullptr;
      if (track && !track->error.empty()) {
        cell->SetAttr("t", "e");
        cell->Add("v")->SetText(track->error);
      } else if (track && track->label) {
        const auto& label = track->label;
        if (auto* text = std::get_if<std::u16string>(&*label)) {
          cell->SetAttr("t", "inlineStr");
          cell->Add("is")->Add("t")->SetText(EncodeSheetString(*text), true);
        } else if (auto* number = std::get_if<double>(&*label)) {
          cell->SetAttr("t", "n");
          cell->Add("v")->SetText(base::NumberToString(*number));
        } else if (auto* flag = std::get_if<bool>(&*label)) {
          cell->SetAttr("t", "b");
          cell->Add("v")->SetText(*flag ? "1" : "0");
        } else cell->SetAttr("t", "n");
      } else for (const auto& child : source->children) cell->Insert(child->Clone());
      std::erase_if(row->attrs, [](const Attribute& attr) { return attr.name == "spans"; });
    }
  }
  if (shared_strings_used && !strings_part.empty()) {
    ClearSharedStringCounts(package->Part(strings_part));
    modified.insert(strings_part);
  }
  if (auto* dim = worksheet->First(S, "dimension")) worksheet->Take(dim);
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

bool Model::WriteChartCaches(const DocumentEdits& edits) {
  if (chart_sources.empty() || (edits.blocks.empty() && !edits.refresh_pivots)) return true;
  using Key = std::pair<size_t, CellAddress>;
  std::set<Key> changed;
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
  struct Point { std::optional<std::string> text, number; };
  std::map<Key, Point> points;
  std::vector<const ChartSource*> sources;
  auto visit_range = [](const SheetCommand::RangeArgument& range, auto visit) {
    auto first = range.cells.first, last = range.cells.last;
    for (int i = 0; i <= last.row - first.row + last.column - first.column; ++i) {
      CellAddress address{first.row + (last.row != first.row ? i : 0),
                          first.column + (last.column != first.column ? i : 0)};
      visit(Key{range.sheet, address}, i);
    }
  };
  for (const auto& [node, source] : chart_sources) {
    if (!modified.contains(worksheets[source.range.sheet])) continue;
    const auto& range = source.range.cells;
    const auto end = changed.upper_bound({source.range.sheet, range.last});
    bool affected = false;
    for (auto it = changed.lower_bound({source.range.sheet, range.first}); it != end; ++it) {
      if (!range.Contains(it->second)) continue;
      points.try_emplace(*it);
      affected = true;
    }
    if (!affected && !edits.refresh_pivots) continue;
    sources.push_back(&source);
    const std::string_view cache_tag = node->Is(chart_ns, "numRef") ? "numCache" : "strCache";
    if (edits.refresh_pivots || !node->First(chart_ns, cache_tag))
      visit_range(source.range, [&](const Key& key, int) { points.try_emplace(key); });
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
        if (type == "s") {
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
        }
      }
      if (packed) row->PackRowChildren();
    }
  }
  for (const auto* source : sources) {
    auto* ref = source->reference.get();
    const bool numeric = ref->Is(chart_ns, "numRef");
    std::string_view tag = numeric ? "numCache" : "strCache";
    auto* cache = ref->First(chart_ns, tag);
    const bool complete = !cache || edits.refresh_pivots;
    if (!cache) cache = ref->Add(tag, ref->First(chart_ns, "extLst"));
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
    if (!count) count = cache->Add("ptCount", entries.empty() ? ext : entries.begin()->second);
    if (count->Attr("val") != length) { count->SetAttr("val", length); touched = true; }
    visit_range(source->range, [&](const Key& key, int i) {
      if (!complete && !changed.contains(key)) return;
      const auto& point = points.at(key);
      const auto& value = numeric ? point.number : point.text;
      auto it = entries.lower_bound(i);
      auto* pt = it != entries.end() && it->first == i ? it->second : nullptr;
      if (!value) {
        if (pt) { entries.erase(it); cache->Take(pt); touched = true; }
        return;
      }
      if (!pt) {
        pt = cache->Add("pt", it == entries.end() ? ext : it->second);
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

bool Model::FinishWorkbook() {
  if (!UpdateCalculationChain()) return false;
  if (doc->manual_calculation) return true;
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
  calc->SetAttr("calcCompleted", "0");
  calc->SetAttr("fullCalcOnLoad", "1");
  modified.insert(package->main);
  return true;
}
}  // namespace croffice::ooxml
