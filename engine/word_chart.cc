#include "crOffice/engine/chart_xml.h"

#include <algorithm>
#include <cmath>

#include "base/strings/string_number_conversions.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"

namespace croffice::ooxml {
namespace {
using namespace chart_xml;
constexpr Ns C = Ns::kChart;
constexpr char kWorkbookType[] = "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet";
constexpr char kChartType[] = "application/vnd.openxmlformats-officedocument.drawingml.chart+xml";

bool BodyChild(Node* node, Node* body) {
  if (!node || !node->parent || !(node->parent == body || node->parent->Is(W, "tc"))) return false;
  for (Node* owner = node->parent; owner != body; owner = owner->parent)
    if (!owner || !(owner->Is(W, "tc") || owner->Is(W, "tr") || owner->Is(W, "tbl"))) return false;
  return true;
}

struct Drawing {
  Node* paragraph;
  Node* reference;
};

void BindChartValues(Node* owner, const std::string& formula, size_t count, bool numeric,
                     base::FunctionRef<std::string(size_t)> value) {
  owner->children.clear();
  auto* ref = owner->Add(numeric ? "numRef" : "strRef");
  ref->Add("f")->SetText(formula);
  auto* cache = ref->Add(numeric ? "numCache" : "strCache");
  if (numeric) cache->Add("formatCode")->SetText("General");
  cache->Add("ptCount")->SetAttr("val", base::NumberToString(count));
  for (size_t i = 0; i < count; ++i) {
    auto* point = cache->Add("pt");
    point->SetAttr("idx", base::NumberToString(i));
    const auto text = value(i);
    point->Add("v")->SetText(numeric ? text : EncodeSheetString(base::UTF8ToUTF16(text)), true);
  }
}

std::vector<Node*> OrderedSeries(Node* group) {
  auto series = group->All(C, "ser");
  std::stable_sort(series.begin(), series.end(), [](Node* left, Node* right) {
    return Units(Attr(Child(left, "order"), "val"), 1, 0, 0, INT_MAX) <
           Units(Attr(Child(right, "order"), "val"), 1, 0, 0, INT_MAX);
  });
  return series;
}

void WriteSeries(Node* group, const WordChartData& data, const std::string& sheet) {
  auto series = OrderedSeries(group);
  while (series.size() > data.series.size()) {
    group->Take(series.back());
    series.pop_back();
  }
  std::set<std::string> ids;
  for (auto* ser : series) ids.insert(Attr(Child(ser, "idx"), "val"));
  const auto end = base::NumberToString(data.categories.size() + 1);
  unsigned next = 0;
  for (size_t i = 0; i < data.series.size(); ++i) {
    auto* ser = i < series.size() ? series[i] :
        group->Add("ser", Before(group, " dLbls gapWidth overlap serLines axId firstSliceAng extLst "));
    if (i >= series.size()) {
      while (ids.contains(base::NumberToString(next))) ++next;
      ser->Add("idx")->SetAttr("val", base::NumberToString(next++));
    }
    Element(ser, "order", " tx spPr invertIfNegative pictureOptions explosion dPt dLbls trendline errBars cat val shape extLst ")
        ->SetAttr("val", base::NumberToString(i));
    auto col = CellAddress{1, static_cast<int>(i + 1)}.Name();
    col.pop_back();
    const auto prefix = "'" + sheet + "'!$";
    const auto& values = data.series[i];
    BindChartValues(Element(ser, "tx", " spPr invertIfNegative pictureOptions explosion dPt dLbls trendline errBars cat val shape extLst "),
                    prefix + col + "$1", 1, false, [&](size_t) { return values.name; });
    BindChartValues(Element(ser, "cat", " val shape extLst "), prefix + "A$2:$A$" + end,
                    data.categories.size(), false, [&](size_t at) { return data.categories[at]; });
    BindChartValues(Element(ser, "val", " shape extLst "), prefix + col + "$2:$" + col + "$" + end,
                    values.values.size(), true, [&](size_t at) { return base::NumberToString(values.values[at]); });
  }
}

// Relationships may be shared across stories, including headers that are outside the SDK's body scope.
bool MultipleOwners(Package& package, const std::string& target) {
  int count = 0;
  std::set<std::string> parts;
  for (const auto& [name, bytes] : package.data->parts)
    if (name.ends_with(".rels")) parts.insert(name);
  for (const auto& [name, xml] : package.xml)
    if (name.ends_with(".rels")) parts.insert(name);
  for (const auto& name : parts) {
    const auto pos = name.rfind("_rels/");
    if (pos == name.npos || !name.ends_with(".rels")) continue;
    auto owner = name.substr(0, pos) + name.substr(pos + 6, name.size() - pos - 11);
    Relationships links;
    if (!package.ReadLinks(owner, links)) return true;
    for (const auto& [id, link] : links)
      if (!link.external && link.target == target && ++count > 1) return true;
  }
  return false;
}
std::string AttachChartWorkbook(Model& model, const std::string& part, Node* chart_root, const std::string& rel_ns) {
  auto& pkg = *model.package;
  const auto dir = pkg.main.substr(0, pkg.main.rfind('/') + 1);
  unsigned number = 1;
  std::string book;
  do { book = dir + "embeddings/chartData" + base::NumberToString(number++) + ".xlsx"; }
  while (!pkg.FindPart(book).empty());
  auto* external = Element(chart_root, "externalData", " printSettings userShapes extLst ");
  if (!pkg.RegisterBinaryPart(book, kWorkbookType) || !LinkPart(model, part, external, rel_ns, "package", book)) return {};
  model.modified.insert("[Content_Types].xml");
  return book;
}

bool SetWordPointValues(Model& model, const std::string& part, Node* root, Node* group, const std::string& rel_ns,
                        const WordBodyEdit& edit, std::map<std::string, std::string>& replacements) {
  auto& pkg = *model.package;
  auto book_part = ChartWorkbookPart(pkg, part, root);
  std::unique_ptr<OfficeDocument> book;
  for (const auto& [key, value] : edit.point_values) {
    auto* series = SeriesById(group, key.first);
    auto* values = Child(series, "val");
    if (!values || !std::isfinite(value)) return false;
    if (auto* literal = Child(values, "numLit")) {
      Node* match = nullptr;
      for (auto* point : literal->All(C, "pt")) {
        size_t index;
        if (!base::StringToSizeT(point->Attr("idx"), &index) || index != key.second) continue;
        if (match) return false;
        match = point;
      }
      auto* number = Child(match, "v");
      if (!number) return false;
      if (ParseSheetNumber(number->Value()) != value) number->SetText(base::NumberToString(value));
      continue;
    }
    if (book_part.empty()) return false;
    if (!book) {
      std::unique_ptr<OfficeDocument> original;
      if (auto it = replacements.find(book_part); it != replacements.end()) {
        PackageData source;
        source.parts[book_part] = it->second;
        original = OfficeDocument::ReadChartWorkbook(source, book_part);
      } else original = OfficeDocument::ReadChartWorkbook(*pkg.data, book_part);
      if (!original) return false;
      book = original->SheetScriptSnapshot();
      book->snapshot = original->snapshot;
    }
    const auto source = ChartSourceRange(Child(values, "numRef"), *book, 0);
    if (!source || source->sheet >= book->worksheet_styles.size() || key.second >= size_t(source->cells.CellCount())) return false;
    bool changed = false;
    if (!book->SetScriptCell(source->sheet, source->cells.AddressAt(key.second),
                             base::NumberToString16(value), CellInputType::kNumber, changed)) return false;
  }
  if (!book) return true;
  auto changes = book->Changes();
  if (MultipleOwners(pkg, book_part)) {
    book_part = AttachChartWorkbook(model, part, root, rel_ns);
    if (book_part.empty()) return false;
  }
  return WriteChartWorkbook(pkg, {book_part, book->snapshot, std::make_shared<DocumentEdits>(std::move(changes))},
                            replacements, part);
}
}  // namespace

bool chart_xml::CreateEmbeddedChart(Model& model, const std::string& owner, Node* ref, const std::string& rel_ns,
                                    const std::string& drawing_ns, std::string_view type, const WordChartData& data,
                                    const ChartPresentation& display, std::map<std::string, std::string>& replacements) {
  if ((type != "columnClustered" && type != "pie") || data.categories.empty() || data.series.empty() ||
      (type == "pie" && data.series.size() != 1) ||
      std::ranges::any_of(data.series, [&](const auto& series) { return series.values.size() != data.categories.size(); })) return false;
  auto& pkg = *model.package;
  const auto part = NewPart(pkg, pkg.main, "charts/chart");
  if (!pkg.AddPart(part, "<c:chartSpace xmlns:c=\"" + ref->uri + "\"/>", kChartType) ||
      !LinkPart(model, owner, ref, rel_ns, "chart", part)) return false;
  auto* root = pkg.Part(part);
  auto* chart = root->Add("chart");
  auto* plot = chart->Add("plotArea");
  auto* group = plot->Add(type == "pie" ? "pieChart" : "barChart");
  if (type == "pie") group->Add("varyColors")->SetAttr("val", "1");
  else {
    group->Add("barDir")->SetAttr("val", "col");
    group->Add("grouping")->SetAttr("val", "clustered");
    AddAxes(plot, group);
  }
  chart->Add("legend")->Add("legendPos")->SetAttr("val", "r");
  chart->Add("plotVisOnly")->SetAttr("val", "1");
  std::string bytes, sheet;
  if (!MakeChartDataWorkbook(data, nullptr, {}, sheet, bytes)) return false;
  const auto book = AttachChartWorkbook(model, part, root, rel_ns);
  if (book.empty()) return false;
  replacements[book] = std::move(bytes);
  WriteSeries(group, data, sheet);
  SetPresentation(chart, display, drawing_ns);
  if (!SetChartDetails(group, display)) return false;
  model.modified.insert({owner, part, "[Content_Types].xml"});
  return true;
}

bool Model::WriteWordBodyEdits(const std::vector<WordBodyEdit>& edits, std::map<std::string, std::string>& replacements) {
  if (!doc->can_edit_word_charts) return false;
  auto* body = First(package->Part(package->main), W, "body");
  if (!body) return false;
  const bool strict = body->uri.starts_with("http://purl.oclc.org/");
  const std::string ns = strict ? "http://purl.oclc.org/ooxml/" : "http://schemas.openxmlformats.org/";
  const auto drawing_base = ns + (strict ? "drawingml/" : "drawingml/2006/");
  const auto wp = drawing_base + "wordprocessingDrawing";
  const auto chart_ns = drawing_base + "chart", drawing_ns = drawing_base + "main";
  const auto rel_ns = ns + (strict ? "officeDocument/relationships" : "officeDocument/2006/relationships");
  std::set<std::string> ids;
  std::map<std::string, Drawing> drawings;
  std::map<std::string, int> ref_count;
  // A resize earlier in this action may have removed the original anchor cell.
  // Resolve only bindings whose paragraphs still belong to the current XML tree.
  std::map<Node*, Node*> table_anchors;
  for (const auto& edit : edits) {
    if (edit.table_block == SIZE_MAX) continue;
    if (edit.table_block >= bindings.size() || bindings[edit.table_block].part != package->main ||
        doc->blocks[edit.table_block].table_id < 0) return false;
    table_anchors.emplace(bindings[edit.table_block].container, nullptr);
  }
  std::vector<Node*> todo{body};
  while (!todo.empty()) {
    auto* node = todo.back();
    todo.pop_back();
    if (auto target = table_anchors.find(node); target != table_anchors.end()) {
      auto* table = node;
      while (table && !table->Is(W, "tbl")) table = table->parent;
      target->second = table;
    }
    if (node->Is(C, "chart")) ++ref_count[node->Attr("id", Ns::kOfficeRel)];
    if (node->uri == wp && node->Local() == "docPr") {
      const auto id = node->Attr("id");
      const bool unique = ids.insert(id).second;
      auto* frame = node->parent.get();
      auto* ref = ChartReference(First(First(frame, A, "graphic"), A, "graphicData"));
      auto* para = frame;
      while (para && !para->Is(W, "p")) para = para->parent;
      if (!unique) drawings.erase(id);
      else if (ref && ref->Is(C, "chart") && BodyChild(para, body) && frame->parent &&
               frame->parent->parent && frame->parent->parent->Is(W, "r") &&
               frame->parent->parent->parent == para) drawings.emplace(id, Drawing{para, ref});
    }
    for (const auto& child : node->children) todo.push_back(child.get());
  }
  if (std::ranges::any_of(edits, [](const auto& edit) { return !edit.create_type.empty(); })) {
    for (const auto& [key, link] : links) {
      if (link.external || !(link.Is("header") || link.Is("footer") || link.Is("footnotes") ||
          link.Is("endnotes") || link.Is("comments"))) continue;
      if (auto* story = package->Part(link.target)) todo.push_back(story);
    }
    while (!todo.empty()) {
      auto* node = todo.back();
      todo.pop_back();
      if (node->uri == wp && node->Local() == "docPr") ids.insert(node->Attr("id"));
      for (const auto& child : node->children) todo.push_back(child.get());
    }
  }
  std::map<Node*, Node*> tails;
  unsigned next_id = 1;
  for (const auto& edit : edits) {
    Node* place = nullptr;
    if (edit.table_block != SIZE_MAX) {
      place = table_anchors.at(bindings[edit.table_block].container);
      if (!place) return false;
    } else if (!edit.anchor_chart.empty()) {
      auto found = drawings.find(edit.anchor_chart);
      if (found == drawings.end()) return false;
      place = found->second.paragraph;
    }
    Node* chart_root = nullptr;
    std::string part;
    if (place) {
      if (!BodyChild(place, body)) return false;
      auto* before = !edit.after ? place : tails.contains(place) ? tails.at(place)->Next() : place->Next();
      auto add_paragraph = [&] {
        auto* p = place->parent->Add("p", before);
        if (edit.after) tails[place] = p;
        return p;
      };
      if (!edit.paragraphs.empty()) {
        for (const auto& text : edit.paragraphs) {
          auto* run = add_paragraph()->Add("r");
          for (size_t start = 0;;) {
            auto tab = text.find('\t', start);
            run->Add("t")->SetText(text.substr(start, tab - start), true);
            if (tab == text.npos) break;
            run->Add("tab");
            start = tab + 1;
          }
        }
        modified.insert(package->main);
        continue;
      }
      if (!edit.data || (edit.create_type != "pie" && edit.create_type != "columnClustered") ||
          drawings.contains(edit.chart_id)) return false;
      auto* p = add_paragraph();
      auto* frame = Foreign(p->Add("r")->Add("drawing"), "wp:inline", wp);
      auto* extent = frame->Add("extent");
      extent->SetAttr("cx", "4572000");
      extent->SetAttr("cy", "2743200");
      while (ids.contains(base::NumberToString(next_id))) ++next_id;
      auto id = base::NumberToString(next_id++);
      ids.insert(id);
      auto* props = frame->Add("docPr");
      props->SetAttr("id", id);
      props->SetAttr("name", "Chart " + id);
      auto* graphic = Foreign(frame, "a:graphic", drawing_ns)->Add("graphicData");
      graphic->SetAttr("uri", chart_ns);
      auto* ref = Foreign(graphic, "c:chart", chart_ns);
      if (!chart_xml::CreateEmbeddedChart(*this, package->main, ref, rel_ns, drawing_ns, edit.create_type,
                                          *edit.data, edit.presentation, replacements)) return false;
      drawings.emplace(edit.chart_id, Drawing{p, ref});
      continue;
    } else {
      auto found = drawings.find(edit.chart_id);
      if (found == drawings.end()) return false;
      auto* ref = found->second.reference;
      part = LinkedPart(*package, package->main, ref, "chart");
      if (part.empty()) return false;
      if (ref_count[ref->Attr("id", Ns::kOfficeRel)] > 1 || MultipleOwners(*package, part)) {
        part = CopyPeer(*this, part, "chart");
        if (part.empty() || !LinkPart(*this, package->main, ref, rel_ns, "chart", part)) return false;
        modified.insert(package->main);
      }
      chart_root = package->Part(part);
    }
    if (!edit.category_icons.empty() && !WritePieIcons(*this, part, edit.category_icons, edit.icon_pngs, replacements)) return false;
    auto* chart = First(chart_root, C, "chart");
    auto* group = EditableChartGroup(chart);
    if (!group) return false;
    if (!edit.point_values.empty() && !SetWordPointValues(*this, part, chart_root, group, rel_ns, edit, replacements)) return false;
    if (edit.legend_text && !SetLegendText(chart, *edit.legend_text, drawing_ns)) return false;
    if (edit.fill) {
      uint32_t id = edit.fill->original_id.value_or(0);
      if (!edit.fill->original_id) {
        const auto series = OrderedSeries(group);
        if (edit.fill->series >= series.size() ||
            !base::StringToUint(Attr(Child(series[edit.fill->series], "idx"), "val"), &id)) return false;
      }
      if (!SetSeriesFill(group, {id, edit.fill->rgb, edit.fill->point, edit.fill->alpha, edit.fill->preserve_color}, drawing_ns)) return false;
    }
    if (edit.data) {
      const auto& data = *edit.data;
      if (data.categories.empty() || data.series.empty() || (group->Is(C, "pieChart") && data.series.size() != 1))
        return false;
      for (const auto& series : data.series)
        if (series.values.size() != data.categories.size()) return false;
      auto* external = Child(chart_root, "externalData");
      auto book = ChartWorkbookPart(*package, part, chart_root);
      if (external && book.empty()) return false;
      std::string storage;
      const std::string* previous = nullptr;
      if (!book.empty()) {
        auto it = replacements.find(book);
        previous = it == replacements.end() ? package->data->ReadPart(book, storage) : &it->second;
        if (!previous) return false;
      }
      std::string bytes, sheet_name;
      auto* cat = Child(Child(group, "ser"), "cat");
      auto formula = Value(Child(Child(cat, "strRef"), "f"));
      if (!MakeChartDataWorkbook(data, previous, formula, sheet_name, bytes)) return false;
      if (book.empty() || MultipleOwners(*package, book)) {
        book = AttachChartWorkbook(*this, part, chart_root, rel_ns);
        if (book.empty()) return false;
      }
      replacements[book] = std::move(bytes);
      WriteSeries(group, data, sheet_name);
    }
    SetPresentation(chart, edit.presentation, drawing_ns);
    auto display = edit.presentation;
    if (!display.details.empty()) {
      const auto ordered = OrderedSeries(group);
      for (auto& detail : display.details) {
        if (!detail.series) continue;
        if (edit.point_series_id) {
          detail.series = edit.point_series_id;
          continue;
        }
        uint32_t id;
        if (*detail.series >= ordered.size() ||
            !base::StringToUint(Attr(Child(ordered[*detail.series], "idx"), "val"), &id)) return false;
        detail.series = id;
      }
    }
    if (!SetChartDetails(group, display)) return false;
    modified.insert(part);
  }
  return true;
}
}  // namespace croffice::ooxml
