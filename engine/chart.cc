#include "crOffice/engine/model.h"

#include <algorithm>
#include <cmath>

#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"

namespace croffice::ooxml {
namespace {
constexpr auto C = Ns::kChart;

// Chart caches contain indexed points. An absent point is a gap, so keep
// indices when the producer omits a category or a numeric value.
std::vector<std::string> ChartPoints(Node* source) {
  if (!source) return {};
  Node* cache = nullptr;
  for (const auto& node : source->children) {
    if (node->Is(C, "strRef")) cache = node->First(C, "strCache");
    else if (node->Is(C, "numRef")) cache = node->First(C, "numCache");
    else if (node->Is(C, "strLit") || node->Is(C, "numLit")) cache = node.get();
    if (cache) break;
  }
  if (!cache) return {};
  size_t count;
  if (!base::StringToSizeT(Attr(cache->First(C, "ptCount"), "val"), &count) || count > 32768) return {};
  std::vector<std::string> points(count);
  for (auto* point : cache->All(C, "pt")) {
    size_t index;
    if (base::StringToSizeT(point->Attr("idx"), &index) && index < count)
      points[index] = base::UTF16ToUTF8(DecodeSheetString(Value(point->First(C, "v"))));
  }
  return points;
}

}  // namespace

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
  if (!bars) bars = First(plot, C, "pieChart");
  if (!bars) return {};
  const auto direction = Attr(First(bars, C, "barDir"), "val");
  const bool line = bars->Is(C, "lineChart");
  const bool pie = bars->Is(C, "pieChart");
  if (!pie && !line && direction != "bar" && direction != "col") return {};
  auto grouping = Attr(bars->First(C, "grouping"), "val");
  auto result = std::make_shared<OfficeChart>();
  result->line = line;
  result->pie = pie;
  result->first_slice_angle = Units(Attr(First(bars, C, "firstSliceAng"), "val"), 1, 0, 0, 360);
  const auto epoch = Attr(First(root, C, "date1904"), "val");
  result->date1904 = epoch == "1" || epoch == "true";
  auto binding = [&](Node* source) -> OfficeChart::Reference {
    if (!sheet || !source) return {};
    auto* ref = First(source, C, "numRef");
    if (!ref) ref = First(source, C, "strRef");
    const auto formula = Value(First(ref, C, "f"));
    std::string_view address = formula;
    size_t target = *sheet;
    if (!ResolveSheetQualifier(address, *model.doc, target)) return {};
    auto colon = address.find(':');
    auto first = CellBoundReference::Parse(address.substr(0, colon));
    auto last = colon == address.npos ? first : CellBoundReference::Parse(address.substr(colon + 1));
    if (!first || !last) return {};
    CellRange cells{first->address, last->address};
    if (!cells.IsValid() || (cells.first.row != cells.last.row && cells.first.column != cells.last.column) ||
        cells.last.row - cells.first.row >= 32768) return {};
    SheetCommand::RangeArgument range{target, cells};
    if (model.saving) model.chart_sources.try_emplace(ref, Model::ChartSource{rel->second.target, ref, range});
    return range;
  };
  result->title_source = binding(First(First(chart, C, "title"), C, "tx"));
  auto visible = Attr(First(chart, C, "plotVisOnly"), "val");
  result->visible_only = visible != "0" && visible != "false";
  auto* blanks_node = First(chart, C, "dispBlanksAs");
  auto blanks = Attr(blanks_node, "val");
  if (blanks == "span") result->blanks = OfficeChart::Blanks::kSpan;
  if (blanks == "zero" || (blanks_node && blanks.empty())) result->blanks = OfficeChart::Blanks::kZero;
  if (grouping == "stacked") result->grouping = OfficeChart::Grouping::kStacked;
  else if (grouping == "percentStacked") result->grouping = OfficeChart::Grouping::kPercentStacked;
  else if (!grouping.empty() && grouping != "clustered" && grouping != "standard") return {};
  auto* title = First(First(First(chart, C, "title"), C, "tx"), C, "rich");
  if (title) for (auto* para : title->All(A, "p")) {
    if (!result->title.empty()) result->title += u' ';
    for (auto* run : para->All(A, "r")) result->title += base::UTF8ToUTF16(Value(run->First(A, "t")));
  }
  if (result->title.empty()) {
    for (const auto& part : ChartPoints(First(First(chart, C, "title"), C, "tx"))) {
      if (part.empty()) continue;
      if (!result->title.empty()) result->title += u' ';
      result->title += base::UTF8ToUTF16(part);
    }
  }
  if (auto* legend = chart->First(C, "legend")) {
    result->legend = true;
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
  auto* category_axis = chart_axis(bars, "catAx");
  auto* axis = chart_axis(bars, "valAx");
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
  result->vertical = line || direction == "col";
  auto tick = [](Node* axis_node) {
    const auto mark = Attr(First(axis_node, C, "majorTickMark"), "val");
    using Tick = OfficeChart::Tick;
    if (mark == "in") return Tick::kIn;
    if (mark == "out") return Tick::kOut;
    if (mark == "cross") return Tick::kCross;
    return Tick::kNone;
  };
  result->category_tick = tick(category_axis);
  result->value_tick = tick(axis);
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
  result->log_base = logarithm(axis);
  result->minimum = number(First(axis, C, "scaling"), "min");
  result->maximum = number(First(axis, C, "scaling"), "max");
  result->major_unit = number(axis, "majorUnit");
  std::vector<Node*> groups{bars};
  for (const auto& child : plot->children)
    if (child.get() != bars && (child->Is(C, "lineChart") || child->Is(C, "barChart"))) groups.push_back(child.get());
  size_t total = 0;
  bool has_categories = false;
  for (auto* group : groups) {
    const bool line_group = group->Is(C, "lineChart");
    auto* value_axis = chart_axis(group, "valAx");
    const bool secondary = value_axis && axis && value_axis != axis;
    if (secondary && !result->secondary_axis) {
      auto& second = result->secondary_axis.emplace();
      second.minimum = number(First(value_axis, C, "scaling"), "min");
      second.maximum = number(First(value_axis, C, "scaling"), "max");
      second.major_unit = number(value_axis, "majorUnit");
      second.log_base = logarithm(value_axis);
      second.reversed = reversed(value_axis);
      read_format(value_axis, second.format, second.source_linked);
    }
    const auto mode = Attr(First(group, C, "grouping"), "val");
    using Grouping = OfficeChart::Grouping;
    const auto stack = mode == "percentStacked" ? Grouping::kPercentStacked :
        mode == "stacked" ? Grouping::kStacked : Grouping::kClustered;
    const size_t group_id = result->groups.size();
    result->groups.push_back({Attr(First(chart_axis(group, "catAx"), C, "axId"), "val"),
        Attr(First(value_axis, C, "axId"), "val"), line_group, secondary, stack,
        Units(Attr(First(group, C, "gapWidth"), "val"), 1, 150, 0, 500),
        Units(Attr(First(group, C, "overlap"), "val"), 1, stack == Grouping::kClustered ? 0 : 100, -100, 100)});
    auto series = group->All(C, "ser");
    std::stable_sort(series.begin(), series.end(), [](Node* a, Node* b) {
      return Units(Attr(a->First(C, "order"), "val"), 1, 0, 0, INT_MAX) <
             Units(Attr(b->First(C, "order"), "val"), 1, 0, 0, INT_MAX);
    });
    constexpr uint32_t palette[] = {0x4472c4, 0xed7d31, 0xa5a5a5, 0xffc000, 0x5b9bd5, 0x70ad47};
    for (auto* ser : series) {
      if (pie && !result->series.empty()) break;
      auto values = ChartPoints(ser->First(C, "val"));
      auto value_source = binding(ser->First(C, "val"));
      size_t count = values.size();
      if (value_source) {
        const auto& range = value_source->cells;
        count = std::max(count, size_t(1 + range.last.row - range.first.row + range.last.column - range.first.column));
      }
      if (!count) continue;
      auto category_source = binding(ser->First(C, "cat"));
      auto name_source = binding(ser->First(C, "tx"));
      if (category_source) {
        const auto& range = category_source->cells;
        count = std::max(count, size_t(1 + range.last.row - range.first.row + range.last.column - range.first.column));
      }
      if (name_source && name_source->cells.first != name_source->cells.last) name_source.reset();
      total += count;
      if (total > 65536) return {};
      auto& item = result->series.emplace_back();
      item.plot_group = group_id;
      item.value_source = value_source;
      item.category_source = category_source;
      item.name_source = name_source;
      auto* value_ref = First(ser->First(C, "val"), C, "numRef");
      auto* cache = value_ref ? First(value_ref, C, "numCache") : First(ser->First(C, "val"), C, "numLit");
      item.source_format = Value(First(cache, C, "formatCode"));
      if (secondary && result->secondary_axis->source_linked && result->secondary_axis->format.empty())
        result->secondary_axis->format = item.source_format;
      const auto accent = (result->series.size() - 1) % std::size(palette);
      auto* props = ser->First(C, "spPr");
      auto* fill = First(line_group ? First(props, A, "ln") : props, A, "solidFill");
      item.rgb = color(fill, accent).value_or(base::span(palette)[accent]);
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
      item.line_width = width(outline, 1);
      item.draw_line = !First(outline, A, "noFill");
      auto* marker = ser->First(C, "marker");
      auto symbol = Attr(First(marker, C, "symbol"), "val");
      item.marker = symbol.empty() ? Attr(First(group, C, "marker"), "val") == "1" : symbol != "none";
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
      auto labels = ChartPoints(categories);
      result->categories.resize(std::max({labels.size(), values.size(), result->categories.size()}));
      auto* category_ref = First(categories, C, "numRef");
      auto* numeric_categories = category_ref ? First(category_ref, C, "numCache") : First(categories, C, "numLit");
      auto category_code = result->category_format;
      if (numeric_categories && result->category_source_linked) {
        auto source_code = Value(First(numeric_categories, C, "formatCode"));
        if (!source_code.empty()) category_code = std::move(source_code);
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
  std::array<bool, 2> source_format_read{};
  std::erase_if(chart.series, [&](OfficeChart::Series& series) {
    linked_text(series.name_source, series.name);
    if (series.category_source && !labels_read) {
      labels_read = true;
      chart.categories.assign(extent(series.category_source), {});
      read(series.category_source, [&](size_t i, const Block& cell, const Calculation& value) {
        chart.categories[i] = label(cell, value, chart.category_source_linked ? std::string_view() : chart.category_format);
      });
    }
    if (series.value_source) {
      const auto cached = std::move(series.values);
      series.values.assign(extent(series.value_source), {});
      series.nonnumeric.clear();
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
      if (hidden(series.value_source, i) || hidden(series.category_source, i)) {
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
    for (size_t i = 0; i < series.values.size(); ++i) {
      if (!visible[i]) continue;
      series.values[out] = series.values[i];
      if (i < series.slice_colors.size()) series.slice_colors[out] = series.slice_colors[i];
      if (series.nonnumeric.contains(i)) nonnumeric.insert(out);
      ++out;
    }
    series.values.resize(out);
    if (!series.slice_colors.empty()) series.slice_colors.resize(out);
    series.nonnumeric = std::move(nonnumeric);
  }
  return chart;
}

}  // namespace croffice
