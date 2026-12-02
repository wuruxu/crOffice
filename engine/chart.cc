#include "crOffice/engine/model.h"

#include <algorithm>
#include <chrono>
#include <cmath>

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

std::u16string ChartText(Node* source) {
  std::u16string result;
  if (auto* rich = First(source, C, "rich")) {
    bool first = true;
    for (auto* para : rich->All(A, "p")) {
      if (!first) result += u'\n';
      first = false;
      for (const auto& run : para->children) {
        if (run->Is(A, "br")) result += u'\n';
        else if (run->Is(A, "r") || run->Is(A, "fld"))
          result += base::UTF8ToUTF16(Value(run->First(A, "t")));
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

OfficeChart::Reference ChartSourceRange(Node* ref, const OfficeDocument& doc, size_t sheet) {
  const auto formula = Value(First(ref, C, "f"));
  std::string_view address = formula;
  if (!ResolveSheetQualifier(address, doc, sheet)) return {};
  const auto colon = address.find(':');
  auto first = CellBoundReference::Parse(address.substr(0, colon));
  auto last = colon == address.npos ? first : CellBoundReference::Parse(address.substr(colon + 1));
  if (!first || !last) return {};
  const CellRange cells{first->address, last->address};
  if (!cells.IsValid() || (!ref->Is(C, "multiLvlStrRef") && cells.first.row != cells.last.row && cells.first.column != cells.last.column) ||
      cells.last.row - cells.first.row >= 32768) return {};
  return SheetCommand::RangeArgument{sheet, cells};
}

std::string ChartWorkbookPart(Package& package, const std::string& chart, Node* root) {
  auto* external = First(root, C, "externalData");
  Relationships links;
  if (!external || !package.ReadLinks(chart, links)) return {};
  auto it = links.find(external->Attr("id", Ns::kOfficeRel));
  if (it == links.end() || !it->second.Is("package") ||
      package.Type(it->second.target) != "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet") return {};
  return it->second.target;
}

std::shared_ptr<OfficeChart> ReadChart(Model& model, const Relationships& links, Node* reference,
                                      base::FunctionRef<std::optional<uint32_t>(Node*, size_t)> color, std::optional<size_t> sheet) {
  auto rel = links.find(Attr(reference, "id", Ns::kOfficeRel));
  if (rel == links.end() || !rel->second.Is("chart") ||
      !ContentType(*model.package, rel->second.target, "drawingml.chart")) return {};
  auto* root = model.package->Part(rel->second.target);
  auto* chart = First(root, C, "chart");
  auto* plot = First(chart, C, "plotArea");
  auto* bars = First(plot, C, "barChart");
  if (!bars) bars = First(plot, C, "lineChart");
  if (!bars) bars = First(plot, C, "areaChart");
  if (!bars) bars = First(plot, C, "pieChart");
  if (!bars) bars = First(plot, C, "doughnutChart");
  if (!bars) bars = First(plot, C, "scatterChart");
  if (!bars) return {};
  const auto direction = Attr(First(bars, C, "barDir"), "val");
  const bool scatter = bars->Is(C, "scatterChart");
  const bool line = scatter || bars->Is(C, "lineChart");
  const bool doughnut = bars->Is(C, "doughnutChart");
  const bool pie = doughnut || bars->Is(C, "pieChart");
  const bool area = bars->Is(C, "areaChart");
  if (!pie && !line && !area && direction != "bar" && direction != "col") return {};
  auto grouping = Attr(bars->First(C, "grouping"), "val");
  auto result = std::make_shared<OfficeChart>();
  result->plot_layout = ReadManualLayout(plot);
  result->line = line || area;
  result->pie = pie;
  if (doughnut) result->hole_percent = Units(Attr(First(bars, C, "holeSize"), "val"), 1, 50, 10, 90);
  result->scatter = scatter;
  if (model.doc->format == "pptx" && !model.package->signed_package)
    result->embedded_workbook = ChartWorkbookPart(*model.package, rel->second.target, root);
  result->first_slice_angle = Units(Attr(First(bars, C, "firstSliceAng"), "val"), 1, 0, 0, 360);
  auto* epoch = First(root, C, "date1904");
  result->date1904 = sheet ? model.doc->date1904 : epoch && epoch->Attr("val") != "0" && epoch->Attr("val") != "false";
  auto binding = [&](Node* source, bool single_cell = false) -> OfficeChart::Reference {
    if (!sheet || !source) return {};
    auto* ref = First(source, C, "numRef");
    if (!ref) ref = First(source, C, "strRef");
    auto range = ChartSourceRange(ref, *model.doc, *sheet);
    if (!range || (single_cell && range->cells.first != range->cells.last)) return {};
    if (model.saving) model.chart_sources.try_emplace(ref, Model::ChartSource{rel->second.target, ref, *range});
    return range;
  };
  auto* title = First(chart, C, "title");
  result->title_layout = ReadManualLayout(title);
  if (auto* overlay = First(title, C, "overlay"))
    result->title_overlay = overlay->Attr("val") != "0" && overlay->Attr("val") != "false";
  auto* title_text = First(title, C, "tx");
  auto* deleted_title = First(chart, C, "autoTitleDeleted");
  result->automatic_title = title && !title_text &&
      (!deleted_title || deleted_title->Attr("val") == "0" || deleted_title->Attr("val") == "false");
  result->title = ChartText(title_text);
  result->title_source = binding(title_text);
  auto visible = Attr(First(chart, C, "plotVisOnly"), "val");
  result->visible_only = visible != "0" && visible != "false";
  if (auto* labels = First(chart, C, "showDLblsOverMax")) {
    const auto value = labels->Attr("val");
    result->show_labels_outside_axis = value != "0" && value != "false";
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
  auto chart_axis = [&](Node* group, const char* type) -> Node* {
    const auto ids = group->All(C, "axId");
    for (auto* axis : plot->All(C, type)) {
      auto id = Attr(First(axis, C, "axId"), "val");
      if (ids.empty() || std::ranges::any_of(ids, [&](Node* ref) { return ref->Attr("val") == id; })) return axis;
    }
    return nullptr;
  };
  auto category_for = [&](Node* group) {
    auto* category = chart_axis(group, "catAx");
    return category ? category : chart_axis(group, "dateAx");
  };
  auto* category_axis = category_for(bars);
  auto* axis = chart_axis(bars, "valAx");
  if (scatter) {
    const auto ids = bars->All(C, "axId");
    if (ids.size() != 2) return {};
    category_axis = axis = nullptr;
    for (auto* candidate : plot->All(C, "valAx")) {
      const auto id = Attr(First(candidate, C, "axId"), "val");
      if (id == ids[0]->Attr("val")) category_axis = candidate;
      if (id == ids[1]->Attr("val")) axis = candidate;
    }
    if (!category_axis || !axis || category_axis == axis) return {};
  }
  auto text_style = [&](Node* owner, OfficeChart::TextStyle inherited) {
    auto apply = [&](Node* props) {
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
      auto* para = First(body, A, "p");
      apply(First(First(para, A, "pPr"), A, "defRPr"));
      if (para && owner && owner->Is(C, "dLbl")) {
        const auto runs = para->All(A, "r");
        if (runs.size() == 1) apply(runs.front()->First(A, "rPr"));
      }
    };
    read_body(First(owner, C, "txPr"));
    read_body(First(First(owner, C, "tx"), C, "rich"));
    return inherited;
  };
  result->text_style = text_style(root, {});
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
  result->x_minor_tick = tick(category_axis, "minorTickMark");
  result->reverse_categories = reversed(category_axis);
  result->reverse_values = reversed(axis);
  auto stroke = [&](Node* owner, uint32_t fallback) {
    OfficeChart::Stroke result;
    auto* ln = First(First(owner, C, "spPr"), A, "ln");
    ReadLineDash(ln, result.dash);
    result.visible = !First(ln, A, "noFill");
    result.color = SK_ColorBLACK | fallback;
    if (auto* fill = First(ln, A, "solidFill")) result.color = color(fill, 0).value_or(result.color);
    if (auto w = ParseSheetNumber(Attr(ln, "w")))
      result.width = std::clamp(*w / 9525., 0., 2112.);
    return result;
  };
  if (First(First(root, C, "spPr"), A, "ln")) result->chart_border = stroke(root, 0);
  if (First(First(plot, C, "spPr"), A, "ln")) result->plot_border = stroke(plot, 0);
  result->category_axis_line = stroke(category_axis, 0x808080);
  result->value_axis_line = stroke(axis, 0x808080);
  result->category_grid_line = stroke(First(category_axis, C, "majorGridlines"), 0xd9d9d9);
  result->value_grid_line = stroke(First(axis, C, "majorGridlines"), 0xd9d9d9);
  result->category_grid = First(category_axis, C, "majorGridlines") != nullptr;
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
    d.crossing = Attr(First(axis_node, C, "crosses"), "val");
    d.crosses_at = number(axis_node, "crossesAt");
    d.labels = Attr(First(axis_node, C, "tickLblPos"), "val");
    if (axis_node && (axis_node->Is(C, "catAx") || axis_node->Is(C, "dateAx"))) {
      d.label_offset_percent = 100;
      auto value = Attr(First(axis_node, C, "lblOffset"), "val");
      if (value.ends_with('%')) value.pop_back();
      double percent;
      if (base::StringToDouble(value, &percent) && percent >= 0 && percent <= 1000)
        d.label_offset_percent = percent;
    }
    unsigned interval;
    if (base::StringToUint(Attr(First(axis_node, C, "tickLblSkip"), "val"), &interval) && interval)
      d.label_interval = interval;
    return d;
  };
  result->value_display = display(axis);
  result->category_display = display(category_axis);
  if (scatter) {
    result->x_minimum = number(First(category_axis, C, "scaling"), "min");
    result->x_maximum = number(First(category_axis, C, "scaling"), "max");
    result->x_major_unit = number(category_axis, "majorUnit");
    result->x_minor_unit = number(category_axis, "minorUnit");
    result->x_log_base = logarithm(category_axis);
  }
  auto apply_label = [&](Node* node, OfficeChart::DataLabel label) {
    if (!node) return label;
    for (auto [name, flag] : {std::pair{"showVal", &label.value}, {"showCatName", &label.category},
                              {"showSerName", &label.series}, {"showPercent", &label.percent}, {"delete", &label.deleted}}) {
      if (auto* setting = node->First(C, name))
        *flag = setting->Attr("val") != "0" && setting->Attr("val") != "false";
    }
    if (auto* tx = node->First(C, "tx")) {
      label.custom_text = ChartText(tx);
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
  size_t series_count = 0;
  for (const auto& child : plot->children) {
    series_count += child->All(C, "ser").size();
    if (!scatter && !pie && child.get() != bars &&
        (child->Is(C, "lineChart") || child->Is(C, "barChart") || child->Is(C, "areaChart"))) groups.push_back(child.get());
  }
  size_t total = 0;
  bool has_categories = false;
  for (auto* group : groups) {
    const bool line_group = scatter || group->Is(C, "lineChart");
    const auto scatter_style = Attr(First(group, C, "scatterStyle"), "val");
    auto* value_axis = scatter ? axis : chart_axis(group, "valAx");
    const bool secondary = value_axis && axis && value_axis != axis;
    if (secondary && !result->secondary_axis) {
      auto* second_category = category_for(group);
      result->secondary_category_display = display(second_category);
      result->secondary_reverse_categories = reversed(second_category);
      result->secondary_value_display = display(value_axis);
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
      second.minimum = number(First(value_axis, C, "scaling"), "min");
      second.maximum = number(First(value_axis, C, "scaling"), "max");
      second.major_unit = number(value_axis, "majorUnit");
      second.minor_unit = number(value_axis, "minorUnit");
      second.minor_tick = tick(value_axis, "minorTickMark");
      second.log_base = logarithm(value_axis);
      second.reversed = reversed(value_axis);
      read_format(value_axis, second.format, second.source_linked);
    }
    auto* group_category = category_for(group);
    if (group_category && group_category->Is(C, "dateAx")) {
      auto& date = result->date_axes[secondary].emplace();
      read_format(group_category, date.format, date.source_linked);
      auto unit = [](std::string_view text) {
        using Date = OfficeChart::DateAxis;
        return text == "years" ? Date::kYears : text == "months" ? Date::kMonths : Date::kDays;
      };
      auto base_unit = Attr(First(group_category, C, "baseTimeUnit"), "val");
      auto major_unit = Attr(First(group_category, C, "majorTimeUnit"), "val");
      date.automatic_base = base_unit.empty();
      date.automatic_major = major_unit.empty();
      date.base = unit(base_unit);
      date.major = major_unit.empty() ? date.base : unit(major_unit);
      date.step = number(group_category, "majorUnit");
      if (date.step && *date.step <= 0) date.step.reset();
      date.minimum = number(First(group_category, C, "scaling"), "min");
      date.maximum = number(First(group_category, C, "scaling"), "max");
    }
    const auto mode = Attr(First(group, C, "grouping"), "val");
    using Grouping = OfficeChart::Grouping;
    const auto stack = mode == "percentStacked" ? Grouping::kPercentStacked :
        mode == "stacked" ? Grouping::kStacked : Grouping::kClustered;
    const size_t group_id = result->groups.size();
    result->groups.push_back({Attr(First(scatter ? category_axis : category_for(group), C, "axId"), "val"),
        Attr(First(value_axis, C, "axId"), "val"), line_group, secondary, stack,
        Units(Attr(First(group, C, "gapWidth"), "val"), 1, 150, 0, 500),
        Units(Attr(First(group, C, "overlap"), "val"), 1, stack == Grouping::kClustered ? 0 : 100, -100, 100), group->Is(C, "areaChart")});
    auto series = group->All(C, "ser");
    std::stable_sort(series.begin(), series.end(), [](Node* a, Node* b) {
      return Units(Attr(a->First(C, "order"), "val"), 1, 0, 0, INT_MAX) <
             Units(Attr(b->First(C, "order"), "val"), 1, 0, 0, INT_MAX);
    });
    constexpr uint32_t palette[] = {0x4472c4, 0xed7d31, 0xa5a5a5, 0xffc000, 0x5b9bd5, 0x70ad47};
    for (auto* ser : series) {
      if (pie && !doughnut && !result->series.empty()) break;
      auto* value_node = ser->First(C, scatter ? "yVal" : "val");
      auto values = ChartPoints(value_node);
      auto value_source = binding(value_node);
      size_t count = values.size();
      if (value_source) {
        const auto& range = value_source->cells;
        count = std::max(count, size_t(1 + range.last.row - range.first.row + range.last.column - range.first.column));
      }
      if (!count) continue;
      auto category_source = binding(ser->First(C, "cat"));
      auto name_source = binding(ser->First(C, "tx"), true);
      if (category_source) {
        const auto& range = category_source->cells;
        count = std::max(count, size_t(1 + range.last.row - range.first.row + range.last.column - range.first.column));
      }
      total += count;
      if (total > 65536) return {};
      auto& item = result->series.emplace_back();
      item.plot_group = group_id;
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
        }
      }
      if (scatter) {
        auto* xs = ser->First(C, "xVal");
        item.x_source = binding(xs);
        if (xs) {
          for (const auto& v : ChartPoints(xs)) item.x_values.push_back(ParseSheetNumber(v));
        } else {
          for (size_t i = 0; i < count; ++i) item.x_values.emplace_back(i + 1);
        }
        if (result->category_source_linked && result->category_format.empty()) {
          auto* ref = First(xs, C, "numRef");
          auto* cache = ref ? First(ref, C, "numCache") : First(xs, C, "numLit");
          result->category_format = Value(First(cache, C, "formatCode"));
        }
      }
      item.value_source = value_source;
      item.category_source = category_source;
      item.name_source = name_source;
      auto* value_ref = First(value_node, C, "numRef");
      auto* cache = value_ref ? First(value_ref, C, "numCache") : First(value_node, C, "numLit");
      item.source_format = Value(First(cache, C, "formatCode"));
      if (secondary && result->secondary_axis->source_linked && result->secondary_axis->format.empty())
        result->secondary_axis->format = item.source_format;
      const auto accent = (result->series.size() - 1) % std::size(palette);
      auto* props = ser->First(C, "spPr");
      if (line_group) {
        if (auto* shadow = First(First(props, A, "effectLst"), A, "outerShdw"))
          item.shadow = ReadDrawingShadow(shadow, color(shadow, accent));
      }
      auto* fill = First(line_group ? First(props, A, "ln") : props, A, "solidFill");
      item.rgb = color(fill, accent).value_or(SK_ColorBLACK | base::span(palette)[accent]);
      if (group->Is(C, "areaChart") && First(props, A, "noFill")) item.rgb = SK_ColorTRANSPARENT;
      if (group->Is(C, "barChart")) {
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
            const size_t index = i % std::size(palette);
            item.slice_colors.push_back(color(nullptr, index).value_or(base::span(palette)[index]));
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
          if (auto* solid = First(First(point, C, "spPr"), A, "solidFill"))
            style.fill = color(solid, accent);
          if (style.fill || style.invert.has_value()) item.bar_points[index] = style;
        }
      }
      if (pie) {
        const auto vary = Attr(First(group, C, "varyColors"), "val");
        for (size_t i = 0; i < count; ++i) {
          const auto index = i % std::size(palette);
          item.slice_colors.push_back(vary == "0" || vary == "false" ? item.rgb :
              color(nullptr, index).value_or(base::span(palette)[index]));
        }
        for (auto* point : ser->All(C, "dPt")) {
          size_t index;
          auto* solid = First(First(point, C, "spPr"), A, "solidFill");
          if (solid && base::StringToSizeT(Attr(First(point, C, "idx"), "val"), &index) && index < count)
            item.slice_colors[index] = color(solid, index % std::size(palette)).value_or(item.slice_colors[index]);
        }
      }
      auto width = [](Node* outline, float fallback) {
        auto emu = ParseSheetNumber(Attr(outline, "w"));
        return emu ? static_cast<float>(std::clamp(*emu / 9525., 0., 2112.)) : fallback;
      };
      auto* outline = First(props, A, "ln");
      ReadLineDash(outline, item.line_dash);
      item.line_width = width(outline, 1);
      item.smooth = scatter_style == "smooth" || scatter_style == "smoothMarker";
      if (line_group) {
        auto* smooth = ser->First(C, "smooth");
        if (!smooth && !scatter) smooth = group->First(C, "smooth");
        if (smooth) item.smooth = smooth->Attr("val") != "0" && smooth->Attr("val") != "false";
      }
      item.draw_line = !First(outline, A, "noFill") &&
          (!scatter || scatter_style == "line" || scatter_style == "lineMarker" ||
           scatter_style == "smooth" || scatter_style == "smoothMarker" || outline);
      auto* marker = ser->First(C, "marker");
      auto symbol = Attr(First(marker, C, "symbol"), "val");
      item.marker = symbol.empty() ? (scatter ? scatter_style == "marker" || scatter_style == "lineMarker" ||
          scatter_style == "smoothMarker" : Attr(First(group, C, "marker"), "val") == "1") : symbol != "none";
      item.marker_symbol = symbol;
      auto* marker_props = First(marker, C, "spPr");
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
      auto labels = ChartPoints(categories, category_groups.empty() && show_levels && model.doc->format == "pptx" ? &category_groups : nullptr);
      result->categories.resize(std::max({labels.size(), count, result->categories.size()}));
      auto* category_ref = First(categories, C, "numRef");
      auto* numeric_categories = category_ref ? First(category_ref, C, "numCache") : First(categories, C, "numLit");
      if (result->date_axes[secondary]) {
        item.x_source = category_source;
        for (const auto& text : labels) {
          auto serial = ParseSheetNumber(text);
          item.x_values.push_back(serial ? serial : ExcelDateSerial(text, result->date1904));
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
          auto formatted = OfficeDocument::FormatChartTick(numeric, category_code, result->date1904);
          if (formatted) { result->categories[j] = std::move(*formatted); continue; }
        }
        result->categories[j] = base::UTF8ToUTF16(labels[j]);
      }
      for (const auto& text : values) {
        double v;
        const bool valid_number = base::StringToDouble(text, &v) && std::isfinite(v);
        if (!valid_number && !text.empty()) item.nonnumeric.insert(item.values.size());
        item.values.push_back(valid_number ? std::optional(v) : std::nullopt);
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

OfficeChart OfficeDocument::ResolveSheetChart(const OfficeChart& source) const {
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
  auto label = [&](const Block& cell, const Calculation& value, std::string_view code = {}) -> std::u16string {
    if (!value) return {};
    if (auto* number = std::get_if<double>(&value->value)) {
      auto formatted = FormatChartTick(*number, code.empty() ? CellFormatCode(cell.cell_style) : code, date1904);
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

  auto hidden = [&](const Reference& ref, size_t index) {
    if (!chart.visible_only || index >= extent(ref)) return false;
    auto address = ref->cells.first;
    if (ref->cells.last.row != address.row) address.row += index;
    else address.column += index;
    const auto& styles = worksheet_styles[ref->sheet];
    return styles.Hidden(address) || styles.filtered_rows.contains(address.row);
  };

  std::vector<bool> visible;
  bool labels_read = false;
  std::array<bool, 2> source_format_read{}, date_format_read{};
  std::erase_if(chart.series, [&](OfficeChart::Series& series) {
    linked_text(series.name_source, series.name);
    for (auto& [index, options] : series.point_labels)
      if (options.custom_text) linked_text(options.text_source, *options.custom_text);
    if (series.category_source && !labels_read) {
      labels_read = true;
      chart.categories.assign(extent(series.category_source), {});
      read(series.category_source, [&](size_t i, const Block& cell, const Calculation& value) {
        chart.categories[i] = label(cell, value, chart.category_source_linked ? std::string_view() : chart.category_format);
      });
    }
    if (series.x_source) {
      const bool secondary = chart.groups[series.plot_group].secondary;
      auto& date_axis = chart.date_axes[secondary];
      const auto cached = std::move(series.x_values);
      series.x_values.assign(extent(series.x_source), {});
      read(series.x_source, [&](size_t i, const Block& cell, const Calculation& value) {
        if (value) {
          if (auto* number = std::get_if<double>(&value->value)) series.x_values[i] = *number;
          else if (date_axis) {
            if (auto* text = std::get_if<std::u16string>(&value->value))
              series.x_values[i] = ExcelDateSerial(base::UTF16ToUTF8(*text), chart.date1904);
          }
          if (date_axis && date_axis->source_linked && !date_format_read[secondary] && series.x_values[i]) {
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
            if (!CellValueRevision() && !calculation_generation() && i < cached.size()) series.values[i] = cached[i];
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
          series.nonnumeric.insert(i);
        }
      });
    }
    size_t count = std::max(series.values.size(), extent(series.category_source));
    visible.resize(std::max(visible.size(), count));
    bool any_visible = false;
    for (size_t i = 0; i < count; ++i) {
      if (hidden(series.value_source, i) || hidden(series.category_source, i) || hidden(series.x_source, i)) {
        if (i < series.values.size()) {
          series.values[i].reset();
          series.nonnumeric.insert(i);
        }
      } else {
        visible[i] = true;
        any_visible = true;
      }
    }
    return !any_visible && count;
  });
  if (chart.series.empty()) { chart.categories.clear(); return chart; }
  // Remove a category from the axis only if it is hidden for every series.
  chart.categories.resize(std::max(chart.categories.size(), visible.size()));
  visible.resize(chart.categories.size(), true);
  size_t kept = 0;
  for (size_t i = 0; i < visible.size(); ++i) {
    if (!visible[i]) continue;
    if (chart.default_categories) chart.categories[kept] = base::NumberToString16(kept + 1);
    else if (kept != i) chart.categories[kept] = std::move(chart.categories[i]);
    ++kept;
  }
  chart.categories.resize(kept);
  for (auto& series : chart.series) {
    size_t out = 0;
    std::set<size_t> nonnumeric;
    std::map<size_t, OfficeChart::DataLabel> point_labels;
    decltype(series.bar_points) bar_points;
    decltype(series.point_formats) formats;
    for (size_t i = 0; i < series.values.size(); ++i) {
      if (!visible[i]) continue;
      series.values[out] = series.values[i];
      if (out < series.x_values.size())
        series.x_values[out] = i < series.x_values.size() ? series.x_values[i] : std::nullopt;
      if (auto it = series.point_labels.find(i); it != series.point_labels.end())
        point_labels.emplace(out, std::move(it->second));
      if (auto it = series.bar_points.find(i); it != series.bar_points.end()) bar_points.emplace(out, it->second);
      if (i < series.slice_colors.size()) series.slice_colors[out] = series.slice_colors[i];
      if (series.nonnumeric.contains(i)) nonnumeric.insert(out);
      if (auto it = series.point_formats.find(i); it != series.point_formats.end()) formats.emplace(out, std::move(it->second));
      ++out;
    }
    series.values.resize(out);
    if (!series.x_values.empty()) series.x_values.resize(std::min(out, series.x_values.size()));
    series.point_labels = std::move(point_labels);
    series.bar_points = std::move(bar_points);
    series.point_formats = std::move(formats);
    if (!series.slice_colors.empty()) series.slice_colors.resize(out);
    series.nonnumeric = std::move(nonnumeric);
  }
  return chart;
}

}  // namespace croffice
