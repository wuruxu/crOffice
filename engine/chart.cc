#include "crOffice/engine/model.h"

#include "base/i18n/case_conversion.h"
#include "base/i18n/unicodestring.h"
// ICU's inline builder setters use parameter names matching their fields.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wshadow"
#include "third_party/icu/source/i18n/unicode/numberformatter.h"
#pragma clang diagnostic pop

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numeric>

#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"

namespace croffice::ooxml {
namespace {
constexpr auto C = Ns::kChart;

// Chart caches contain indexed points. An absent point is a gap, so keep
// indices when the producer omits a category or a numeric value.
std::vector<std::string> ChartPoints(Node* source, OfficeChart::CategoryGroups* groups = nullptr) {
  if (!source) return {};
  Node* cache = nullptr;
  for (const auto& node : source->children) {
    if (node->Is(C, "multiLvlStrRef")) cache = node->First(C, "multiLvlStrCache");
    else if (node->Is(C, "strRef")) cache = node->First(C, "strCache");
    else if (node->Is(C, "numRef")) cache = node->First(C, "numCache");
    else if (node->Is(C, "strLit") || node->Is(C, "numLit")) cache = node.get();
    if (cache) break;
  }
  if (!cache) return {};
  size_t count;
  if (!base::StringToSizeT(Attr(cache->First(C, "ptCount"), "val"), &count) || count > 32768) return {};
  std::vector<std::string> points(count);
  if (cache->Is(C, "multiLvlStrCache")) {
    auto levels = cache->All(C, "lvl");
    if (levels.size() > 256 || levels.size() * count > kMaxDocumentBlocks) return {};
    if (levels.empty()) return {};
    for (size_t level = 0; level < levels.size(); ++level) {
      if (level && !groups) break;
      if (level) groups->emplace_back();
      for (auto* point : levels[level]->All(C, "pt")) {
        size_t index;
        if (!base::StringToSizeT(point->Attr("idx"), &index) || index >= count) continue;
        auto label = DecodeSheetString(Value(point->First(C, "v")));
        if (level) groups->back().emplace(index, std::move(label));
        else points[index] = base::UTF16ToUTF8(label);
      }
    }
    return points;
  }
  for (auto* point : cache->All(C, "pt")) {
    size_t index;
    if (base::StringToSizeT(point->Attr("idx"), &index) && index < count)
      points[index] = base::UTF16ToUTF8(DecodeSheetString(Value(point->First(C, "v"))));
  }
  return points;
}

std::optional<OfficeChart::ManualLayout> ReadManualLayout(Node* parent) {
  auto* manual = First(First(parent, C, "layout"), C, "manualLayout");
  if (!manual) return {};
  OfficeChart::ManualLayout layout;
  layout.inner = Attr(manual->First(C, "layoutTarget"), "val") == "inner";
  auto read = [&](const char* name, const char* mode, bool position, auto& dimension) {
    auto* node = manual->First(C, name);
    if (!node) return true;
    dimension.edge = Attr(manual->First(C, mode), "val") == "edge";
    double value;
    if (!base::StringToDouble(node->Attr("val"), &value) || !std::isfinite(value) ||
        value > 1 || value < (position && !dimension.edge ? -1 : 0)) return false;
    dimension.value = value;
    return true;
  };
  if (!read("x", "xMode", true, layout.x) || !read("y", "yMode", true, layout.y) ||
      !read("w", "wMode", false, layout.w) || !read("h", "hMode", false, layout.h) ||
      !(layout.x.value || layout.y.value || layout.w.value || layout.h.value)) return {};
  return layout;
}

Node* LabelExtension(Node* parent, std::string_view tag) {
  auto* list = First(parent, C, "extLst");
  if (list) for (auto* ext : list->All(C, "ext"))
    if (auto* setting = ext->First(Ns::kChart2012, tag)) return setting;
  return nullptr;
}

std::u16string ChartText(Node* source, std::vector<std::pair<size_t, size_t>>* range_fields = nullptr) {
  std::u16string result;
  if (auto* rich = First(source, C, "rich")) {
    bool first = true;
    for (auto* para : rich->All(A, "p")) {
      if (!first) result += u'\n';
      first = false;
      for (const auto& run : para->children) {
        if (run->Is(A, "br")) result += u'\n';
        else if (run->Is(A, "r") || run->Is(A, "fld")) {
          const size_t start = result.size();
          result += base::UTF8ToUTF16(Value(run->First(A, "t")));
          if (range_fields && run->Is(A, "fld") && run->Attr("type") == "CELLRANGE")
            range_fields->emplace_back(start, result.size());
        }
      }
    }
  } else for (const auto& part : ChartPoints(source)) {
    if (part.empty()) continue;
    if (!result.empty()) result += u' ';
    result += base::UTF8ToUTF16(part);
  }
  return result;
}

}  // namespace

namespace {
bool IsHierarchySeries(Node* series) {
  const auto layout = series->Attr("layoutId");
  return layout == "treemap" || layout == "sunburst";
}
}  // namespace

bool IsHierarchyCategoryDimension(Node* ref) {
  if (!ref || (!ref->Is(Ns::kChartEx, "strDim") && !ref->Is(Ns::kChartEx, "numDim")) ||
      ref->Attr("type") != "cat") return false;
  auto* data = ref->parent.get();
  auto* chart_data = data ? data->parent.get() : nullptr;
  auto* chart = First(chart_data ? chart_data->parent.get() : nullptr, Ns::kChartEx, "chart");
  auto* region = First(First(chart, Ns::kChartEx, "plotArea"), Ns::kChartEx, "plotAreaRegion");
  if (region) for (auto* series : region->All(Ns::kChartEx, "series"))
    if (IsHierarchySeries(series) && Attr(series->First(Ns::kChartEx, "dataId"), "val") == data->Attr("id")) return true;
  return false;
}

OfficeChart::Reference ChartSourceRange(Node* ref, const OfficeDocument& doc, size_t sheet) {
  if (!ref) return {};
  const auto formula = Value(ref->First(Namespace(ref->uri), "f"));
  if (!IsHierarchyCategoryDimension(ref)) return ChartSourceRange(formula, doc, sheet, ref->Is(C, "multiLvlStrRef"));
  auto source = ChartSourceRange(formula, doc, sheet, true);
  if (source && (source->cells.CellCount() > int64_t(kMaxDocumentBlocks) ||
      (Attr(ref->First(Ns::kChartEx, "f"), "dir") == "row" ? source->cells.Height() : source->cells.Width()) > 256)) return {};
  return source;
}

OfficeChart::Reference ChartSourceRange(std::string_view address, const OfficeDocument& doc, size_t sheet, bool multilevel) {
  if (!ResolveSheetQualifier(address, doc, sheet)) return {};
  const auto colon = address.find(':');
  auto first = CellBoundReference::Parse(address.substr(0, colon));
  auto last = colon == address.npos ? first : CellBoundReference::Parse(address.substr(colon + 1));
  if (!first || !last) return {};
  const CellRange cells{first->address, last->address};
  if (!cells.IsValid() || (!multilevel && cells.first.row != cells.last.row && cells.first.column != cells.last.column) ||
      cells.last.row - cells.first.row >= 32768) return {};
  return SheetCommand::RangeArgument{sheet, cells};
}

namespace {
std::optional<bool> VerticalCategoryLevels(Node* ref, const SheetCommand::RangeArgument& source, const OfficeDocument& workbook) {
  const auto& cells = source.cells;
  const int rows = cells.Height(), cols = cells.Width();
  if (uint64_t(rows) * cols > kMaxDocumentBlocks) return {};
  auto* cache = First(ref, C, "multiLvlStrCache");
  const size_t depth = cache ? cache->All(C, "lvl").size() : 0;
  auto* series = ref->parent ? ref->parent->parent.get() : nullptr;
  auto* data = First(series, C, "val");
  auto* num_ref = First(data, C, "numRef");
  auto values = ChartSourceRange(num_ref, workbook, source.sheet);
  bool vertical = rows >= cols;
  if (values && values->cells.first != values->cells.last) vertical = values->cells.Width() == 1;
  else {
    auto* numeric = num_ref ? First(num_ref, C, "numCache") : First(data, C, "numLit");
    int count;
    if (rows != cols && base::StringToInt(Attr(First(numeric, C, "ptCount"), "val"), &count) &&
        (count == rows || count == cols)) vertical = count == rows;
  }
  if (depth && size_t(cols) != depth && size_t(rows) != depth) return {};
  if (depth && rows != cols) vertical = size_t(cols) == depth;
  if ((vertical ? cols : rows) > 256) return {};
  return vertical;
}
}  // namespace

bool WriteCategoryLevels(Node* ref, const SheetCommand::RangeArgument& source, const OfficeDocument& workbook,
                         const std::map<CellAddress, std::u16string>& current, bool& changed,
                         const std::map<CellAddress, std::u16string>* prior) {
  auto direction = VerticalCategoryLevels(ref, source, workbook);
  if (!direction) return false;
  const bool vertical = *direction;
  const auto& range = source.cells;
  int length = vertical ? range.Height() : range.Width();
  int depth = vertical ? range.Width() : range.Height();
  auto* cache = ref->First(C, "multiLvlStrCache");
  if (!cache) { cache = ref->Add("multiLvlStrCache", ref->First(C, "extLst")); changed = true; }
  auto layers = cache->All(C, "lvl");
  while (int(layers.size()) < depth) { layers.push_back(cache->Add("lvl", cache->First(C, "extLst"))); changed = true; }
  auto* count = cache->First(C, "ptCount");
  if (!count) count = cache->Add("ptCount", layers.front());
  const auto count_text = base::NumberToString(length);
  if (count->Attr("val") != count_text) { count->SetAttr("val", count_text); changed = true; }
  std::set<int> parent_starts;
  for (int level = depth-1; level >= 0; --level) {
    auto* layer = layers[level];
    std::map<int, Node*> points;
    for (auto* point : layer->All(C, "pt")) {
      int idx;
      if (!base::StringToInt(point->Attr("idx"), &idx) || idx < 0 || idx >= length || !points.emplace(idx, point).second) return false;
    }
    std::optional<std::u16string_view> preceding;
    for (int i = 0; i < length; ++i) {
      if (parent_starts.contains(i)) preceding.reset();
      int axis = depth - level - 1;
      CellAddress address{range.first.row + (vertical ? i : axis), range.first.column + (vertical ? axis : i)};
      auto next = current.find(address);
      auto at = points.lower_bound(i);
      auto* point = at != points.end() && at->first == i ? at->second : nullptr;
      if (next == current.end()) {
        if (point && (!prior || prior->contains(address))) { points.erase(at); layer->Take(point); changed = true; }
        continue;
      }
      bool boundary = !level || !preceding || *preceding != next->second || point;
      preceding = next->second;
      if (!boundary) continue;
      if (level) parent_starts.insert(i);
      if (!point) {
        point = layer->Add("pt", at == points.end() ? layer->First(C, "extLst") : at->second);
        point->SetAttr("idx", base::NumberToString(i));
        points.emplace_hint(at, i, point);
      }
      auto* leaf = point->First(C, "v");
      if (leaf && DecodeSheetString(leaf->Value()) == next->second) continue;
      if (!leaf) leaf = point->Add("v");
      leaf->SetText(EncodeSheetString(next->second));
      changed = true;
    }
  }
  return true;
}

std::string ChartWorkbookPart(Package& package, const std::string& chart, Node* root) {
  auto* external = First(root, C, "externalData");
  if (!external) external = First(First(root, Ns::kChartEx, "chartData"), Ns::kChartEx, "externalData");
  Relationships links;
  if (!external || !package.ReadLinks(chart, links)) return {};
  auto it = links.find(external->Attr("id", Ns::kOfficeRel));
  if (it == links.end() || it->second.external || !it->second.Is("package") ||
      package.Type(it->second.target) != "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet") return {};
  return it->second.target;
}

Node* ChartReference(Node* graphic_data) {
  auto* ref = First(graphic_data, C, "chart");
  return ref ? ref : First(graphic_data, Ns::kChartEx, "chart");
}

namespace {
constexpr auto CX = Ns::kChartEx;
Node* ChartExPart(Package& package, const Relationships& links, Node* ref) {
  auto rel = links.find(Attr(ref, "id", Ns::kOfficeRel));
  if (rel == links.end() || rel->second.external ||
      rel->second.type != "http://schemas.microsoft.com/office/2014/relationships/chartEx" ||
      package.Type(rel->second.target) != "application/vnd.ms-office.chartex+xml") return nullptr;
  return package.Part(rel->second.target);
}

Node* ExtendedSeries(Node* root, Node*& pareto_line) {
  auto* region = First(First(First(root, CX, "chart"), CX, "plotArea"), CX, "plotAreaRegion");
  auto series = region ? region->All(CX, "series") : std::vector<Node*>();
  if (series.size() == 2) {
    for (size_t i = 0; i < series.size(); ++i) {
      if (series[i]->Attr("layoutId") != "paretoLine") continue;
      const size_t owner = 1-i;
      const auto index = series[i]->Attr("ownerIdx");
      size_t parsed = 0;
      if ((!index.empty() && (!base::StringToSizeT(index, &parsed) || parsed != owner)) ||
          series[owner]->Attr("layoutId") != "clusteredColumn") return nullptr;
      pareto_line = series[i];
      return series[owner];
    }
  }
  if (!series.empty() && std::ranges::all_of(series, [](Node* item) { return item->Attr("layoutId") == "boxWhisker"; }))
    return series.front();
  if (series.size() != 1) return nullptr;
  auto* item = series.front();
  const auto layout = item->Attr("layoutId");
  if (layout == "boxWhisker" || layout == "waterfall" || IsHierarchySeries(item) || layout == "funnel" || (layout == "clusteredColumn" && First(item->First(CX, "layoutPr"), CX, "binning"))) return item;
  return nullptr;
}

struct ExtendedChartData {
  Node* series;
  Node* values;
  Node* categories;
  size_t count;
  std::optional<OfficeChart::Histogram> histogram;
  Node* pareto_line;
};

std::optional<ExtendedChartData> ExtendedDimensions(Node* root, Node* selected = nullptr) {
  Node* pareto_line = nullptr;
  auto* series = selected ? selected : ExtendedSeries(root, pareto_line);
  auto* source = First(root, CX, "chartData");
  auto id = Attr(First(series, CX, "dataId"), "val");
  if (!source || !series || id.empty()) return {};
  Node* values = nullptr;
  Node* categories = nullptr;
  for (auto* data : source->All(CX, "data")) {
    if (data->Attr("id") != id) continue;
    for (const auto& dim : data->children) {
      if (dim->Is(CX, "numDim") && dim->Attr("type") == (IsHierarchySeries(series) ? "size" : "val")) values = dim.get();
      if ((dim->Is(CX, "strDim") || dim->Is(CX, "numDim")) && dim->Attr("type") == "cat") categories = dim.get();
    }
    break;
  }
  size_t count = 0;
  if (!values) return {};
  auto* cache = values->First(CX, "lvl");
  if (cache && (!base::StringToSizeT(cache->Attr("ptCount"), &count) || count > kMaxDocumentBlocks)) return {};
  if ((!count || !First(cache, CX, "pt")) && !values->First(CX, "f")) return {};
  ExtendedChartData result{series, values, categories, count, {}, pareto_line};
  if (auto* binning = First(series->First(CX, "layoutPr"), CX, "binning"); binning && series->Attr("layoutId") == "clusteredColumn") {
    auto& bin = result.histogram.emplace();
    if (auto* width = binning->First(CX, "binSize")) {
      bin.width = ParseSheetNumber(width->Value());
      if (!bin.width || *bin.width <= 0) return {};
    }
    if (auto* number = binning->First(CX, "binCount")) {
      int n;
      if (bin.width || !base::StringToInt(number->Value(), &n) || n < 1 || n > 32768) return {};
      bin.count = n;
    }
    bin.closed_left = binning->Attr("intervalClosed") == "l";
    bin.underflow = ParseSheetNumber(binning->Attr("underflow"));
    bin.overflow = ParseSheetNumber(binning->Attr("overflow"));
    if (bin.underflow && bin.overflow && *bin.underflow >= *bin.overflow) return {};
  }
  return result;
}

std::shared_ptr<OfficeChart> ReadExtendedSeries(Model& model, const std::string& path, Node* root, std::optional<size_t> sheet, base::FunctionRef<std::optional<uint32_t>(Node*, size_t)> color, Node* selected, size_t palette) {
  auto data = ExtendedDimensions(root, selected);
  if (!data) return {};
  auto [series, value_dim, category_dim, count, histogram, pareto_line] = std::move(*data);
  auto* values = value_dim->First(CX, "lvl");
  auto* categories = First(category_dim, CX, "lvl");
  const OfficeDocument* embedded = nullptr;
  const OfficeDocument* book = sheet ? &*model.doc : nullptr;
  std::string part;
  if (!sheet && model.doc->format != "xlsx" && (value_dim->First(CX, "f") || First(category_dim, CX, "f"))) {
    part = ChartWorkbookPart(*model.package, path, root);
    if (!part.empty()) {
      auto [it, inserted] = model.embedded_chart_workbooks.try_emplace(part);
      if (inserted) it->second = OfficeDocument::ReadChartWorkbook(*model.package->data, part);
      embedded = it->second.get();
    }
    book = embedded;
  }
  auto bind = [&](Node* dim) -> OfficeChart::Reference {
    auto ref = book ? ChartSourceRange(dim, *book, sheet.value_or(0)) : OfficeChart::Reference{};
    if (ref && sheet && model.saving) model.chart_sources.try_emplace(dim, Model::ChartSource{path, dim, *ref});
    return ref;
  };
  auto numbers = bind(value_dim), labels = bind(category_dim);
  if (numbers) count = size_t(numbers->cells.Width()) * numbers->cells.Height();
  if (!count || count > kMaxDocumentBlocks || (pareto_line && !histogram && !category_dim)) return {};
  auto result = std::make_shared<OfficeChart>();
  result->chart_type = pareto_line ? "pareto" : histogram ? "histogram" : series->Attr("layoutId");
  if (pareto_line) result->series.reserve(2);
  result->vertical = true;
  result->grid = true;
  result->visible_only = false;
  result->groups.push_back({{}, {}, false, false, OfficeChart::Grouping::kClustered, 50, 0});
  result->categories.resize(count);
  auto& output = result->series.emplace_back();
  output.rgb = color(nullptr, palette).value_or(0xff4472c4);
  const bool box_plot = series->Attr("layoutId") == "boxWhisker";
  result->funnel = series->Attr("layoutId") == "funnel";
  if (IsHierarchySeries(series)) {
    auto& tree = result->hierarchy.emplace();
    tree.sunburst = series->Attr("layoutId") == "sunburst";
    auto parent_labels = Attr(First(series->First(CX, "layoutPr"), CX, "parentLabelLayout"), "val");
    if (parent_labels == "none") tree.labels = OfficeChart::Hierarchy::kNone;
    else if (parent_labels == "overlapping") tree.labels = OfficeChart::Hierarchy::kOverlapping;
    auto* solid_node = First(series->First(CX, "spPr"), A, "solidFill");
    auto solid = solid_node ? color(solid_node, 0) : std::nullopt;
    for (size_t i = 0; i < tree.colors.size(); ++i)
      tree.colors[i] = solid.value_or(color(nullptr, i).value_or(tree.colors[i]));
    output.labels.category = true;
    if (category_dim) {
      auto levels = category_dim->All(CX, "lvl");
      if (levels.size() > 256 || levels.size() * count > kMaxDocumentBlocks) return {};
      auto& groups = result->category_groups[0];
      for (size_t level = 1; level < levels.size(); ++level) {
        auto& entries = groups.emplace_back();
        for (auto* pt : levels[level]->All(CX, "pt")) {
          size_t index;
          if (base::StringToSizeT(pt->Attr("idx"), &index) && index < count)
            entries.emplace(index, base::UTF8ToUTF16(pt->Value()));
        }
      }
    }
    if (labels) {
      output.levels_vertical = Attr(First(category_dim, CX, "f"), "dir") != "row";
      output.category_levels_source = labels;
      if (output.levels_vertical) labels->cells.first.column = labels->cells.last.column;
      else labels->cells.first.row = labels->cells.last.row;
    }
  }
  output.invert_negative = !result->hierarchy && !result->funnel && !histogram && !pareto_line && !box_plot;
  if (result->funnel || result->hierarchy) {
    output.name = base::UTF8ToUTF16(Value(First(First(series->First(CX, "tx"), CX, "txData"), CX, "v")));
    auto read_label = [](Node* source, OfficeChart::DataLabel& label) {
      if (auto* visibility = source->First(CX, "visibility")) {
        auto flag = [&](const char* name, bool& dest) {
          auto val = visibility->Attr(name);
          if (!val.empty()) dest = val == "true" || val == "1";
        };
        flag("value", label.value);
        flag("categoryName", label.category);
        flag("seriesName", label.series);
      }
      if (auto* format = source->First(CX, "numFmt")) {
        label.format = format->Attr("formatCode");
        label.source_linked = format->Attr("sourceLinked") != "0" && format->Attr("sourceLinked") != "false";
      }
      if (auto* separator = source->First(CX, "separator")) label.separator = base::UTF8ToUTF16(separator->Value());
      if (auto pos = source->Attr("pos"); !pos.empty()) label.position = pos;
    };
    if (auto* label_group = series->First(CX, "dataLabels")) {
      output.labels.position = "ctr";
      output.labels.source_linked = true;
      read_label(label_group, output.labels);
      for (const auto& node : label_group->children) {
        size_t index;
        if ((!node->Is(CX, "dataLabelHidden") && !node->Is(CX, "dataLabel")) ||
            !base::StringToSizeT(node->Attr("idx"), &index) || index >= count) continue;
        auto& label = output.point_labels.try_emplace(index, output.labels).first->second;
        if (node->Is(CX, "dataLabelHidden")) label.deleted = true;
        else read_label(node.get(), label);
      }
    }
    if (auto fill = color(First(series->First(CX, "spPr"), A, "solidFill"), 0)) output.rgb = *fill;
  }
  output.negative_fill = color(nullptr, 1).value_or(0xffed7d31);
  output.values.resize(count);
  output.value_source = numbers;
  output.category_source = labels;
  if (!model.package->signed_package) result->embedded_workbook = part;
  output.source_format = Attr(values, "formatCode");
  result->axis_format = output.source_format;
  if (categories) for (auto* pt : categories->All(CX, "pt")) {
    size_t at;
    if (base::StringToSizeT(pt->Attr("idx"), &at) && at < count) result->categories[at] = base::UTF8ToUTF16(pt->Value());
  }
  if (values) for (auto* pt : values->All(CX, "pt")) {
    size_t at;
    if (base::StringToSizeT(pt->Attr("idx"), &at) && at < count) output.values[at] = ParseSheetNumber(pt->Value());
  }
  auto* totals = First(series->First(CX, "layoutPr"), CX, "subtotals");
  if (totals) for (auto* idx : totals->All(CX, "idx")) {
    size_t at;
    if (base::StringToSizeT(idx->Attr("val"), &at) && at < count) {
      output.waterfall_totals.insert(at);
      output.bar_points[at].fill = color(nullptr, 2).value_or(0xffa5a5a5);
    }
  }
  if (!box_plot && !categories && !labels) for (size_t i = 0; i < count; ++i) result->categories[i] = base::NumberToString16(i + 1);
  if (pareto_line) {
    auto raw = std::make_shared<OfficeChart::Pareto>();
    raw->categories = std::move(result->categories);
    raw->samples = std::move(output.values);
    result->pareto = raw;
    result->histogram = std::move(histogram);
    result->groups.push_back({{}, {}, true, true, OfficeChart::Grouping::kClustered, 0, 0});
    auto& line = result->series.emplace_back();
    line.plot_group = 1;
    auto* stroke = First(pareto_line->First(CX, "spPr"), A, "ln");
    line.rgb = color(First(stroke, A, "solidFill"), 1).value_or(0xffed7d31);
    auto& axis = result->secondary_axis.emplace();
    axis.minimum = 0.;
    axis.maximum = 1.;
    axis.format = "0%";
    axis.source_linked = false;
    result->secondary_value_display.edge = "r";
    result->secondary_category_display.hidden = true;
    if (!result->UpdatePareto(raw->categories, raw->samples)) return {};
  } else if (box_plot) {
    auto& box = result->box_plots.emplace_back();
    auto* text = First(series->First(CX, "tx"), CX, "txData");
    output.name = base::UTF8ToUTF16(Value(First(text, CX, "v")));
    if (!category_dim) result->categories.clear();
    if (auto* fill = First(series->First(CX, "spPr"), A, "solidFill"))
      output.rgb = color(fill, palette).value_or(output.rgb);
    auto* layout = series->First(CX, "layoutPr");
    box.inclusive = Attr(First(layout, CX, "statistics"), "quartileMethod") == "inclusive";
    auto* visibility = First(layout, CX, "visibility");
    auto enabled = [&](const char* name, bool fallback) {
      const auto flag = Attr(visibility, name);
      return flag.empty() ? fallback : flag == "true" || flag == "1";
    };
    box.outliers = enabled("outliers", true);
    box.inner_points = enabled("nonoutliers", false);
    box.mean_marker = enabled("meanMarker", true);
    box.mean_line = enabled("meanLine", false);
    box.cached_values = std::make_shared<const std::vector<std::optional<double>>>(std::move(output.values));
    box.cached_labels = std::make_shared<const std::vector<std::u16string>>(std::move(result->categories));
    result->categories.clear();
    std::map<std::u16string, size_t> indices;
    result->UpdateBoxPlot(0, indices, *box.cached_labels, *box.cached_values);
  } else if (histogram) {
    result->histogram = std::move(histogram);
    result->histogram->cached_samples = std::move(output.values);
    result->groups.front().gap = 0;
    result->source_linked = false;
    result->axis_format = "0";
    if (!result->BinHistogram(result->histogram->cached_samples)) return {};
  } else if (!result->hierarchy && !result->funnel && !output.UpdateWaterfallBases()) return {};
  for (auto* point : series->All(CX, "dataPt")) {
    size_t at;
    auto* fill = First(point->First(CX, "spPr"), A, "solidFill");
    if (fill && base::StringToSizeT(point->Attr("idx"), &at) && at < count)
      if (auto rgb = color(fill, 0)) output.bar_points[at].fill = *rgb;
  }
  auto* title = First(First(root, CX, "chart"), CX, "title");
  auto* tx = First(title, CX, "tx");
  if (auto* rich = First(tx, CX, "rich")) for (auto* para : rich->All(A, "p")) {
    if (!result->title.empty()) result->title += u' ';
    for (auto* run : para->All(A, "r")) result->title += base::UTF8ToUTF16(Value(run->First(A, "t")));
  }
  if (result->title.empty()) result->title = base::UTF8ToUTF16(Value(First(First(tx, CX, "txData"), CX, "v")));
  if (embedded) *result = embedded->ResolveSheetChart(*result);
  return result;
}

std::shared_ptr<OfficeChart> ReadExtendedChart(Model& model, const std::string& path, Node* root, std::optional<size_t> sheet,
    base::FunctionRef<std::optional<uint32_t>(Node*, size_t)> color) {
  auto result = ReadExtendedSeries(model, path, root, sheet, color, nullptr, 0);
  if (!result || result->box_plots.empty()) return result;
  auto* chart = First(root, CX, "chart");
  result->legend = First(chart, CX, "legend") != nullptr;
  auto* region = First(First(chart, CX, "plotArea"), CX, "plotAreaRegion");
  auto all = region->All(CX, "series");
  if (all.size() == 1) return result;
  std::map<std::u16string, size_t> indices;
  for (size_t i = 0; i < result->categories.size(); ++i) indices.emplace(result->categories[i], i);
  size_t total_slots = result->categories.size();
  size_t total_samples = result->box_plots.front().cached_values->size();
  for (size_t i = 1; i < all.size(); ++i) {
    auto part = ReadExtendedSeries(model, path, root, sheet, color, all[i], i);
    if (!part) return {};
    auto& series = result->series.emplace_back(std::move(part->series.front()));
    auto& plot = result->box_plots.emplace_back(std::move(part->box_plots.front()));
    total_samples += plot.cached_values->size();
    if (total_samples > kMaxDocumentBlocks || total_slots + indices.size() + part->categories.size() > kMaxDocumentBlocks) return {};
    series.values.clear();
    std::vector<OfficeChart::BoxPlot::Distribution> boxes;
    for (size_t j = 0; j < part->categories.size(); ++j) {
      const auto& name = part->categories[j];
      const auto [it, added] = indices.try_emplace(name, result->categories.size());
      if (added) result->categories.push_back(name);
      const size_t at = it->second;
      if (at >= boxes.size()) { boxes.resize(at + 1); series.values.resize(at + 1); }
      boxes[at] = std::move(plot.boxes[j]);
      series.values[at] = boxes[at].median;
    }
    total_slots += boxes.size();
    plot.boxes = std::move(boxes);
  }
  return result;
}
}  // namespace

bool HasExtendedChart(Package& package, const Relationships& links, Node* ref) {
  auto* root = ChartExPart(package, links, ref);
  auto data = ExtendedDimensions(root);
  if (!data || (data->pareto_line && !data->histogram && !data->categories)) return false;
  if (data->count && First(data->values->First(CX, "lvl"), CX, "pt")) return true;
  if (package.Type(package.main).find("spreadsheetml.") != std::string::npos) return true;
  return !ChartWorkbookPart(package, links.at(ref->Attr("id", Ns::kOfficeRel)).target, root).empty();
}

std::shared_ptr<OfficeChart> ReadChart(Model& model, const Relationships& links, Node* reference,
                                      base::FunctionRef<std::optional<uint32_t>(Node*, size_t)> host_color, Node* host_scheme,
                                      Node* host_map, std::optional<size_t> sheet) {
  auto rel = links.find(Attr(reference, "id", Ns::kOfficeRel));
  if (rel == links.end() || rel->second.external) return {};
  const bool extended = reference && reference->Is(CX, "chart");
  if (!extended && (!rel->second.Is("chart") || !ContentType(*model.package, rel->second.target, "drawingml.chart"))) return {};
  auto* root = extended ? ChartExPart(*model.package, links, reference) : model.package->Part(rel->second.target);
  if (!root) return {};
  Relationships chart_links;
  Node* scheme = nullptr;
  if (model.package->ReadLinks(rel->second.target, chart_links)) {
    if (auto* theme = Related(chart_links, "themeOverride")) {
      auto* part = model.package->Part(theme->target);
      if (part && part->Is(A, "themeOverride")) scheme = part->First(A, "clrScheme");
    }
  }
  constexpr std::string_view style_ns = "http://schemas.microsoft.com/office/drawing/2012/chartStyle";
  Node* external_style = nullptr;
  Node* external_colors = nullptr;
  for (const auto& [rid, link] : chart_links) {
    if (link.external) continue;
    for (auto year : {"2011", "2012"}) {
      const std::string prefix = std::string("http://schemas.microsoft.com/office/") + year + "/relationships/";
      const bool palette = link.type == prefix + "chartColorStyle";
      if (!palette && link.type != prefix + "chartStyle") continue;
      auto* part = model.package->Part(link.target);
      if (part && part->uri == style_ns && part->Local() == (palette ? "colorStyle" : "chartStyle"))
        (palette ? external_colors : external_style) = part;
    }
  }
  auto style_child = [&](Node* owner, std::string_view name) -> Node* {
    if (owner) for (const auto& item : owner->children)
      if (item->uri == style_ns && item->Local() == name) return item.get();
    return nullptr;
  };
  auto* mapping = root->First(extended ? CX : C, "clrMapOvr");
  auto color = [&](Node* fill, size_t accent) -> std::optional<uint32_t> {
    auto* source = First(fill, A, "schemeClr");
    if ((!scheme && !mapping) || (fill && !source)) return host_color(fill, accent);
    auto key = source ? source->Attr("val") : "accent" + std::to_string(accent + 1);
    auto mapped = Attr(mapping, key);
    const bool chart_mapping = !mapped.empty();
    if (mapped.empty() && host_map) {
      if (host_map->Is(Ns::kWord, "clrSchemeMapping")) {
        const auto attr = key == "tx1" ? "t1" : key == "tx2" ? "t2" : key == "hlink" ? "hyperlink" :
                          key == "folHlink" ? "followedHyperlink" : key;
        mapped = host_map->Attr(attr, Ns::kWord);
        if (mapped == "dark1" || mapped == "dark2") mapped.replace(0, 4, "dk");
        if (mapped == "light1" || mapped == "light2") mapped.replace(0, 5, "lt");
        if (mapped == "hyperlink") mapped = "hlink";
        if (mapped == "followedHyperlink") mapped = "folHlink";
      } else mapped = host_map->Attr(key);
    }
    if (!mapped.empty()) key = mapped;
    else if (key == "bg1" || key == "bg2") key.replace(0, 2, "lt");
    else if (key == "tx1" || key == "tx2") key.replace(0, 2, "dk");
    auto* slot = First(scheme, A, key);
    if (!slot) slot = First(host_scheme, A, key);
    if (slot && !slot->First(A, "schemeClr")) {
      if (auto rgb = host_color(slot, accent)) return source ? ApplyDrawingColorTransforms(source, *rgb) : *rgb;
    }
    if (chart_mapping && !host_scheme) {
      // Workbooks may omit the theme part and use Excel's built-in palette.
      Node mapped_fill{"a:solidFill", "http://schemas.openxmlformats.org/drawingml/2006/main"};
      mapped_fill.Add("schemeClr")->SetAttr("val", key);
      if (auto rgb = host_color(&mapped_fill, accent)) return source ? ApplyDrawingColorTransforms(source, *rgb) : *rgb;
    }
    return host_color(fill, accent);
  };
  if (extended) return ReadExtendedChart(model, rel->second.target, root, sheet, color);
  auto* chart = First(root, C, "chart");
  auto* plot = First(chart, C, "plotArea");
  auto* bars = First(plot, C, "barChart");
  if (!bars) bars = First(plot, C, "bar3DChart");
  if (!bars) bars = First(plot, C, "lineChart");
  if (!bars) bars = First(plot, C, "line3DChart");
  if (!bars) bars = First(plot, C, "areaChart");
  if (!bars) bars = First(plot, C, "area3DChart");
  if (!bars) bars = First(plot, C, "pieChart");
  if (!bars) bars = First(plot, C, "pie3DChart");
  if (!bars) bars = First(plot, C, "ofPieChart");
  if (!bars) bars = First(plot, C, "doughnutChart");
  if (!bars) bars = First(plot, C, "scatterChart");
  if (!bars) bars = First(plot, C, "bubbleChart");
  if (!bars) bars = First(plot, C, "radarChart");
  if (!bars) bars = First(plot, C, "stockChart");
  if (!bars) bars = First(plot, C, "surfaceChart");
  if (!bars) bars = First(plot, C, "surface3DChart");
  if (!bars) return {};
  const bool surface3d = bars->Is(C, "surface3DChart");
  const bool surface = surface3d || bars->Is(C, "surfaceChart");
  const bool stock = bars->Is(C, "stockChart");
  const bool three_d = bars->Is(C, "bar3DChart");
  auto direction = Attr(First(bars, C, "barDir"), "val");
  if (three_d && direction.empty()) direction = "col";
  const bool bubble = bars->Is(C, "bubbleChart");
  const bool scatter = bubble || bars->Is(C, "scatterChart");
  const bool radar = bars->Is(C, "radarChart");
  const bool line3d = bars->Is(C, "line3DChart");
  const bool line = line3d || surface || stock || radar || scatter || bars->Is(C, "lineChart");
  const bool doughnut = bars->Is(C, "doughnutChart");
  const bool split_pie = bars->Is(C, "ofPieChart");
  const bool pie3d = bars->Is(C, "pie3DChart");
  const bool pie = doughnut || split_pie || pie3d || bars->Is(C, "pieChart");
  const bool area3d = bars->Is(C, "area3DChart");
  const bool series3d = area3d || line3d;
  const bool area = area3d || bars->Is(C, "areaChart");
  if (!pie && !line && !area && direction != "bar" && direction != "col") return {};
  auto grouping = Attr(bars->First(C, "grouping"), "val");
  int chart_style = 0;
  for (const auto& child : root->children) {
    auto* node = child.get();
    if (IsAlternate(*node)) {
      auto* branch = SelectBranch(*node);
      node = First(branch, Ns::kChart2010, "style");
      if (!node) node = First(branch, C, "style");
    }
    if (!node || !(node->Is(C, "style") || node->Is(Ns::kChart2010, "style"))) continue;
    int id;
    if (!base::StringToInt(node->Attr("val"), &id)) continue;
    if (node->Is(Ns::kChart2010, "style")) id = id >= 101 && id <= 148 ? id - 100 : 0;
    if (id >= 1 && id <= 48) {
      chart_style = id;
      if (node->Is(Ns::kChart2010, "style")) break;
    }
  }
  auto result = std::make_shared<OfficeChart>();
  result->chart_type = std::string(bars->Local());
  if (result->chart_type.ends_with("Chart")) result->chart_type.resize(result->chart_type.size() - 5);
  if (bars->Is(C, "barChart")) {
    result->chart_type = direction == "col" ? "column" : "bar";
    result->chart_type += grouping == "stacked" ? "Stacked" : grouping == "percentStacked" ? "PercentStacked" : "Clustered";
  }
  if (surface) {
    auto& config = result->surface.emplace();
    if (auto* flag = bars->First(C, "wireframe"))
      config.wireframe = flag->Attr("val") != "0" && flag->Attr("val") != "false";
    if (auto* bands = bars->First(C, "bandFmts")) for (auto* band : bands->All(C, "bandFmt")) {
      unsigned index;
      if (!base::StringToUint(Attr(band->First(C, "idx"), "val"), &index)) continue;
      auto* props = band->First(C, "spPr");
      auto* fill = First(config.wireframe ? First(props, A, "ln") : props, A, "solidFill");
      if (fill) if (auto rgb = color(fill, index % 6)) config.band_colors.emplace(index, *rgb);
    }
  }
  if (three_d || surface3d || series3d) {
    auto* view = First(chart, C, "view3D");
    auto read = [&](Node* owner, const char* name, int fallback, int low, int high) {
      return Units(Attr(First(owner, C, name), "val"), 1, fallback, low, high);
    };
    OfficeChart::ChartView3D& camera = series3d ? static_cast<OfficeChart::ChartView3D&>(result->series_view.emplace()) :
        surface3d ? result->surface->camera.emplace() : result->bar_view.emplace();
    camera.rotation_x = read(view, "rotX", 15, -90, 90);
    camera.rotation_y = read(view, "rotY", 20, 0, 360);
    camera.depth = read(view, "depthPercent", 100, 20, 2000);
    camera.height = read(view, "hPercent", 100, 5, 500);
    const auto axes = Attr(First(view, C, "rAngAx"), "val");
    camera.perspective = axes == "0" || axes == "false" ? read(view, "perspective", 30, 0, 240) : 0;
    if (series3d) {
      result->series_view->gap = read(bars, "gapDepth", 150, 0, 500);
      result->series_view->ribbon = line3d;
    }
    if (result->bar_view) {
      result->bar_view->gap = read(bars, "gapDepth", 150, 0, 500);
      result->bar_view->series_in_depth = grouping == "standard";
    }
  }
  result->plot_layout = ReadManualLayout(plot);
  result->line = line || area;
  result->pie = pie;
  result->can_set_category_icons = bars->Is(C, "pieChart") && bars->All(C, "ser").size() == 1 &&
      EditableChartGroup(chart) == bars;
  if (doughnut) result->hole_percent = Units(Attr(First(bars, C, "holeSize"), "val"), 1, 50, 10, 90);
  if (radar) {
    const auto style = Attr(First(bars, C, "radarStyle"), "val");
    result->radar = style == "filled" ? OfficeChart::Radar::kFilled :
                    style == "marker" ? OfficeChart::Radar::kMarker : OfficeChart::Radar::kStandard;
  }
  result->scatter = scatter;
  result->bubble = bubble;
  if (bubble) {
    result->bubble_width = Attr(First(bars, C, "sizeRepresents"), "val") == "w";
    std::string scale = Attr(First(bars, C, "bubbleScale"), "val");
    if (scale.ends_with('%')) scale.pop_back();
    result->bubble_scale = Units(scale, 1, 100, 0, 300);
    if (auto* flag = First(bars, C, "showNegBubbles"))
      result->negative_bubbles = flag->Attr("val") != "0" && flag->Attr("val") != "false";
  }
  if ((model.doc->format == "pptx" || model.doc->format == "docx" || model.page_story) && !model.package->signed_package)
    result->embedded_workbook = ChartWorkbookPart(*model.package, rel->second.target, root);
  result->first_slice_angle = Units(Attr(First(bars, C, "firstSliceAng"), "val"), 1, 0, 0, 360);
  if (pie3d) {
    auto* view = First(chart, C, "view3D");
    result->pie_elevation = Units(Attr(First(view, C, "rotX"), "val"), 1, 30, 0, 90);
    result->first_slice_angle = Units(Attr(First(view, C, "rotY"), "val"), 1, 0, 0, 360);
  }
  auto* epoch = First(root, C, "date1904");
  result->date1904 = sheet ? model.doc->date1904 : epoch && epoch->Attr("val") != "0" && epoch->Attr("val") != "false";
  auto binding = [&](Node* source, bool single_cell = false) -> OfficeChart::Reference {
    if (!sheet || !source) return {};
    auto* ref = First(source, C, "numRef");
    if (!ref) ref = First(source, C, "strRef");
    if (!ref) ref = First(source, C, "multiLvlStrRef");
    if (source->Is(Ns::kChart2012, "datalabelsRange")) ref = source;
    auto range = ChartSourceRange(ref, *model.doc, *sheet);
    if (!range || (single_cell && range->cells.first != range->cells.last)) return {};
    if (ref->Is(C, "multiLvlStrRef") && !VerticalCategoryLevels(ref, *range, *model.doc)) return {};
    if (model.saving) model.chart_sources.try_emplace(ref, Model::ChartSource{rel->second.target, ref, *range});
    return range;
  };
  auto* title = First(chart, C, "title");
  result->title_layout = ReadManualLayout(title);
  if (auto* overlay = First(title, C, "overlay"))
    result->title_overlay = overlay->Attr("val") != "0" && overlay->Attr("val") != "false";
  auto* title_text = First(title, C, "tx");
  const auto alignment = [](Node* para, const std::string& fallback) -> std::string {
    auto value = Attr(First(para, A, "pPr"), "algn");
    if (value.empty()) return fallback;
    if (value == "l") return "left";
    if (value == "ctr") return "center";
    if (value == "r") return "right";
    return {};
  };
  const auto title_default = alignment(First(First(title, C, "txPr"), A, "p"), "center");
  result->title_alignment = title_default;
  if (auto* rich = First(title_text, C, "rich")) {
    auto paragraphs = rich->All(A, "p");
    if (!paragraphs.empty()) result->title_alignment = alignment(paragraphs.front(), title_default);
    result->uniform_title_alignment = std::ranges::all_of(paragraphs, [&](Node* para) {
      return alignment(para, title_default) == result->title_alignment;
    });
  }
  auto* protection = First(root, C, "protection");
  auto locked = [&](const char* key) {
    auto* node = First(protection, C, key);
    return node && node->Attr("val") != "false" && node->Attr("val") != "0";
  };
  const bool editable_group = EditableChartGroup(chart) && !locked("chartObject");
  result->can_format_slide_chart = editable_group && !locked("formatting");
  result->can_edit_chart_values = editable_group && !locked("data");
  if (auto* rich = First(title_text, C, "rich")) {
    result->can_edit_slide_chart_title = !locked("chartObject") && !locked("formatting") &&
        std::ranges::none_of(rich->All(A, "p"), [](Node* para) { return para->First(A, "fld"); });
  }
  auto* deleted_title = First(chart, C, "autoTitleDeleted");
  result->automatic_title = title && !title_text &&
      (!deleted_title || deleted_title->Attr("val") == "0" || deleted_title->Attr("val") == "false");
  result->title = ChartText(title_text);
  result->title_source = binding(title_text);
  result->can_set_title_alignment = (result->automatic_title || !result->title.empty() || First(title_text, C, "strRef")) &&
      !locked("chartObject") && !locked("formatting");
  auto visible = Attr(First(chart, C, "plotVisOnly"), "val");
  result->visible_only = visible != "0" && visible != "false";
  if (auto* labels = First(chart, C, "showDLblsOverMax")) {
    const auto value = labels->Attr("val");
    result->show_labels_outside_axis = value != "0" && value != "false";
  }
  if (auto* extensions = chart->First(C, "extLst")) {
    constexpr std::string_view ns = "http://schemas.microsoft.com/office/drawing/2017/03/chart";
    for (auto* ext : extensions->All(C, "ext")) for (const auto& options : ext->children) {
      if (options->uri != ns || options->Local() != "dataDisplayOptions16") continue;
      for (const auto& flag : options->children) if (flag->uri == ns && flag->Local() == "dispNaAsBlank")
        result->na_as_blank = flag->Attr("val") == "1" || flag->Attr("val") == "true";
    }
  }
  auto* blanks_node = First(chart, C, "dispBlanksAs");
  auto blanks = Attr(blanks_node, "val");
  if (blanks == "span") result->blanks = OfficeChart::Blanks::kSpan;
  if (blanks == "zero" || (blanks_node && blanks.empty())) result->blanks = OfficeChart::Blanks::kZero;
  if (grouping == "stacked") result->grouping = OfficeChart::Grouping::kStacked;
  else if (grouping == "percentStacked") result->grouping = OfficeChart::Grouping::kPercentStacked;
  else if (!grouping.empty() && grouping != "clustered" && grouping != "standard") return {};
  if (auto* legend = chart->First(C, "legend")) {
    result->legend_layout = ReadManualLayout(legend);
    result->legend = true;
    for (auto* entry : legend->All(C, "legendEntry")) {
      size_t index;
      auto* deleted = entry->First(C, "delete");
      if (deleted && deleted->Attr("val") != "0" && deleted->Attr("val") != "false" &&
          base::StringToSizeT(Attr(entry->First(C, "idx"), "val"), &index))
        result->hidden_legend_entries.insert(index);
    }
    const auto position = Attr(legend->First(C, "legendPos"), "val");
    using Position = OfficeChart::LegendPosition;
    if (position == "l") result->legend_position = Position::kLeft;
    else if (position == "t") result->legend_position = Position::kTop;
    else if (position == "b") result->legend_position = Position::kBottom;
    else if (position == "tr") result->legend_position = Position::kTopRight;
    if (auto* overlay = legend->First(C, "overlay"))
      result->legend_overlay = overlay->Attr("val") != "0" && overlay->Attr("val") != "false";
  }
  std::map<std::string, Node*> axes_by_id;
  for (const auto& node : plot->children) {
    if (!node->Is(C, "valAx") && !node->Is(C, "catAx") && !node->Is(C, "dateAx")) continue;
    auto id = Attr(First(node.get(), C, "axId"), "val");
    if (!id.empty()) axes_by_id.emplace(id, node.get());
  }
  auto crossed_axis = [&](Node* node) -> Node* {
    auto it = axes_by_id.find(Attr(First(node, C, "crossAx"), "val"));
    return it == axes_by_id.end() ? nullptr : it->second;
  };
  auto axis_pair = [&](Node* group, bool xy) {
    Node* x = nullptr;
    Node* y = nullptr;
    const auto refs = group->All(C, "axId");
    for (auto* ref : refs) {
      auto it = axes_by_id.find(ref->Attr("val"));
      if (it == axes_by_id.end()) continue;
      auto* axis = it->second;
      if (!axis->Is(C, "valAx")) {
        if (xy && x && x->Is(C, "valAx") && !y) y = x;
        x = axis;
      } else if (xy && !x) x = axis;
      else if (!y) y = axis;
    }
    if (refs.empty() && !xy) {
      x = First(plot, C, "catAx");
      if (!x) x = First(plot, C, "dateAx");
      y = First(plot, C, "valAx");
    }
    if (!y) {
      auto* cross = crossed_axis(x);
      if (cross && cross != x && cross->Is(C, "valAx")) y = cross;
    }
    if (!x) {
      auto* cross = crossed_axis(y);
      if (cross && cross != y && (xy || !cross->Is(C, "valAx"))) x = cross;
    }
    if (xy && x && y && x->Is(C, "valAx") && y->Is(C, "valAx")) {
      const auto x_edge = Attr(First(x, C, "axPos"), "val");
      const auto y_edge = Attr(First(y, C, "axPos"), "val");
      if ((x_edge == "l" || x_edge == "r") && (y_edge == "b" || y_edge == "t")) std::swap(x, y);
    }
    return std::pair{x, y};
  };
  auto [category_axis, axis] = axis_pair(bars, scatter);
  if (scatter && (!category_axis || !axis || axis == category_axis)) return {};
  auto text_style = [&](Node* owner, OfficeChart::TextStyle inherited) {
    auto apply = [&](Node* props, OfficeChart::TextStyle& inherited) {
      if (!props) return;
      inherited.pixels = Units(props->Attr("sz"), 75, inherited.pixels, 1, 512);
      for (auto [name, flag] : {std::pair{"b", &inherited.bold}, {"i", &inherited.italic}}) {
        const auto value = props->Attr(name);
        if (!value.empty()) *flag = value == "1" || value == "true";
      }
      auto family = Attr(First(props, A, "latin"), "typeface");
      if (!family.empty() && family.front() != '+') inherited.family = std::move(family);
      if (auto* solid = First(props, A, "solidFill"))
        inherited.color = color(solid, 0).value_or(inherited.color);
    };
    auto read_body = [&](Node* body) {
      int rotation;
      auto* properties = First(body, A, "bodyPr");
      if (auto overflow = ReadTextOverflow(properties)) inherited.overflow = overflow;
      if (base::StringToInt(Attr(properties, "rot"), &rotation))
        inherited.rotation = std::clamp(rotation / 60000.f, -360.f, 360.f);
      else if (auto orientation = Attr(properties, "vert"); owner && owner->Is(C, "title") && (orientation == "vert" || orientation == "vert270"))
        inherited.rotation = orientation == "vert" ? 90 : -90;
      if (!body) return;
      if (!body->Is(C, "rich")) {
        apply(First(First(First(body, A, "p"), A, "pPr"), A, "defRPr"), inherited);
        return;
      }
      auto spans = std::make_shared<std::vector<OfficeChart::TextRun>>();
      size_t offset = 0;
      for (auto* paragraph : body->All(A, "p")) {
        auto base_style = inherited;
        apply(First(paragraph->First(A, "pPr"), A, "defRPr"), base_style);
        for (const auto& run : paragraph->children) {
          if (run->Is(A, "br")) { ++offset; continue; }
          if (!run->Is(A, "r") && !run->Is(A, "fld")) continue;
          auto style = base_style;
          apply(run->First(A, "rPr"), style);
          const size_t end = offset + base::UTF8ToUTF16(Value(run->First(A, "t"))).size();
          spans->push_back({offset, end, std::move(style.family), style.pixels, style.bold, style.italic,
                            run->Is(A, "fld") && run->Attr("type") == "CELLRANGE", style.color});
          offset = end;
        }
        ++offset;
      }
      inherited.runs = std::move(spans);
    };
    read_body(First(owner, C, "txPr"));
    read_body(First(First(owner, C, "tx"), C, "rich"));
    return inherited;
  };
  result->text_style = text_style(root, {});
  auto* legend_node = chart->First(C, "legend");
  result->legend_style = text_style(legend_node, result->text_style);
  if (legend_node) for (auto* entry : legend_node->All(C, "legendEntry")) {
    size_t index;
    if (entry->First(C, "txPr") && base::StringToSizeT(Attr(entry->First(C, "idx"), "val"), &index))
      result->legend_entry_styles[index] = text_style(entry, result->legend_style);
  }
  result->title_style = text_style(First(chart, C, "title"), result->text_style);
  result->category_style = text_style(category_axis, result->text_style);
  result->value_style = text_style(axis, result->text_style);
  result->between_categories = Attr(First(axis, C, "crossBetween"), "val") != "midCat";
  auto reversed = [](Node* axis_node) {
    return Attr(First(First(axis_node, C, "scaling"), C, "orientation"), "val") == "maxMin";
  };
  result->vertical = line || area || direction == "col";
  auto tick = [](Node* axis_node, std::string_view tag = "majorTickMark") {
    const auto mark = Attr(First(axis_node, C, tag), "val");
    using Tick = OfficeChart::Tick;
    if (mark == "in") return Tick::kIn;
    if (mark == "out") return Tick::kOut;
    if (mark == "cross") return Tick::kCross;
    return Tick::kNone;
  };
  result->category_tick = tick(category_axis);
  result->value_tick = tick(axis);
  result->minor_tick = tick(axis, "minorTickMark");
  if (surface || series3d) for (auto* axis_ref : bars->All(C, "axId"))
    for (auto* series_axis : plot->All(C, "serAx"))
      if (axis_ref->Attr("val") == Attr(series_axis->First(C, "axId"), "val"))
        (series3d ? result->series_view->reverse_series : result->surface->reverse_series) = reversed(series_axis);
  result->reverse_categories = reversed(category_axis);
  result->reverse_values = reversed(axis);
  auto stroke = [&](Node* owner, uint32_t fallback, const OfficeChart::Stroke* inherited = nullptr,
                    size_t accent = 0) {
    OfficeChart::Stroke result;
    result.color = SK_ColorBLACK | fallback;
    if (inherited) result = *inherited;
    const char* role = !owner ? "" : owner->Is(C, "catAx") || owner->Is(C, "dateAx") ? "categoryAxis" :
        owner->Is(C, "valAx") ? "valueAxis" : owner->Is(C, "majorGridlines") ? "gridlineMajor" :
        owner->Is(C, "minorGridlines") ? "gridlineMinor" : owner->Is(C, "dropLines") ? "dropLine" : "";
    auto* defaults = style_child(style_child(external_style, role), "spPr");
    auto* styled = First(defaults, A, "ln");
    if (auto* fill = First(styled, A, "solidFill")) result.color = color(fill, accent).value_or(result.color);
    if (auto w = ParseSheetNumber(Attr(styled, "w"))) result.width = std::clamp(*w / 9525., 0., 2112.);
    if (First(styled, A, "noFill")) result.visible = false;
    ReadLineDash(styled, result.dash);
    auto* ln = First(First(owner, C, "spPr"), A, "ln");
    ReadLineDash(ln, result.dash);
    if (First(ln, A, "noFill")) result.visible = false;
    else if (auto* fill = First(ln, A, "solidFill")) {
      result.visible = true;
      result.color = color(fill, accent).value_or(result.color);
    }
    if (auto w = ParseSheetNumber(Attr(ln, "w")))
      result.width = std::clamp(*w / 9525., 0., 2112.);
    return result;
  };
  if (split_pie) {
    auto& split = result->pie_split.emplace();
    split.bar = Attr(First(bars, C, "ofPieType"), "val") == "bar";
    split.type = Attr(First(bars, C, "splitType"), "val");
    split.threshold = ParseSheetNumber(Attr(First(bars, C, "splitPos"), "val"));
    auto percent = [&](const char* key, int fallback, int low, int high) {
      auto value = Attr(First(bars, C, key), "val");
      if (value.ends_with('%')) value.pop_back();
      return Units(value, 1, fallback, low, high);
    };
    split.size = percent("secondPieSize", 75, 5, 200);
    split.gap = percent("gapWidth", 100, 0, 500);
    if (auto* custom = First(bars, C, "custSplit"))
      for (auto* point : custom->All(C, "secondPiePt")) {
        size_t index;
        if (base::StringToSizeT(point->Attr("val"), &index)) split.points.insert(index);
      }
    if (auto* lines = First(bars, C, "serLines")) split.connectors = stroke(lines, 0x808080);
  }
  if (auto* table = First(plot, C, "dTable"); table &&
      (bars->Is(C, "barChart") || bars->Is(C, "lineChart") || bars->Is(C, "areaChart"))) {
    auto shown = [&](const char* name) {
      auto* child = table->First(C, name);
      return child && child->Attr("val") != "0" && child->Attr("val") != "false";
    };
    auto& data = result->data_table.emplace(shown("showHorzBorder"), shown("showVertBorder"), shown("showOutline"), shown("showKeys"));
    data.text = text_style(table, result->text_style);
    data.border = stroke(table, 0xd9d9d9);
    if (auto* fill = First(First(table, C, "spPr"), A, "solidFill")) data.fill = color(fill, 0);
  }
  auto* price_group = (stock || (bars->Is(C, "barChart") && direction == "col")) ? First(plot, C, "stockChart") : nullptr;
  const bool stock_dates = price_group && First(plot, C, "dateAx");
  auto read_line_bars = [&](Node* group, OfficeChart::Stock& config) {
    auto* high_low = First(group, C, "hiLowLines");
    config.range_line = stroke(high_low, SK_ColorBLACK);
    config.range_line.visible &= high_low != nullptr;
    if (auto* bodies = First(group, C, "upDownBars")) {
      config.has_bodies = true;
      config.gap = Units(Attr(First(bodies, C, "gapWidth"), "val"), 1, 150, 0, 500);
      for (bool up : {false, true}) {
        auto* owner = First(bodies, C, up ? "upBars" : "downBars");
        auto* props = First(owner, C, "spPr");
        auto& body = config.bodies[up];
        body.fill = up ? SK_ColorWHITE : SK_ColorBLACK;
        if (First(props, A, "noFill")) body.fill = SK_ColorTRANSPARENT;
        else if (auto* fill = First(props, A, "solidFill")) body.fill = color(fill, 0).value_or(body.fill);
        body.outline = stroke(owner, SK_ColorBLACK);
      }
    }
  };
  if (price_group) read_line_bars(price_group, result->stock.emplace());
  auto area_fill = [&](Node* area, std::shared_ptr<const SlideGradient>& gradient) -> std::optional<uint32_t> {
    if (auto* node = First(First(area, C, "spPr"), A, "gradFill")) {
      auto fill = ReadDrawingGradient(node, [&](Node* stop) { return color(stop, 0); });
      if (!fill.stops.empty()) gradient = std::make_shared<SlideGradient>(std::move(fill));
    }
    if (auto* fill = First(First(area, C, "spPr"), A, "solidFill")) return color(fill, 0);
    return {};
  };
  if (auto* corners = First(root, C, "roundedCorners"))
    result->rounded_corners = corners->Attr("val") != "0" && corners->Attr("val") != "false";
  result->chart_fill = area_fill(root, result->chart_gradient);
  result->plot_fill = area_fill(plot, result->plot_gradient);
  if (First(First(root, C, "spPr"), A, "ln")) result->chart_border = stroke(root, 0);
  if (First(First(plot, C, "spPr"), A, "ln")) result->plot_border = stroke(plot, 0);
  result->category_axis_line = stroke(category_axis, 0x808080);
  result->value_axis_line = stroke(axis, 0x808080);
  result->category_grid_line = stroke(First(category_axis, C, "majorGridlines"), 0xd9d9d9);
  result->value_grid_line = stroke(First(axis, C, "majorGridlines"), 0xd9d9d9);
  result->category_grid = First(category_axis, C, "majorGridlines") != nullptr;
  auto minor_grid = [&](Node* axis, std::optional<OfficeChart::Stroke>& line) {
    if (auto* grid = First(axis, C, "minorGridlines")) line = stroke(grid, 0xf2f2f2);
  };
  minor_grid(axis, result->minor_value_grid[0]);
  minor_grid(category_axis, result->minor_category_grid[0]);
  auto read_format = [](Node* axis_node, std::string& code, bool& source_linked) {
    auto* format = First(axis_node, C, "numFmt");
    code = Attr(format, "formatCode");
    const auto linked = Attr(format, "sourceLinked");
    source_linked = linked != "0" && linked != "false";
  };
  read_format(axis, result->axis_format, result->source_linked);
  read_format(category_axis, result->category_format, result->category_source_linked);
  result->grid = First(axis, C, "majorGridlines") != nullptr;
  auto number = [](Node* node, const char* name) -> std::optional<double> {
    double v;
    if (base::StringToDouble(Attr(First(node, C, name), "val"), &v) && std::isfinite(v)) return v;
    return {};
  };
  auto logarithm = [&](Node* axis_node) -> std::optional<double> {
    auto base = number(First(axis_node, C, "scaling"), "logBase");
    return base && *base >= 2 && *base <= 1000 ? base : std::nullopt;
  };
  auto display = [&](Node* axis_node) {
    OfficeChart::AxisDisplay d;
    auto* deleted = First(axis_node, C, "delete");
    d.hidden = !axis_node || (deleted && deleted->Attr("val") != "0" && deleted->Attr("val") != "false");
    d.edge = Attr(First(axis_node, C, "axPos"), "val");
    if (auto* title_node = First(axis_node, C, "title")) {
      auto& item = d.title.emplace();
      auto* tx = First(title_node, C, "tx");
      item.text = ChartText(tx);
      item.source = binding(tx, true);
      auto style = result->text_style;
      if (d.edge == "l" || d.edge == "r") style.rotation = d.edge == "l" ? -90 : 90;
      item.style = text_style(title_node, std::move(style));
      item.layout = ReadManualLayout(title_node);
      if (auto* overlay = First(title_node, C, "overlay"))
        item.overlay = overlay->Attr("val") != "0" && overlay->Attr("val") != "false";
    }
    if (auto* units = First(axis_node, C, "dispUnits")) {
      static constexpr std::pair<std::string_view, double> scales[] = {
          {"hundreds", 1e2}, {"thousands", 1e3}, {"tenThousands", 1e4}, {"hundredThousands", 1e5},
          {"millions", 1e6}, {"tenMillions", 1e7}, {"hundredMillions", 1e8}, {"billions", 1e9}, {"trillions", 1e12}};
      auto builtin = Attr(First(units, C, "builtInUnit"), "val");
      auto custom = number(units, "custUnit");
      double divisor = custom.value_or(0.);
      if (divisor <= 0.)
        for (auto [name, factor] : scales) if (name == builtin) divisor = factor;
      if (divisor > 0.) d.display_unit = divisor;
      if (auto* label = First(units, C, "dispUnitsLbl"); label && divisor > 0.) {
        auto& item = d.unit_label.emplace();
        auto* tx = First(label, C, "tx");
        item.text = ChartText(tx);
        item.source = binding(tx, true);
        if (item.text.empty()) {
          UErrorCode status = U_ZERO_ERROR;
          auto formatter = icu::number::NumberFormatter::withLocale(icu::Locale::getDefault());
          auto label_text = custom ? formatter.formatDouble(d.display_unit, status).toString(status) :
              formatter.notation(icu::number::Notation::compactLong()).formatDouble(d.display_unit, status).toString(status);
          item.text = U_SUCCESS(status) ? base::i18n::UnicodeStringToString16(label_text) : base::NumberToString16(d.display_unit);
        }
        item.style = text_style(label, result->text_style);
        item.layout = ReadManualLayout(label);
      }
    }
    d.crossing = Attr(First(axis_node, C, "crosses"), "val");
    d.crosses_at = number(axis_node, "crossesAt");
    d.labels = Attr(First(axis_node, C, "tickLblPos"), "val");
    d.label_alignment = Attr(First(axis_node, C, "lblAlgn"), "val");
    if (axis_node && (axis_node->Is(C, "catAx") || axis_node->Is(C, "dateAx"))) {
      d.label_offset_percent = 100;
      auto value = Attr(First(axis_node, C, "lblOffset"), "val");
      if (value.ends_with('%')) value.pop_back();
      double percent;
      if (base::StringToDouble(value, &percent) && percent >= 0 && percent <= 1000)
        d.label_offset_percent = percent;
    }
    unsigned interval;
    if (base::StringToUint(Attr(First(axis_node, C, "tickLblSkip"), "val"), &interval) && interval) {
      d.explicit_label_interval = true;
      d.label_interval = interval;
    }
    if (base::StringToUint(Attr(First(axis_node, C, "tickMarkSkip"), "val"), &interval) && interval)
      d.tick_interval = interval;
    return d;
  };
  result->value_display = display(axis);
  result->category_display = display(category_axis);
  auto apply_label = [&](Node* node, OfficeChart::DataLabel label) {
    if (!node) return label;
    for (auto [name, flag] : {std::pair{"showVal", &label.value}, {"showCatName", &label.category},
                              {"showSerName", &label.series}, {"showPercent", &label.percent}, {"showBubbleSize", &label.bubble_size}, {"showLeaderLines", &label.show_leader_lines}, {"showLegendKey", &label.legend_key}, {"delete", &label.deleted}}) {
      if (auto* setting = node->First(C, name))
        *flag = setting->Attr("val") != "0" && setting->Attr("val") != "false";
    }
    if (auto* setting = LabelExtension(node, "showDataLabelsRange"))
      label.show_range = setting->Attr("val") != "0" && setting->Attr("val") != "false";
    if (auto* lines = node->First(C, "leaderLines"))
      label.leader_line = stroke(lines, 0x808080, &label.leader_line);
    if (auto layout = ReadManualLayout(node)) label.layout = layout;
    if (auto* tx = node->First(C, "tx")) {
      label.range_fields.clear();
      if (label.style && !tx->First(C, "rich")) label.style->runs.reset();
      label.custom_text = ChartText(tx, &label.range_fields);
      label.text_source = binding(tx, true);
    }
    if (node->First(C, "txPr") || First(node->First(C, "tx"), C, "rich"))
      label.style = text_style(node, label.style.value_or(result->text_style));
    if (auto* sp = node->First(C, "spPr")) {
      if (sp->First(A, "noFill")) label.fill.reset();
      if (auto* fill = sp->First(A, "solidFill")) label.fill = color(fill, 0);
    }
    if (auto* sep = node->First(C, "separator")) label.separator = base::UTF8ToUTF16(Value(sep));
    if (node->First(C, "numFmt")) read_format(node, label.format, label.source_linked);
    if (auto* pos = node->First(C, "dLblPos")) label.position = pos->Attr("val");
    return label;
  };
  result->log_base = logarithm(axis);
  result->minimum = number(First(axis, C, "scaling"), "min");
  result->maximum = number(First(axis, C, "scaling"), "max");
  result->major_unit = number(axis, "majorUnit");
  result->minor_unit = number(axis, "minorUnit");
  std::vector<Node*> groups{bars};
  size_t series_count = 0, last_style_index = 0;
  for (const auto& child : plot->children) {
    auto series = child->All(C, "ser");
    series_count += series.size();
    if (chart_style || external_colors || external_style) for (auto* ser : series) {
      unsigned index;
      if (base::StringToUint(Attr(ser->First(C, "idx"), "val"), &index))
        last_style_index = std::max(last_style_index, size_t(index));
    }
    if (!stock && !radar && !scatter && !pie && child.get() != bars &&
        (child.get() == price_group || child->Is(C, "lineChart") || child->Is(C, "barChart") || child->Is(C, "areaChart") || child->Is(C, "scatterChart"))) groups.push_back(child.get());
  }
  if (!stock && std::ranges::any_of(groups, [&](const Node* group) { return group->Local() != bars->Local(); }))
    result->chart_type = "combination";
  constexpr std::array<uint32_t, 6> palette{0x4472c4, 0xed7d31, 0xa5a5a5, 0xffc000, 0x5b9bd5, 0x70ad47};
  const int family = chart_style ? (chart_style - 1) % 8 : 1;
  std::array<SkColor, 6> colors;
  if (!family) {
    Node scheme_fill{"a:solidFill", "http://schemas.openxmlformats.org/drawingml/2006/main"};
    auto* dark = scheme_fill.Add("schemeClr");
    dark->SetAttr("val", "dk1");
    const auto dark_color = color(&scheme_fill, 0).value_or(SK_ColorBLACK);
    constexpr std::array<int, 6> tints{88500, 55000, 78000, 92500, 70000, 30000};
    for (size_t i = 0; i < colors.size(); ++i) {
      int amount = chart_style == 41 && i == 0 ? 5000 : chart_style == 41 && i == 3 ? 15000 : tints[i];
      colors[i] = MixDrawingColor(dark_color, true, amount / 100000.f);
    }
  } else {
    for (size_t i = 0; i < colors.size(); ++i)
      colors[i] = color(nullptr, i).value_or(SK_ColorBLACK | palette[i]);
  }
  std::vector<uint32_t> color_cycle;
  std::vector<Node*> variations;
  if (external_colors) for (const auto& child : external_colors->children) {
    if (child->uri == style_ns && child->Local() == "variation") variations.push_back(child.get());
    if (Namespace(child->uri) != A) continue;
    Node wrapper;
    wrapper.uri = child->uri;
    wrapper.name = "solidFill";
    wrapper.Insert(child->Clone());
    if (auto rgb = color(&wrapper, color_cycle.size() % 6)) color_cycle.push_back(*rgb);
  }
  auto default_color = [&](size_t index, size_t last_index) {
    const size_t cycle = family < 2 ? colors.size() : 1;
    const SkColor base_color = colors[family < 2 ? index % cycle : size_t(family - 2)];
    if (!chart_style || last_index < cycle) return base_color;
    const double fade = 1.4 * (double(index / cycle) + 1) / (double(last_index / cycle) + 2) - .7;
    return MixDrawingColor(base_color, fade > 0, 1 - std::abs(fade));
  };
  const auto method = Attr(external_colors, "meth");
  auto series_color = [&](size_t index, size_t last_index) {
    auto* point_style = style_child(external_style, "dataPoint");
    auto* fill = First(style_child(point_style, "spPr"), A, "solidFill");
    if (!fill) fill = style_child(point_style, "fillRef");
    auto* style_color = style_child(fill, "styleClr");
    unsigned explicit_index;
    if (base::StringToUint(Attr(style_color, "val"), &explicit_index)) index = explicit_index;
    SkColor rgb = default_color(index, last_index);
    if (!color_cycle.empty()) {
      const size_t selected = method.starts_with("withinLinear") ? 0 : index;
      rgb = color_cycle[selected % color_cycle.size()];
      if (!variations.empty()) rgb = ApplyDrawingColorTransforms(variations[(selected / color_cycle.size()) % variations.size()], rgb);
      if (last_index && (method.starts_with("withinLinear") || method.starts_with("acrossLinear"))) {
        double fade = (double(std::min(index,last_index)) / last_index - .5) * (method.ends_with("Reversed") ? -1.4 : 1.4);
        rgb = MixDrawingColor(rgb, fade > 0, 1 - std::abs(fade));
      }
    }
    if (style_color) return ApplyDrawingColorTransforms(style_color, rgb);
    return fill ? color(fill, index % 6).value_or(rgb) : rgb;
  };
  if (result->surface) for (size_t i = 0; i < colors.size(); ++i)
    result->surface->palette[i] = series_color(i, colors.size()-1);
  size_t total = 0;
  bool has_categories = false;
  for (auto* group : groups) {
    const bool xy = group->Is(C, "scatterChart") || group->Is(C, "bubbleChart");
    const bool prices = group == price_group;
    const bool line_group = line3d || surface || prices || radar || xy || group->Is(C, "lineChart");
    const auto scatter_style = Attr(First(group, C, "scatterStyle"), "val");
    auto [group_category, value_axis] = axis_pair(group, xy);
    if (xy && (!group_category || !value_axis || group_category == value_axis)) continue;
    const bool secondary = value_axis && axis && value_axis != axis;
    if (xy) {
      auto& config = result->scatter_axes[secondary].emplace();
      auto* scaling = First(group_category, C, "scaling");
      config.minimum = number(scaling, "min");
      config.maximum = number(scaling, "max");
      config.log_base = logarithm(group_category);
      config.major_unit = number(group_category, "majorUnit");
      config.minor_unit = number(group_category, "minorUnit");
      config.minor_tick = tick(group_category, "minorTickMark");
      config.reversed = reversed(group_category);
      config.shares_categories = !group_category->Is(C, "valAx");
      config.format = Attr(First(group_category, C, "numFmt"), "formatCode");
    }
    if (secondary && !result->secondary_axis) {
      auto* second_category = group_category;
      result->secondary_category_display = display(second_category);
      if (second_category == category_axis) {
        result->secondary_category_display.title.reset();
        result->secondary_category_display.unit_label.reset();
      }
      result->secondary_reverse_categories = reversed(second_category);
      result->secondary_value_display = display(value_axis);
      // A shared category axis can cross the primary value axis even in a
      // secondary plot group. Resolve positions in the referenced axis units.
      auto bind_crossing = [&](OfficeChart::AxisDisplay& display, Node* owner, Node* primary, Node* secondary) {
        if (auto* target = crossed_axis(owner)) {
          if (target == primary) display.crosses_secondary = false;
          else if (target == secondary) display.crosses_secondary = true;
        }
      };
      bind_crossing(result->category_display, category_axis, axis, value_axis);
      bind_crossing(result->secondary_category_display, second_category, axis, value_axis);
      bind_crossing(result->value_display, axis, category_axis, second_category);
      bind_crossing(result->secondary_value_display, value_axis, category_axis, second_category);
      auto& second = result->secondary_axis.emplace();
      second.line = stroke(value_axis, 0x808080);
      second.category_line = stroke(second_category, 0x808080);
      second.tick = tick(value_axis);
      second.category_tick = tick(second_category);
      second.style = text_style(value_axis, result->text_style);
      second.category_style = text_style(second_category, result->text_style);
      auto* value_grid = First(value_axis, C, "majorGridlines");
      auto* category_grid = First(second_category, C, "majorGridlines");
      second.value_grid = stroke(value_grid, 0xd9d9d9);
      second.category_grid = stroke(category_grid, 0xd9d9d9);
      second.value_grid.visible &= value_grid != nullptr;
      second.category_grid.visible &= category_grid != nullptr;
      minor_grid(value_axis, result->minor_value_grid[1]);
      minor_grid(second_category, result->minor_category_grid[1]);
      second.minimum = number(First(value_axis, C, "scaling"), "min");
      second.maximum = number(First(value_axis, C, "scaling"), "max");
      second.major_unit = number(value_axis, "majorUnit");
      second.minor_unit = number(value_axis, "minorUnit");
      second.minor_tick = tick(value_axis, "minorTickMark");
      second.log_base = logarithm(value_axis);
      second.reversed = reversed(value_axis);
      read_format(value_axis, second.format, second.source_linked);
    }
    auto* automatic = First(group_category, C, "auto");
    const bool date_axis_element = group_category && group_category->Is(C, "dateAx");
    const bool infer_dates = !xy && automatic && (date_axis_element || group_category->Is(C, "catAx")) &&
        automatic->Attr("val") != "0" && automatic->Attr("val") != "false";
    if (!xy && (date_axis_element || infer_dates)) {
      auto& date = (infer_dates ? result->automatic_date_axes : result->date_axes)[secondary].emplace();
      read_format(group_category, date.format, date.source_linked);
      auto unit = [](std::string_view text) {
        using Date = OfficeChart::DateAxis;
        return text == "years" ? Date::kYears : text == "months" ? Date::kMonths : Date::kDays;
      };
      auto base_unit = Attr(First(group_category, C, "baseTimeUnit"), "val");
      auto major_unit = Attr(First(group_category, C, "majorTimeUnit"), "val");
      date.automatic_base = base_unit.empty();
      date.automatic_major = major_unit.empty();
      const auto minor_unit = Attr(First(group_category, C, "minorTimeUnit"), "val");
      if (!minor_unit.empty()) date.minor = unit(minor_unit);
      date.minor_step = number(group_category, "minorUnit");
      date.base = unit(base_unit);
      date.major = major_unit.empty() ? date.base : unit(major_unit);
      date.step = number(group_category, "majorUnit");
      if (date.step && *date.step <= 0) date.step.reset();
      date.minimum = number(First(group_category, C, "scaling"), "min");
      date.maximum = number(First(group_category, C, "scaling"), "max");
      if (infer_dates && date_axis_element) result->date_axes[secondary] = date;
    }
    const auto mode = Attr(First(group, C, "grouping"), "val");
    using Grouping = OfficeChart::Grouping;
    const auto stack = mode == "percentStacked" ? Grouping::kPercentStacked :
        mode == "stacked" ? Grouping::kStacked : Grouping::kClustered;
    const size_t group_id = result->groups.size();
    result->groups.push_back({Attr(First(group_category, C, "axId"), "val"),
        Attr(First(value_axis, C, "axId"), "val"), line_group, secondary, stack,
        Units(Attr(First(group, C, "gapWidth"), "val"), 1, 150, 0, 500),
        Units(Attr(First(group, C, "overlap"), "val"), 1, stack == Grouping::kClustered ? 0 : 100, -100, 100), group->Is(C, "areaChart") || group->Is(C, "area3DChart"), xy});
    if (group->Is(C, "lineChart") && (group->First(C, "hiLowLines") || group->First(C, "upDownBars")))
      read_line_bars(group, result->groups.back().line_bars.emplace());
    if (group->Is(C, "lineChart") || group->Is(C, "areaChart")) {
      if (auto* lines = group->First(C, "dropLines"))
        result->groups.back().drop_lines = stroke(lines, SK_ColorBLACK);
    }
    auto series = group->All(C, "ser");
    std::stable_sort(series.begin(), series.end(), [](Node* a, Node* b) {
      return Units(Attr(a->First(C, "order"), "val"), 1, 0, 0, INT_MAX) <
             Units(Attr(b->First(C, "order"), "val"), 1, 0, 0, INT_MAX);
    });
    if (prices && series.size() != 3 && series.size() != 4) return {};
    size_t stock_slot = series.size() == 4 ? 0 : 1;
    for (auto* ser : series) {
      const auto role = prices ? std::optional(static_cast<OfficeChart::StockPrice>(stock_slot++)) : std::nullopt;
      if (pie && !doughnut && !result->series.empty()) break;
      auto* value_node = ser->First(C, xy ? "yVal" : "val");
      auto values = ChartPoints(value_node);
      auto value_source = binding(value_node);
      size_t count = values.size();
      if (value_source) {
        const auto& range = value_source->cells;
        count = std::max(count, size_t(1 + range.last.row - range.first.row + range.last.column - range.first.column));
      }
      if (!count) continue;
      auto category_source = binding(ser->First(C, "cat"));
      OfficeChart::Reference levels_source;
      bool levels_vertical = true;
      if (auto* ref = First(ser->First(C, "cat"), C, "multiLvlStrRef"); ref && category_source) {
        levels_source = category_source;
        levels_vertical = *VerticalCategoryLevels(ref, *category_source, *model.doc);
        auto& leaf = category_source->cells;
        if (levels_vertical) leaf.first.column = leaf.last.column;
        else leaf.first.row = leaf.last.row;
      }
      auto name_source = binding(ser->First(C, "tx"), true);
      if (category_source) {
        const auto& range = category_source->cells;
        count = std::max(count, size_t(1 + range.last.row - range.first.row + range.last.column - range.first.column));
      }
      total += count;
      if (total > 65536) return {};
      auto& item = result->series.emplace_back();
      item.plot_group = group_id;
      if (group->Is(C, "bar3DChart")) {
        auto* shape = ser->First(C, "shape");
        if (!shape) shape = group->First(C, "shape");
        const auto type = Attr(shape, "val");
        if (type == "cylinder") item.bar_shape = OfficeChart::Series::BarShape::kCylinder;
        else if (type == "cone") item.bar_shape = OfficeChart::Series::BarShape::kCone;
      }
      item.stock_price = role;
      if (auto* range = LabelExtension(ser, "datalabelsRange")) {
        item.label_range = binding(range);
        if (auto* cache = range->First(Ns::kChart2012, "dlblRangeCache")) {
          for (auto* pt : cache->All(C, "pt")) {
            size_t index;
            if (base::StringToSizeT(pt->Attr("idx"), &index) && index < count)
              item.range_labels.emplace(index, DecodeSheetString(Value(pt->First(C, "v"))));
          }
        }
      }
      auto* group_labels = group->First(C, "dLbls");
      auto* series_labels = ser->First(C, "dLbls");
      item.labels = apply_label(series_labels, apply_label(group_labels, {}));
      for (auto* parent : {group_labels, series_labels}) {
        if (!parent) continue;
        for (auto* point : parent->All(C, "dLbl")) {
          size_t index;
          if (!base::StringToSizeT(Attr(First(point, C, "idx"), "val"), &index) || index >= count) continue;
          auto it = item.point_labels.try_emplace(index, item.labels).first;
          it->second = apply_label(point, it->second);
          auto* image = First(First(First(point, C, "spPr"), A, "blipFill"), A, "blip");
          auto link = chart_links.find(Attr(image, "embed", Ns::kOfficeRel));
          if (link != chart_links.end() && !link->second.external && link->second.Is("image")) {
            if (auto* extensions = point->First(C, "extLst")) for (auto* ext : extensions->All(C, "ext")) {
              for (const auto& marker : ext->children) {
                if (marker->uri != "urn:croffice:chart:category-icon:1" || marker->Local() != "icon") continue;
                it->second.icon_part = link->second.target;
                it->second.icon_source = marker->Attr("source");
                if (it->second.icon_source.starts_with("image:")) it->second.icon_source = "image:" + link->second.target;
              }
            }
          }
        }
      }
      if (bubble) {
        auto* sizes = ser->First(C, "bubbleSize");
        item.bubble_source = binding(sizes);
        for (const auto& v : ChartPoints(sizes)) item.bubble_sizes.push_back(ParseSheetNumber(v));
      }
      if (xy) {
        auto* xs = ser->First(C, "xVal");
        item.x_source = binding(xs);
        if (xs) {
          for (const auto& v : ChartPoints(xs)) item.x_values.push_back(ParseSheetNumber(v));
        } else {
          for (size_t i = 0; i < count; ++i) item.x_values.emplace_back(i + 1);
        }
        if (result->scatter_axes[secondary]->format.empty()) {
          auto* ref = First(xs, C, "numRef");
          auto* cache = ref ? First(ref, C, "numCache") : First(xs, C, "numLit");
          result->scatter_axes[secondary]->format = Value(First(cache, C, "formatCode"));
        }
      }
      item.value_source = value_source;
      item.category_source = category_source;
      item.name_source = name_source;
      auto* value_ref = First(value_node, C, "numRef");
      if (!result->embedded_workbook.empty()) {
        item.embedded_value_formula = Value(First(value_ref, C, "f"));
        auto* category = ser->First(C, "cat");
        auto* categories_ref = First(category, C, "strRef");
        if (!categories_ref) categories_ref = First(category, C, "numRef");
        item.embedded_category_formula = Value(First(categories_ref, C, "f"));
        item.embedded_name_formula = Value(First(First(ser->First(C, "tx"), C, "strRef"), C, "f"));
      }
      auto* cache = value_ref ? First(value_ref, C, "numCache") : First(value_node, C, "numLit");
      item.literal_values = !value_ref && First(value_node, C, "numLit");
      item.source_format = Value(First(cache, C, "formatCode"));
      if (secondary && result->secondary_axis->source_linked && result->secondary_axis->format.empty())
        result->secondary_axis->format = item.source_format;
      size_t color_index = result->series.size() - 1;
      unsigned series_id;
      if (base::StringToUint(Attr(ser->First(C, "idx"), "val"), &series_id)) {
        item.series_id = series_id;
        if (chart_style || external_colors || external_style) color_index = series_id;
      }
      const auto accent = color_index % colors.size();
      auto* props = ser->First(C, "spPr");
      if (line_group) {
        if (auto* shadow = First(First(props, A, "effectLst"), A, "outerShdw"))
          item.shadow = ReadDrawingShadow(shadow, color(shadow, accent));
      }
      auto* fill = First(line_group && !bubble && result->radar != OfficeChart::Radar::kFilled ? First(props, A, "ln") : props, A, "solidFill");
      if (line3d && First(props, A, "solidFill")) fill = First(props, A, "solidFill");
      item.rgb = series_color(color_index, std::max(last_style_index, series_count - 1));
      const bool no_fill = First(props, A, "noFill") && (group->Is(C, "barChart") || line3d || three_d || pie || bubble);
      if ((group->Is(C, "barChart") || line3d || three_d) && First(props, A, "ln"))
        item.bar_outline = stroke(ser, item.rgb, nullptr, accent);
      if (auto* node = First(props, A, "gradFill")) {
        auto gradient = ReadDrawingGradient(node, [&](Node* stop) { return color(stop, accent); });
        if (!gradient.stops.empty()) {
          item.rgb = gradient.stops.front().second;
          item.gradient = std::make_shared<SlideGradient>(std::move(gradient));
        }
      }
      auto pattern_fill = [&](Node* node, size_t slot) -> std::optional<WordShading> {
        if (!node) return {};
        auto* fg = First(node, A, "fgClr");
        auto* bg = First(node, A, "bgClr");
        return DrawingPattern(node->Attr("prst"), fg ? color(fg, slot).value_or(SK_ColorBLACK) : SK_ColorBLACK,
            bg ? color(bg, slot).value_or(SK_ColorWHITE) : SK_ColorWHITE);
      };
      if (auto pattern = pattern_fill(First(props, A, "pattFill"), accent)) {
        item.rgb = pattern->foreground;
        item.pattern = std::make_shared<WordShading>(*pattern);
      }
      using FillSource = OfficeChart::Series::FillSource;
      auto exact_alpha = [](Node* solid) -> std::optional<double> {
        if (!solid) return {};
        for (const auto& node : solid->children) {
          std::optional<double> alpha;
          for (const auto& item : node->children) {
            if (item->Is(A, "alpha")) alpha = DrawingPercent(item->Attr("val"), 1., 0., 1.);
            else if (item->Is(A, "alphaMod") || item->Is(A, "alphaOff")) alpha.reset();
          }
          if (alpha) return alpha;
        }
        return {};
      };
      item.fill_alpha = exact_alpha(fill);
      if (no_fill) item.fill_source = FillSource::kNone;
      else if (auto* theme = First(fill, A, "schemeClr")) {
        item.fill_source = FillSource::kTheme;
        item.fill_theme = theme->Attr("val");
      } else if (First(fill, A, "srgbClr")) item.fill_source = FillSource::kRgb;
      else if (fill || First(props, A, "gradFill") || First(props, A, "pattFill") || First(props, A, "blipFill") || First(props, A, "grpFill"))
        item.fill_source = FillSource::kOther;
      if (no_fill) item.rgb = item.negative_fill = SK_ColorTRANSPARENT;
      else if (fill) item.rgb = color(fill, accent).value_or(item.rgb);
      if (!radar && !pie) for (auto* error : ser->All(C, "errBars")) {
        const auto type = Attr(First(error, C, "errValType"), "val");
        const auto side = Attr(First(error, C, "errBarType"), "val");
        const auto amount = number(error, "val");
        if ((type == "stdDev" && amount && *amount < 0) ||
            (type != "cust" && type != "stdDev" && type != "stdErr" &&
             ((type != "fixedVal" && type != "percentage") || !amount || *amount < 0)) ||
            (side != "both" && side != "plus" && side != "minus")) continue;
        auto* no_cap = First(error, C, "noEndCap");
        const bool caps = !no_cap || no_cap->Attr("val") == "0" || no_cap->Attr("val") == "false";
        item.error_bars.push_back({xy && Attr(First(error, C, "errDir"), "val") == "x",
            type == "percentage", side != "minus", side != "plus", caps, amount.value_or(1), stroke(error, SK_ColorBLACK), type == "cust", {}, {}});
        auto& bar = item.error_bars.back();
        using Statistic = OfficeChart::Series::ErrorBar::Statistic;
        if (type == "stdDev") bar.statistic = Statistic::kDeviation;
        if (type == "stdErr") bar.statistic = Statistic::kStandardError;
        if (bar.custom) {
          auto read_side = [&](const char* tag, auto& direction) {
            auto* node = error->First(C, tag);
            direction.source = binding(node);
            for (const auto& value : ChartPoints(node)) direction.values.push_back(ParseSheetNumber(value));
          };
          if (bar.plus) read_side("plus", bar.positive);
          if (bar.minus) read_side("minus", bar.negative);
        }
      }
      if (!radar && !pie && stack == Grouping::kClustered) {
        for (auto* entry : ser->All(C, "trendline")) {
          const auto kind = Attr(First(entry, C, "trendlineType"), "val");
          using Curve = OfficeChart::Series::Trendline::Curve;
          Curve curve = Curve::kPolynomial;
          if (kind == "exp") curve = Curve::kExponential;
          else if (kind == "log") curve = Curve::kLogarithmic;
          else if (kind == "power") curve = Curve::kPower;
          else if (kind != "linear" && kind != "movingAvg" && kind != "poly") continue;
          int order = 1;
          if (kind == "poly" && (!base::StringToInt(Attr(First(entry, C, "order"), "val"), &order) || order < 2 || order > 6)) continue;
          auto& trend = item.trendlines.emplace_back();
          trend.order = order;
          trend.curve = curve;
          if (kind == "movingAvg") trend.period = Units(Attr(First(entry, C, "period"), "val"), 1, 2, 2, 255);
          else {
            if (curve == Curve::kPolynomial || curve == Curve::kExponential) trend.intercept = number(entry, "intercept");
            trend.forward = std::max(0., number(entry, "forward").value_or(0));
            trend.backward = std::max(0., number(entry, "backward").value_or(0));
            auto enabled = [&](const char* name) {
              auto* flag = entry->First(C, name);
              return flag && flag->Attr("val") != "0" && flag->Attr("val") != "false";
            };
            trend.equation = enabled("dispEq");
            trend.r_squared = enabled("dispRSqr");
          }
          auto* label = entry->First(C, "trendlineLbl");
          trend.label_format = Attr(First(label, C, "numFmt"), "formatCode");
          trend.label_layout = ReadManualLayout(label);
          auto* tx = First(label, C, "tx");
          if (tx) {
            trend.label_text = ChartText(tx);
            trend.label_source = binding(tx, true);
          }
          if (First(label, C, "txPr") || First(tx, C, "rich"))
            trend.label_style = text_style(label, result->text_style);
          trend.line = stroke(entry, item.rgb);
        }
      }
      if ((group->Is(C, "areaChart") || group->Is(C, "area3DChart") || result->radar == OfficeChart::Radar::kFilled) && First(props, A, "noFill")) item.rgb = SK_ColorTRANSPARENT;
      if (bubble || three_d || group->Is(C, "barChart")) {
        auto invert = [](Node* parent) -> std::optional<bool> {
          auto* flag = parent->First(C, "invertIfNegative");
          if (!flag) return {};
          auto value = flag->Attr("val");
          return value.empty() || value == "1" || value == "true";
        };
        item.invert_negative = invert(ser).value_or(false);
        if (auto* vary = group->First(C, "varyColors"); series_count == 1 && vary &&
            vary->Attr("val") != "0" && vary->Attr("val") != "false") {
          for (size_t i = 0; i < count; ++i) {
            item.slice_colors.push_back(fill || item.gradient || item.pattern || no_fill ? item.rgb : series_color(i, count - 1));
          }
        }
        if (auto* extensions = ser->First(C, "extLst")) {
          for (auto* ext : extensions->All(C, "ext")) {
            auto* format = ext->First(Ns::kChart2010, "invertSolidFillFmt");
            auto* solid = First(First(format, Ns::kChart2010, "spPr"), A, "solidFill");
            if (solid) item.negative_fill = color(solid, accent).value_or(item.negative_fill);
          }
        }
        for (auto* point : ser->All(C, "dPt")) {
          size_t index;
          if (!base::StringToSizeT(Attr(First(point, C, "idx"), "val"), &index) || index >= count) continue;
          OfficeChart::Series::BarPoint style;
          style.invert = invert(point);
          auto* point_props = First(point, C, "spPr");
          if (First(point_props, A, "noFill")) style.fill = SK_ColorTRANSPARENT;
          else if (auto* solid = First(point_props, A, "solidFill"))
            style.fill = color(solid, accent);
          if (!bubble && First(point_props, A, "ln"))
            style.outline = stroke(point, colors[accent], item.bar_outline ? &*item.bar_outline : nullptr, accent);
          if (style.fill || style.outline || style.invert.has_value()) item.bar_points[index] = style;
        }
      }
      for (auto* point : ser->All(C, "dPt")) {
        size_t index;
        if (!base::StringToSizeT(Attr(First(point, C, "idx"), "val"), &index) || index >= count) continue;
        auto* point_props = First(point, C, "spPr");
        if (!point_props) continue;
        auto* solid = First(point_props, A, "solidFill");
        auto kind = FillSource::kOther;
        if (First(point_props, A, "noFill")) kind = FillSource::kNone;
        else if (First(solid, A, "schemeClr")) kind = FillSource::kTheme;
        else if (solid) kind = FillSource::kRgb;
        else if (!First(point_props, A, "gradFill") && !First(point_props, A, "pattFill") &&
                 !First(point_props, A, "blipFill") && !First(point_props, A, "grpFill")) continue;
        if (auto* node = First(point_props, A, "gradFill")) {
          auto gradient = ReadDrawingGradient(node, [&](Node* stop) { return color(stop, pie ? index % std::size(palette) : accent); }, First(props, A, "gradFill"));
          if (!gradient.stops.empty()) item.bar_points[index].gradient = std::make_shared<SlideGradient>(std::move(gradient));
        }
        if (auto* pattern = First(point_props, A, "pattFill"); pattern && kind == FillSource::kOther) {
          const size_t slot = pie ? index % std::size(palette) : accent;
          auto shading = pattern_fill(pattern, slot);
          if (shading) item.bar_points[index].pattern = std::move(shading);
        }
        item.point_paints.emplace(index, OfficeChart::Series::PaintSource{kind, exact_alpha(solid)});
      }
      if (pie) {
        auto explosion = [](Node* owner, unsigned fallback) {
          unsigned value;
          return base::StringToUint(Attr(First(owner, C, "explosion"), "val"), &value) ?
              std::min(value, 2147483647u) : fallback;
        };
        const unsigned series_offset = explosion(ser, 0);
        item.slice_explosion.assign(count, series_offset);
        const auto vary = Attr(First(group, C, "varyColors"), "val");
        for (size_t i = 0; i < count; ++i) {
          item.slice_colors.push_back(fill || item.gradient || item.pattern || no_fill || vary == "0" || vary == "false" ? item.rgb : series_color(i, count - 1));
        }
        for (auto* point : ser->All(C, "dPt")) {
          size_t index;
          if (!base::StringToSizeT(Attr(First(point, C, "idx"), "val"), &index) || index >= count) continue;
          auto* point_props = First(point, C, "spPr");
          item.slice_explosion[index] = explosion(point, series_offset);
          if (const auto style = item.bar_points.find(index); style != item.bar_points.end() && style->second.gradient)
            item.slice_colors[index] = style->second.gradient->stops.front().second;
          if (const auto* pattern = item.PointPattern(index)) item.slice_colors[index] = pattern->foreground;
          if (First(point_props, A, "noFill")) item.slice_colors[index] = SK_ColorTRANSPARENT;
          else if (auto* solid = First(point_props, A, "solidFill"))
            item.slice_colors[index] = color(solid, index % std::size(palette)).value_or(item.slice_colors[index]);
          if (First(point_props, A, "noFill") || First(point_props, A, "solidFill"))
            item.bar_points[index].fill = item.slice_colors[index];
        }
      }
      auto width = [](Node* outline, float fallback) {
        auto emu = ParseSheetNumber(Attr(outline, "w"));
        return emu ? static_cast<float>(std::clamp(*emu / 9525., 0., 2112.)) : fallback;
      };
      auto* outline = First(props, A, "ln");
      if (outline && result->radar == OfficeChart::Radar::kFilled)
        item.radar_outline = color(First(outline, A, "solidFill"), accent).value_or(item.rgb);
      ReadLineDash(outline, item.line_dash);
      item.line_width = width(outline, 1);
      item.smooth = scatter_style == "smooth" || scatter_style == "smoothMarker";
      if (line_group) {
        auto* smooth = ser->First(C, "smooth");
        if (!smooth && !xy) smooth = group->First(C, "smooth");
        if (smooth) item.smooth = smooth->Attr("val") != "0" && smooth->Attr("val") != "false";
      }
      item.draw_line = (!prices || outline) && !First(outline, A, "noFill") &&
          (!xy || scatter_style == "line" || scatter_style == "lineMarker" ||
           scatter_style == "smooth" || scatter_style == "smoothMarker" || outline);
      auto* marker = ser->First(C, "marker");
      auto symbol = Attr(First(marker, C, "symbol"), "val");
      item.marker = symbol.empty() ? (xy ? scatter_style == "marker" || scatter_style == "lineMarker" ||
          scatter_style == "smoothMarker" : Attr(First(group, C, "marker"), "val") == "1") : symbol != "none";
      if (radar && symbol.empty()) item.marker = result->radar == OfficeChart::Radar::kMarker;
      if (prices && !marker && !result->stock->has_bodies && role == OfficeChart::StockPrice::kClose) {
        item.marker = true;
        symbol = "dash";
      }
      item.marker_symbol = symbol;
      auto* marker_props = bubble ? props : First(marker, C, "spPr");
      auto* marker_outline = First(marker_props, A, "ln");
      auto marker_color = [&](Node* parent) {
        auto* solid = First(parent, A, "solidFill");
        return solid ? color(solid, accent).value_or(item.rgb) : item.rgb;
      };
      item.marker_fill = marker_color(marker_props);
      item.marker_outline = marker_color(marker_outline);
      item.marker_filled = !First(marker_props, A, "noFill");
      item.marker_outlined = marker_outline && !First(marker_outline, A, "noFill");
      item.marker_outline_width = width(marker_outline, 1);
      item.marker_size = Units(Attr(First(marker, C, "size"), "val"), .75, 6, 2, 96);
      auto* tx = ser->First(C, "tx");
      auto names = ChartPoints(tx);
      item.name = base::UTF8ToUTF16(names.empty() ? Value(First(tx, C, "v")) : names.front());
      auto* categories = ser->First(C, "cat");
      has_categories |= categories != nullptr;
      auto* hide_levels = First(group_category, C, "noMultiLvlLbl");
      auto& category_groups = result->category_groups[secondary];
      const bool show_levels = !hide_levels || hide_levels->Attr("val") == "0" || hide_levels->Attr("val") == "false";
      if (show_levels) item.category_levels_source = levels_source;
      item.levels_vertical = levels_vertical;
      auto labels = ChartPoints(categories, category_groups.empty() && show_levels ? &category_groups : nullptr);
      if (!xy) result->category_axis_count = std::max({result->category_axis_count, labels.size(), count});
      result->categories.resize(std::max({labels.size(), count, result->categories.size()}));
      auto* category_ref = First(categories, C, "numRef");
      auto* numeric_categories = category_ref ? First(category_ref, C, "numCache") : First(categories, C, "numLit");
      if (infer_dates && numeric_categories && !result->date_axes[secondary]) {
        auto code = Value(First(numeric_categories, C, "formatCode"));
        if (OfficeDocument::IsCalendarFormat(code))
          result->date_axes[secondary] = result->automatic_date_axes[secondary];
      }
      if (infer_dates) item.x_source = category_source;
      if (!xy && (result->date_axes[secondary] || (stock_dates && (prices || group == bars)))) {
        item.x_source = category_source;
        for (const auto& text : labels) {
          auto serial = ParseSheetNumber(text);
          item.x_values.push_back(serial || infer_dates ? serial : ExcelDateSerial(text, result->date1904));
        }
      }
      auto& date_axis = result->date_axes[secondary];
      auto category_code = date_axis ? date_axis->format : result->category_format;
      if (numeric_categories && (date_axis ? date_axis->source_linked : result->category_source_linked)) {
        auto source_code = Value(First(numeric_categories, C, "formatCode"));
        if (!source_code.empty()) {
          category_code = source_code;
          if (date_axis && (date_axis->format.empty() || date_axis->format == "General")) date_axis->format = source_code;
        }
      }
      for (size_t j = 0; j < labels.size(); ++j) {
        if (!result->categories[j].empty()) continue;
        double numeric;
        if (numeric_categories && base::StringToDouble(labels[j], &numeric) && std::isfinite(numeric)) {
          auto formatted = OfficeDocument::FormatNumberCode(numeric, category_code, result->date1904);
          if (formatted) { result->categories[j] = std::move(*formatted); continue; }
        }
        result->categories[j] = base::UTF8ToUTF16(labels[j]);
      }
      for (const auto& text : values) {
        double v;
        const bool valid_number = base::StringToDouble(text, &v) && std::isfinite(v);
        if (!valid_number && !text.empty()) {
          if (result->na_as_blank && text == "#N/A") item.cached_na_blanks.insert(item.values.size());
          else item.nonnumeric.insert(item.values.size());
        }
        item.values.push_back(valid_number ? std::optional(v) : std::nullopt);
      }
    }
  }
  if (price_group && (result->date_axes[0] || result->date_axes[1])) {
    // Prefer the price group's own dates. Volume sometimes carries the only category cache.
    const OfficeChart::Series* price_dates = nullptr;
    const OfficeChart::Series* volume_dates = nullptr;
    for (const auto& series : result->series) {
      if (!series.x_source && series.x_values.empty()) continue;
      if (series.stock_price && !price_dates) price_dates = &series;
      if (series.plot_group == 0 && !volume_dates) volume_dates = &series;
    }
    for (auto& series : result->series) {
      if (series.x_source || !series.x_values.empty() || !result->date_axes[result->groups[series.plot_group].secondary]) continue;
      const auto* dates = series.stock_price ? price_dates : volume_dates;
      if (!dates) dates = series.stock_price ? volume_dates : price_dates;
      if (dates && (series.stock_price || !series.plot_group)) {
        series.x_source = dates->x_source;
        series.x_values = dates->x_values;
      }
    }
  }
  if (result->automatic_title && result->series.size() == 1) {
    result->title = result->series.front().name;
    result->title_source = result->series.front().name_source;
  }
  if (result->source_linked && !result->axis_format.empty() && !result->series.empty() &&
      !result->series.front().source_format.empty())
    result->axis_format = result->series.front().source_format;
  result->default_categories = !has_categories;
  if (!has_categories) {
    for (size_t i = 0; i < result->categories.size(); ++i) result->categories[i] = base::NumberToString16(i + 1);
  }
  return result->series.empty() ? nullptr : result;
}

}  // namespace croffice::ooxml

namespace croffice {

long double OfficeChart::Series::Trendline::Fit::At(double x) const {
  if (log_x && x <= 0) return std::numeric_limits<long double>::quiet_NaN();
  const long double t = ((log_x ? std::log(static_cast<long double>(x)) : x) - origin) / scale;
  long double value = 0;
  for (auto i = coefficients.rbegin(); i != coefficients.rend(); ++i) value = value * t + *i;
  return log_y ? std::exp(value) : value;
}

std::array<long double, 7> OfficeChart::Series::Trendline::Fit::Equation(int degree) const {
  // Expand the fitted basis into powers of x only for the displayed equation.
  std::array<long double, 7> result{}, magnitude{};
  result[0] = coefficients[degree];
  magnitude[0] = std::abs(result[0]);
  for (int i = degree - 1; i >= 0; --i) {
    for (int j = degree - i; j > 0; --j) {
      result[j] = (result[j - 1] - origin * result[j]) / scale;
      magnitude[j] = (magnitude[j - 1] + std::abs(origin) * magnitude[j]) / scale;
    }
    result[0] = coefficients[i] - origin / scale * result[0];
    magnitude[0] = std::abs(coefficients[i]) + std::abs(origin / scale) * magnitude[0];
  }
  for (int i = 0; i <= degree; ++i) {
    if (std::abs(result[i]) < 64 * std::numeric_limits<long double>::epsilon() * magnitude[i]) result[i] = 0;
  }
  return result;
}

std::optional<OfficeChart::Series::Trendline::Fit> OfficeChart::Series::Trendline::Regression(
    const std::vector<std::pair<double, double>>& points, double low, double high) const {
  const int first_power = intercept.has_value() ? 1 : 0;
  if (period || order < 1 || order > 6 || high <= low || points.size() < size_t(order + 1 - first_power)) return {};
  Fit fit;
  fit.log_x = curve == Curve::kLogarithmic || curve == Curve::kPower;
  fit.log_y = curve == Curve::kExponential || curve == Curve::kPower;
  if ((fit.log_x && low <= 0) || (fit.log_y && intercept && *intercept <= 0)) return {};
  const long double constant = intercept && fit.log_y ? std::log(static_cast<long double>(*intercept)) : intercept.value_or(0.);
  fit.first = fit.log_x ? std::max(0., low - backward) : low - backward;
  fit.last = high + forward;
  auto coordinate = [&](long double x) { return fit.log_x ? std::log(x) : x; };
  const auto left = coordinate(low), right = coordinate(high);
  fit.origin = intercept ? 0.L : std::midpoint(left, right);
  fit.scale = std::max(std::abs(left - fit.origin), std::abs(right - fit.origin));
  if (!fit.scale || !std::isfinite(fit.scale)) return {};
  // Incremental QR keeps the small triangular system without forming X-transpose X.
  std::array<std::array<long double, 8>, 7> triangle{};
  for (auto [x, y] : points) {
    if (fit.log_y && y <= 0) return {};
    const long double t = (coordinate(x) - fit.origin) / fit.scale;
    std::array<long double, 8> row{1};
    for (int j = 1; j <= order; ++j) row[j] = row[j-1] * t;
    row[order + 1] = (fit.log_y ? std::log(static_cast<long double>(y)) : y) - constant;
    for (int j = first_power; j <= order; ++j) {
      if (!row[j]) continue;
      auto& pivot = triangle[j];
      const long double length = std::hypot(pivot[j], row[j]);
      const long double c = pivot[j] / length, s = row[j] / length;
      pivot[j] = length;
      for (int k = j + 1; k <= order + 1; ++k) {
        const long double saved = pivot[k];
        pivot[k] = c * saved + s * row[k];
        row[k] = c * row[k] - s * saved;
      }
    }
  }
  for (int i = order; i >= first_power; --i) {
    const auto& row = triangle[i];
    if (std::abs(row[i]) <= std::numeric_limits<long double>::epsilon() * std::sqrt(points.size()) * 16) return {};
    long double rhs = row[order + 1];
    for (int j = i + 1; j <= order; ++j) rhs -= row[j] * fit.coefficients[j];
    fit.coefficients[i] = rhs / row[i];
  }
  if (intercept) fit.coefficients[0] = constant;
  if (r_squared) {
    // Excel 2104 and later uses squared correlation in the original coordinates.
    // A linear fit constrained to pass through zero uses uncentered sums.
    const bool through_zero = curve == Curve::kPolynomial && order == 1 && intercept == 0.;
    long double mean_y = 0, mean_z = 0, yy = 0, zz = 0, yz = 0;
    size_t count = 0;
    for (auto [x, y] : points) {
      const long double z = fit.At(x);
      if (!std::isfinite(z)) return {};
      const long double dy = y - mean_y, dz = z - mean_z;
      if (!through_zero) {
        ++count;
        mean_y += dy / count;
        mean_z += dz / count;
      }
      yy += dy * (y - mean_y);
      zz += dz * (z - mean_z);
      yz += dy * (z - mean_z);
    }
    if (yy > 0 && (through_zero || zz > 0)) {
      const long double r2 = through_zero ? zz / yy : (yz / yy) * (yz / zz);
      if (std::isfinite(r2)) fit.r_squared = static_cast<double>(std::clamp(r2, 0.L, 1.L));
    }
  }
  if ((!fit.log_x || fit.first > 0) && !std::isfinite(static_cast<double>(fit.At(fit.first)))) return {};
  if (!std::isfinite(static_cast<double>(fit.At(fit.last)))) return {};
  return fit;
}

namespace {
std::chrono::year_month_day CalendarDate(double serial, bool date1904) {
  using namespace std::chrono;
  const sys_days epoch = date1904 ? year(1904)/1/1 : year(1899)/12/31;
  return year_month_day(epoch + days(static_cast<int>(serial) - (!date1904 && serial >= 60)));
}

double CalendarSerial(std::chrono::year_month_day date, bool date1904) {
  using namespace std::chrono;
  const sys_days epoch = date1904 ? year(1904)/1/1 : year(1899)/12/31;
  return (sys_days(date) - epoch).count() + (!date1904 && date >= year(1900)/3/1);
}
}  // namespace

bool OfficeChart::DateAxis::Valid(double serial, bool epoch1904) {
  return serial >= 0 && serial < (epoch1904 ? 2957004. : 2958466.);
}

double OfficeChart::DateAxis::Coordinate(double serial, bool epoch1904) const {
  if (base == kDays) return std::floor(serial);
  const auto date = CalendarDate(serial, epoch1904);
  const int year = int(date.year());
  return base == kYears ? year : year * 12 + int(unsigned(date.month())) - 1;
}

std::vector<double> OfficeChart::DateAxis::Ticks(double first, double last, bool epoch1904) const {
  using namespace std::chrono;
  if (!Valid(first, epoch1904) || !Valid(last, epoch1904) || first > last) return {};
  DateAxis major_scale = *this;
  major_scale.base = major;
  const auto span = major_scale.Coordinate(last, epoch1904) - major_scale.Coordinate(first, epoch1904);
  const double interval = std::clamp(std::ceil(step.value_or(span / 7.)), 1., 4000000.);
  const int stride = int(interval);
  const auto anchor = CalendarDate(first, epoch1904);
  std::vector<double> ticks;
  for (int i = 0; i <= 1024; ++i) {
    const int64_t distance = int64_t(i) * stride;
    double serial = first;
    if (distance && major != kDays) {
      const int64_t offset = major == kYears ? distance * 12 : distance;
      if (offset > 120000) break;
      const auto month = anchor.year()/anchor.month() + months(int(offset));
      if (int(month.year()) > 9999) break;
      auto date = month / anchor.day();
      if (!date.ok()) date = year_month_day(month / std::chrono::last);
      serial = CalendarSerial(date, epoch1904);
    } else serial += distance;
    if (serial > last) break;
    ticks.push_back(serial);
  }
  return ticks;
}

bool OfficeChart::UpdatePareto(const std::vector<std::u16string>& labels, const std::vector<std::optional<double>>& samples) {
  struct Bucket { std::u16string label; long double value; };
  std::vector<Bucket> buckets;
  auto& bars = series.front().values;
  auto& cumulative = series.back().values;
  cumulative.clear();
  if (histogram) {
    if (!BinHistogram(samples)) return false;
    for (size_t i = 0; i < categories.size(); ++i) buckets.push_back({std::move(categories[i]), bars[i].value_or(0)});
  } else {
    std::map<std::u16string, size_t> positions;
    for (size_t i = 0; i < std::min(samples.size(), labels.size()); ++i) {
      if (!samples[i] || !std::isfinite(*samples[i])) continue;
      auto [it, inserted] = positions.try_emplace(base::i18n::FoldCase(labels[i]), buckets.size());
      if (inserted) buckets.push_back({labels[i], 0});
      buckets[it->second].value += *samples[i];
    }
  }
  std::ranges::stable_sort(buckets, std::greater<>(), &Bucket::value);
  categories.clear();
  bars.clear();
  long double total = 0;
  for (const auto& bucket : buckets) {
    if (!std::isfinite(static_cast<double>(bucket.value))) return false;
    total += bucket.value;
  }
  long double running = 0;
  for (auto& bucket : buckets) {
    categories.push_back(std::move(bucket.label));
    bars.push_back(static_cast<double>(bucket.value));
    running += bucket.value;
    cumulative.push_back(total ? std::optional<double>(running / total) : std::nullopt);
  }
  return true;
}

void OfficeChart::UpdateBoxPlot(size_t series_index, std::map<std::u16string, size_t>& indices, const std::vector<std::u16string>& labels,
                               const std::vector<std::optional<double>>& samples) {
  auto& plot = box_plots[series_index];
  plot.boxes.clear();
  auto& values = series[series_index].values;
  values.clear();
  std::map<size_t, std::vector<double>> samples_by_category;
  for (size_t i = 0; i < samples.size(); ++i) {
    if (!samples[i] || !std::isfinite(*samples[i])) continue;
    const auto& label = i < labels.size() ? labels[i] : series[series_index].name;
    auto [it, inserted] = indices.try_emplace(label, categories.size());
    if (inserted) {
      categories.push_back(label);
    }
    samples_by_category[it->second].push_back(*samples[i]);
  }
  for (auto& [index, group] : samples_by_category) {
    std::ranges::sort(group);
    const size_t count = group.size();
    auto median = [&](size_t start, size_t n) {
      return std::midpoint(group[start + (n - 1) / 2], group[start + n / 2]);
    };
    const size_t half = std::max<size_t>(1, count / 2 + (plot.inclusive ? count % 2 : 0));
    if (index >= plot.boxes.size()) { plot.boxes.resize(index + 1); values.resize(index + 1); }
    auto& box = plot.boxes[index];
    box.median = median(0, count);
    box.first_quartile = median(0, half);
    box.third_quartile = median(count - half, half);
    const long double fence = 1.5L * (static_cast<long double>(box.third_quartile) - box.first_quartile);
    auto low = std::lower_bound(group.begin(), group.end(), box.first_quartile - fence);
    auto high = std::upper_bound(group.begin(), group.end(), box.third_quartile + fence);
    box.low = *low;
    box.high = *std::prev(high);
    box.mean = std::accumulate(group.begin(), group.end(), 0.L) / count;
    if (plot.outliers) box.points.insert(box.points.end(), group.begin(), low);
    if (plot.inner_points) box.points.insert(box.points.end(), low, high);
    if (plot.outliers) box.points.insert(box.points.end(), high, group.end());
    values[index] = box.median;
  }
}

bool OfficeChart::BinHistogram(const std::vector<std::optional<double>>& samples) {
  const auto& bin = *histogram;
  auto& frequencies = series.front().values;
  categories.clear();
  frequencies.clear();
  long double smallest = 0, largest = 0, mean = 0, squares = 0;
  size_t observed = 0;
  for (auto value : samples) {
    if (!value || !std::isfinite(*value)) continue;
    smallest = observed ? std::min(smallest, static_cast<long double>(*value)) : *value;
    largest = observed ? std::max(largest, static_cast<long double>(*value)) : *value;
    const long double delta = *value - mean;
    mean += delta / ++observed;
    squares += delta * (*value - mean);
  }
  if (!observed) return true;
  const long double low = bin.underflow.value_or(static_cast<double>(smallest));
  const long double high = bin.overflow.value_or(static_cast<double>(largest));
  const int extras = int(bin.underflow.has_value()) + int(bin.overflow.has_value());
  int count = 0;
  long double width = 0;
  if (high >= low) {
    if (bin.count) {
      count = std::max(1, *bin.count - extras);
      width = (high-low) / count;
    } else {
      width = bin.width ? *bin.width :
          observed > 1 ? 3.5L * std::sqrt(squares / (observed-1)) / std::cbrt(static_cast<long double>(observed)) : 0;
      const long double bins = width > 0 ? (high-low) / width : 1;
      const long double nearest = std::round(bins);
      const long double tolerance = std::numeric_limits<double>::epsilon() * std::max(1.L, bins) * 4;
      const long double n = std::abs(bins-nearest) <= tolerance ? nearest : std::ceil(bins);
      if (!std::isfinite(n) || n > 32768) return false;
      count = std::max(1, static_cast<int>(n));
    }
    if (!width && count > 1) count = 1;
  }
  auto number = [&](double x) {
    auto formatted = OfficeDocument::FormatNumberCode(x, series.front().source_format, date1904);
    return formatted.value_or(base::NumberToString16(x));
  };
  std::vector<double> ends;
  if (bin.underflow) categories.push_back((bin.closed_left ? u"< " : u"≤ ") + number(*bin.underflow));
  for (int i = 0; i < count; ++i) {
    double first = i ? ends.back() : static_cast<double>(low);
    long double edge = low + width * (i+1);
    if (i+1 == count && (bin.count || bin.overflow)) edge = high;
    if (std::abs(edge) > std::numeric_limits<double>::max()) edge = high;
    ends.push_back(static_cast<double>(edge));
    const bool first_included = bin.closed_left || (!bin.underflow && !i);
    const bool last_included = !bin.closed_left || (!bin.overflow && i+1 == count);
    categories.push_back((first_included ? u"[" : u"(") + number(first) + u", " + number(ends.back()) +
                         (last_included ? u"]" : u")"));
  }
  if (bin.overflow) categories.push_back((bin.closed_left ? u"≥ " : u"> ") + number(*bin.overflow));
  frequencies.assign(categories.size(), 0.);
  for (auto value : samples) {
    if (!value || !std::isfinite(*value)) continue;
    size_t index;
    if (bin.underflow && (bin.closed_left ? *value < low : *value <= low)) index = 0;
    else if (bin.overflow && (bin.closed_left ? *value >= high : *value > high)) index = frequencies.size()-1;
    else {
      if (ends.empty()) continue;
      auto it = bin.closed_left ? std::ranges::upper_bound(ends, *value) : std::ranges::lower_bound(ends, *value);
      index = size_t(bin.underflow.has_value()) + std::min<size_t>(it-ends.begin(), ends.size()-1);
    }
    ++*frequencies[index];
  }
  return true;
}

bool OfficeChart::Series::UpdateWaterfallBases() {
  waterfall_bases.assign(values.size(), 0.);
  double balance = 0;
  for (size_t i = 0; i < values.size(); ++i) {
    if (!values[i]) continue;
    if (waterfall_totals.contains(i)) balance = *values[i];
    else {
      waterfall_bases[i] = balance;
      balance += *values[i];
    }
    if (!std::isfinite(balance)) return false;
  }
  return true;
}

OfficeChart OfficeDocument::ResolveSheetChart(const OfficeChart& source, bool include_hidden, std::vector<size_t>* source_indices) const {
  if (source_indices) source_indices->clear();
  OfficeChart chart = source;
  chart.date1904 = date1904;
  if (opening_viewport) return chart;

  using Reference = OfficeChart::Reference;
  auto extent = [](const Reference& ref) -> size_t {
    if (!ref) return 0;
    const auto& range = ref->cells;
    return 1 + range.last.row - range.first.row + range.last.column - range.first.column;
  };
  auto read = [&](const Reference& ref, auto consume) {
    if (!ref || ref->sheet >= worksheet_styles.size()) return;
    VisitSheetCells(ref->sheet, ref->cells, [&](const Block& cell) {
      size_t index = cell.row - ref->cells.first.row + cell.column - ref->cells.first.column;
      consume(index, cell, ScalarValue(cell, CalculatedValue(cell)));
      return true;
    });
  };
  if (!chart.box_plots.empty()) {
    if (std::ranges::none_of(chart.series, [](const auto& series) { return series.value_source || series.category_source; })) return chart;
    chart.categories.clear();
    std::map<std::u16string, size_t> indices;
    size_t total_slots = 0;
    for (size_t index = 0; index < chart.series.size(); ++index) {
      const auto& box = chart.box_plots[index];
      const auto& series = chart.series[index];
      auto samples = *box.cached_values;
      auto labels = *box.cached_labels;
      const bool use_cache = !CellValueRevision() && !calculation_generation();
      if (series.value_source) {
        samples.assign(extent(series.value_source), {});
        read(series.value_source, [&](size_t i, const Block& cell, const Calculation& value) {
          if (value) {
            if (auto* n = std::get_if<double>(&value->value)) samples[i] = *n;
          } else if (use_cache && cell.HasStoredFormula() && i < box.cached_values->size())
            samples[i] = (*box.cached_values)[i];
        });
      }
      if (series.category_source) {
        labels.assign(extent(series.category_source), {});
        read(series.category_source, [&](size_t i, const Block& cell, const Calculation& value) {
          if (value) labels[i] = base::UTF8ToUTF16(value->Serialize());
          else if (use_cache && cell.HasStoredFormula() && i < box.cached_labels->size())
            labels[i] = (*box.cached_labels)[i];
        });
      }
      if (total_slots + indices.size() + samples.size() > kMaxDocumentBlocks) return source;
      chart.UpdateBoxPlot(index, indices, labels, samples);
      total_slots += chart.series[index].values.size();
    }
    return chart;
  }
  if (chart.pareto) {
    const auto& bars = chart.series.front();
    if (!bars.category_source && !bars.value_source) return chart;
    const auto& cache = *chart.pareto;
    auto labels = cache.categories;
    auto samples = cache.samples;
    const bool use_cache = !CellValueRevision() && !calculation_generation();
    if (bars.value_source) {
      samples.assign(extent(bars.value_source), {});
      read(bars.value_source, [&](size_t i, const Block& cell, const Calculation& value) {
        if (value) {
          if (auto* number = std::get_if<double>(&value->value)) samples[i] = *number;
        } else if (cell.HasStoredFormula() && use_cache && i < cache.samples.size()) samples[i] = cache.samples[i];
      });
    }
    if (bars.category_source && !chart.histogram) {
      labels.assign(extent(bars.category_source), {});
      read(bars.category_source, [&](size_t i, const Block& cell, const Calculation& value) {
        if (value) labels[i] = base::UTF8ToUTF16(value->Serialize());
        else if (cell.HasStoredFormula() && use_cache && i < cache.categories.size()) labels[i] = cache.categories[i];
      });
    }
    chart.UpdatePareto(labels, samples);
    return chart;
  }
  if (chart.histogram) {
    const auto& ref = chart.series.front().value_source;
    if (ref) {
      std::vector<std::optional<double>> samples(extent(ref));
      read(ref, [&](size_t i, const Block& cell, const Calculation& value) {
        if (value) {
          if (auto* number = std::get_if<double>(&value->value)) samples[i] = *number;
        } else if (cell.HasStoredFormula() && !CellValueRevision() && !calculation_generation() &&
                   i < chart.histogram->cached_samples.size()) samples[i] = chart.histogram->cached_samples[i];
      });
      chart.BinHistogram(samples);
    }
    return chart;
  }
  auto label = [&](const Block& cell, const Calculation& value, std::string_view code = {}) -> std::u16string {
    if (!value) return {};
    if (auto* number = std::get_if<double>(&value->value)) {
      auto formatted = FormatNumberCode(*number, code.empty() ? CellFormatCode(cell.cell_style) : code, date1904);
      if (formatted) return *formatted;
    }
    return base::UTF8ToUTF16(value->Serialize());
  };
  auto linked_text = [&](const Reference& ref, std::u16string& text) {
    if (!ref) return;
    text.clear();
    read(ref, [&](size_t, const Block& cell, const Calculation& value) {
      auto part = label(cell, value);
      if (part.empty() || text.size() >= 32767) return;
      part.resize(std::min(part.size(), 32767 - text.size() - size_t(!text.empty())));
      if (!text.empty()) text += u' ';
      text += part;
    });
  };
  linked_text(chart.title_source, chart.title);
  for (auto* axis : {&chart.category_display, &chart.value_display, &chart.secondary_category_display,
                     &chart.secondary_value_display}) {
    if (axis->title) linked_text(axis->title->source, axis->title->text);
    if (axis->unit_label) linked_text(axis->unit_label->source, axis->unit_label->text);
  }

  auto hidden = [&](const Reference& ref, size_t index) {
    if (include_hidden || !chart.visible_only || index >= extent(ref)) return false;
    auto address = ref->cells.first;
    if (ref->cells.last.row != address.row) address.row += index;
    else address.column += index;
    const auto& styles = worksheet_styles[ref->sheet];
    return styles.Hidden(address) || styles.filtered_rows.contains(address.row);
  };

  chart.hidden_legend_entries.clear();
  chart.legend_entry_styles.clear();
  auto keep_legend_entry = [&](size_t original, size_t current) {
    if (source.hidden_legend_entries.contains(original)) chart.hidden_legend_entries.insert(current);
    if (auto it = source.legend_entry_styles.find(original); it != source.legend_entry_styles.end())
      chart.legend_entry_styles.emplace(current, it->second);
  };
  size_t visible_series = 0;
  std::vector<bool> visible;
  bool labels_read = false;
  std::array<bool, 2> levels_read{};
  std::array<bool, 2> source_format_read{}, date_format_read{}, automatic_axis_read{};
  std::map<size_t, bool> calendar_styles;
  std::erase_if(chart.series, [&](OfficeChart::Series& series) {
    linked_text(series.name_source, series.name);
    if (series.label_range) {
      series.range_labels.clear();
      read(series.label_range, [&](size_t i, const Block& cell, const Calculation& value) {
        if (value && std::holds_alternative<bool>(value->value))
          series.range_labels.emplace(i, std::get<bool>(value->value) ? u"TRUE" : u"FALSE");
        else series.range_labels.emplace(i, label(cell, value));
      });
    }
    for (auto& trend : series.trendlines)
      if (trend.label_text) linked_text(trend.label_source, *trend.label_text);
    for (auto& [index, options] : series.point_labels)
      if (options.custom_text) linked_text(options.text_source, *options.custom_text);
    const bool axis = chart.groups[series.plot_group].secondary;
    if (const auto& source = series.category_levels_source; source && !levels_read[axis]) {
      levels_read[axis] = true;
      const auto& range = source->cells;
      const bool vertical = series.levels_vertical;
      const int depth = vertical ? range.Width() : range.Height();
      auto& layers = chart.category_groups[axis];
      auto cached = std::move(layers);
      layers.assign(depth-1, {});
      VisitSheetCells(source->sheet, range, [&](const Block& cell) {
        const int layer = vertical ? range.last.column-cell.column : range.last.row-cell.row;
        if (!layer) return true;
        const size_t index = vertical ? cell.row-range.first.row : cell.column-range.first.column;
        auto text = label(cell, ScalarValue(cell, CalculatedValue(cell)));
        if (!text.empty()) layers[layer-1].emplace(index, std::move(text));
        return true;
      });
      std::set<size_t> parent_starts;
      // Classic multilevel category caches encode spans. ChartEx indexes each
      // level independently, including empty cells between named categories.
      for (size_t n = chart.hierarchy ? 0 : layers.size(); n > 0; --n) {
        const size_t level = n-1;
        std::u16string_view previous;
        auto boundary = parent_starts.begin();
        std::erase_if(layers[level], [&](const auto& entry) {
          while (boundary != parent_starts.end() && *boundary <= entry.first) {
            previous = {};
            ++boundary;
          }
          if (previous == entry.second && !(level < cached.size() && cached[level].contains(entry.first))) return true;
          previous = entry.second;
          return false;
        });
        for (const auto& entry : layers[level]) parent_starts.insert(entry.first);
      }
    }
    if (series.category_source && !labels_read) {
      labels_read = true;
      chart.categories.assign(extent(series.category_source), {});
      read(series.category_source, [&](size_t i, const Block& cell, const Calculation& value) {
        chart.categories[i] = label(cell, value, chart.category_source_linked ? std::string_view() : chart.category_format);
      });
    }
    auto read_numbers = [&](const Reference& source, auto& values) {
      if (!source) return;
      const auto cached = std::move(values);
      values.assign(extent(source), {});
      read(source, [&](size_t i, const Block& cell, const Calculation& value) {
        if (value) values[i] = value->Number();
        else if ((cell.HasStoredFormula() || EnteredFormula(cell)) && !CellValueRevision() &&
                 !calculation_generation() && i < cached.size()) values[i] = cached[i];
      });
    };
    read_numbers(series.bubble_source, series.bubble_sizes);
    for (auto& error : series.error_bars) {
      read_numbers(error.positive.source, error.positive.values);
      read_numbers(error.negative.source, error.negative.values);
    }
    if (chart.automatic_date_axes[axis] && series.category_source && !automatic_axis_read[axis]) {
      // A numeric value with a calendar display format is a date. Text that
      // merely looks like a date must continue to use equal category spacing.
      bool dated = false, other = false;
      read(series.category_source, [&](size_t, const Block& cell, const Calculation& value) {
        if (!value || other) return;
        auto [style, fresh] = calendar_styles.try_emplace(cell.cell_style);
        if (fresh) style->second = IsCalendarFormat(CellFormatCode(cell.cell_style));
        const auto* serial = std::get_if<double>(&value->value);
        const bool iso = !cell.runs.empty() && !cell.runs.front().input_type && cell.sheet_value == SheetValue::kDate;
        if (serial && OfficeChart::DateAxis::Valid(*serial, chart.date1904) && (iso || style->second)) dated = true;
        else other = true;
      });
      if (dated || other) {
        automatic_axis_read[axis] = true;
        chart.date_axes[axis] = dated && !other ? chart.automatic_date_axes[axis] : std::nullopt;
      }
    }
    if (series.x_source && (!chart.automatic_date_axes[axis] || chart.date_axes[axis] || chart.groups[series.plot_group].scatter)) {
      const bool secondary = chart.groups[series.plot_group].secondary;
      auto& date_axis = chart.date_axes[secondary];
      const auto cached = std::move(series.x_values);
      series.x_values.assign(extent(series.x_source), {});
      read(series.x_source, [&](size_t i, const Block& cell, const Calculation& value) {
        if (value) {
          if (auto* number = std::get_if<double>(&value->value)) series.x_values[i] = *number;
          else if (date_axis && !chart.groups[series.plot_group].scatter) {
            if (auto* text = std::get_if<std::u16string>(&value->value))
              series.x_values[i] = ExcelDateSerial(base::UTF16ToUTF8(*text), chart.date1904);
          }
          if (!chart.groups[series.plot_group].scatter && date_axis && date_axis->source_linked && !date_format_read[secondary] && series.x_values[i]) {
            auto code = CellFormatCode(cell.cell_style);
            if (!code.empty() && code != "General") {
              date_axis->format = std::move(code);
              date_format_read[secondary] = true;
            }
          }
        } else if ((cell.HasStoredFormula() || EnteredFormula(cell)) && !CellValueRevision() &&
                   !calculation_generation() && i < cached.size()) series.x_values[i] = cached[i];
      });
    }
    if (series.value_source) {
      const auto cached = std::move(series.values);
      series.values.assign(extent(series.value_source), {});
      series.nonnumeric.clear();
      series.point_formats.clear();
      read(series.value_source, [&](size_t i, const Block& cell, const Calculation& value) {
        if (!value) {
          if (cell.HasStoredFormula() || EnteredFormula(cell)) {
            // An unsupported formula is unknown, whereas a cleared cell follows dispBlanksAs.
            if (!CellValueRevision() && !calculation_generation() && i < cached.size()) {
              series.values[i] = cached[i];
              if (series.cached_na_blanks.contains(i)) return;
            }
            if (!series.values[i]) series.nonnumeric.insert(i);
          }
          return;
        }
        if (const auto* number = std::get_if<double>(&value->value)) {
          series.values[i] = *number;
          auto point_label = series.point_labels.find(i);
          const auto& options = point_label == series.point_labels.end() ? series.labels : point_label->second;
          if (!options.deleted && !options.custom_text &&
              ((options.value && options.format.empty()) || (options.source_linked && (options.value || options.percent)))) {
            auto code = CellFormatCode(cell.cell_style);
            series.point_formats.emplace(i, code.empty() ? "General" : std::move(code));
          }
          const bool secondary = chart.groups[series.plot_group].secondary;
          if (!source_format_read[secondary] && (secondary ? chart.secondary_axis->source_linked : chart.source_linked)) {
            auto code = CellFormatCode(cell.cell_style);
            if (!code.empty()) {
              (secondary ? chart.secondary_axis->format : chart.axis_format) = code;
              source_format_read[secondary] = true;
            }
          }
        } else {
          const auto* error = std::get_if<std::string>(&value->value);
          if (!chart.na_as_blank || !error || *error != "#N/A") series.nonnumeric.insert(i);
        }
      });
    }
    if (!series.waterfall_bases.empty() && !series.UpdateWaterfallBases()) return true;
    series.cached_na_blanks.clear();
    size_t count = std::max(series.values.size(), extent(series.category_source));
    visible.resize(std::max(visible.size(), count));
    bool any_visible = false;
    for (size_t i = 0; i < count; ++i) {
      if (hidden(series.value_source, i) || hidden(series.category_source, i) || hidden(series.x_source, i) || hidden(series.bubble_source, i)) {
        if (i < series.values.size()) {
          series.values[i].reset();
          series.nonnumeric.insert(i);
        }
      } else {
        visible[i] = true;
        any_visible = true;
      }
    }
    if (!any_visible && count) return true;
    if (!chart.pie) keep_legend_entry(&series - chart.series.data(), visible_series++);
    return false;
  });
  if (chart.series.empty()) { chart.categories.clear(); return chart; }
  // Remove a category from the axis only if it is hidden for every series.
  chart.categories.resize(std::max(chart.categories.size(), visible.size()));
  visible.resize(chart.categories.size(), true);
  chart.category_axis_count = std::count(visible.begin(), visible.begin() + std::min(chart.category_axis_count, visible.size()), true);
  std::vector<size_t> positions(visible.size()+1);
  for (size_t i = 0; i < visible.size(); ++i) positions[i+1] = positions[i] + visible[i];
  for (auto& groups : chart.category_groups) for (auto& layer : groups) {
    std::map<size_t, std::u16string> filtered;
    for (auto it = layer.begin(); it != layer.end(); ++it) {
      if (it->first >= visible.size()) break;
      auto next = std::next(it);
      size_t end = next == layer.end() ? visible.size() : std::min(next->first, visible.size());
      if (positions[it->first] < positions[end]) filtered.emplace(positions[it->first], std::move(it->second));
    }
    layer = std::move(filtered);
  }
  size_t kept = 0;
  std::set<size_t> split_points;
  for (size_t i = 0; i < visible.size(); ++i) {
    if (!visible[i]) continue;
    if (source_indices) source_indices->push_back(i);
    if (chart.pie) keep_legend_entry(i, kept);
    if (chart.pie_split && chart.pie_split->points.contains(i)) split_points.insert(kept);
    if (chart.default_categories) chart.categories[kept] = base::NumberToString16(kept + 1);
    else if (kept != i) chart.categories[kept] = std::move(chart.categories[i]);
    ++kept;
  }
  chart.categories.resize(kept);
  if (chart.pie_split) chart.pie_split->points = std::move(split_points);
  for (auto& series : chart.series) {
    size_t out = 0;
    std::set<size_t> nonnumeric;
    std::map<size_t, OfficeChart::DataLabel> point_labels;
    decltype(series.range_labels) range_labels;
    decltype(series.bar_points) bar_points;
    decltype(series.point_formats) formats;
    decltype(series.point_paints) paints;
    for (size_t i = 0; i < series.values.size(); ++i) {
      if (!visible[i]) continue;
      series.values[out] = series.values[i];
      for (auto& error : series.error_bars) {
        for (auto* side : {&error.positive, &error.negative})
          if (out < side->values.size()) side->values[out] = i < side->values.size() ? side->values[i] : std::nullopt;
      }
      if (out < series.bubble_sizes.size())
        series.bubble_sizes[out] = i < series.bubble_sizes.size() ? series.bubble_sizes[i] : std::nullopt;
      if (out < series.x_values.size())
        series.x_values[out] = i < series.x_values.size() ? series.x_values[i] : std::nullopt;
      if (auto it = series.point_labels.find(i); it != series.point_labels.end())
        point_labels.emplace(out, std::move(it->second));
      if (auto it = series.range_labels.find(i); it != series.range_labels.end()) range_labels.emplace(out, std::move(it->second));
      if (auto it = series.bar_points.find(i); it != series.bar_points.end()) bar_points.emplace(out, it->second);
      if (i < series.slice_explosion.size()) series.slice_explosion[out] = series.slice_explosion[i];
      if (i < series.slice_colors.size()) series.slice_colors[out] = series.slice_colors[i];
      if (series.nonnumeric.contains(i)) nonnumeric.insert(out);
      if (auto it = series.point_formats.find(i); it != series.point_formats.end()) formats.emplace(out, std::move(it->second));
      if (auto it = series.point_paints.find(i); it != series.point_paints.end()) paints.emplace(out, it->second);
      ++out;
    }
    series.values.resize(out);
    for (auto& error : series.error_bars)
      for (auto* side : {&error.positive, &error.negative})
        if (side->values.size() > out) side->values.resize(out);
    if (series.bubble_sizes.size() > out) series.bubble_sizes.resize(out);
    if (!series.x_values.empty()) series.x_values.resize(std::min(out, series.x_values.size()));
    series.point_labels = std::move(point_labels);
    series.range_labels = std::move(range_labels);
    series.bar_points = std::move(bar_points);
    series.point_formats = std::move(formats);
    series.point_paints = std::move(paints);
    if (!series.slice_colors.empty()) series.slice_colors.resize(out);
    if (!series.slice_explosion.empty()) series.slice_explosion.resize(out);
    series.nonnumeric = std::move(nonnumeric);
  }
  return chart;
}

}  // namespace croffice
