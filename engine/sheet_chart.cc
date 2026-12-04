#include "crOffice/engine/model.h"

#include <algorithm>
#include <cmath>

#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"

namespace croffice::ooxml {
namespace {
constexpr Ns C = Ns::kChart;
constexpr char kXmlns[] = "http://www.w3.org/2000/xmlns/";
constexpr char kRels[] = "http://schemas.openxmlformats.org/package/2006/relationships";

Node* Child(Node* parent, std::string_view tag) {
  if (parent) for (const auto& child : parent->children)
    if (child->uri == parent->uri && child->Local() == tag) return child.get();
  return nullptr;
}

Node* Before(Node* parent, std::string_view tags) {
  for (const auto& child : parent->children)
    if (child->uri == parent->uri && tags.find(" " + std::string(child->Local()) + " ") != tags.npos)
      return child.get();
  return nullptr;
}

Node* Element(Node* parent, std::string_view tag, std::string_view following = {}) {
  if (auto* child = Child(parent, tag)) return child;
  return parent->Add(tag, Before(parent, following));
}

// Declare the prefix locally: imported files can bind a, c or r differently.
Node* Foreign(Node* parent, std::string tag, const std::string& uri, Node* before = nullptr) {
  auto child = std::make_unique<Node>();
  child->name = tag;
  child->uri = uri;
  child->SetAttr("xmlns:" + tag.substr(0, tag.find(':')), uri, kXmlns);
  return parent->Insert(std::move(child), before);
}

std::string NewPart(Package& pkg, const std::string& directory_of, std::string_view stem) {
  const auto dir = directory_of.substr(0, directory_of.rfind('/') + 1);
  for (unsigned i = 1;; ++i) {
    auto path = dir + std::string(stem) + base::NumberToString(i) + ".xml";
    if (pkg.FindPart(path).empty()) return path;
  }
}

bool LinkPart(Model& model, const std::string& owner, Node* reference, const std::string& rel_ns,
              const std::string& role, const std::string& target) {
  auto& pkg = *model.package;
  Relationships links;
  if (!pkg.ReadLinks(owner, links)) return false;
  auto path = pkg.RelationshipPart(owner);
  if (path.empty()) {
    const size_t pos = owner.rfind('/') + 1;
    path = owner.substr(0, pos) + "_rels/" + owner.substr(pos) + ".rels";
    if (!pkg.AddPart(path, std::string("<Relationships xmlns=\"") + kRels + "\"/>",
                     "application/vnd.openxmlformats-package.relationships+xml")) return false;
  }
  auto* root = pkg.Part(path);
  if (!root) return false;
  unsigned i = 1;
  std::string id;
  do { id = "rId" + base::NumberToString(i++); } while (links.contains(id));
  auto* rel = root->Add("Relationship");
  rel->SetAttr("Id", id);
  rel->SetAttr("Type", rel_ns + "/" + role);
  rel->SetAttr("Target", "/" + target);
  const std::string prefix = reference->name.starts_with("r:") ? "officeRel" : "r";
  reference->SetAttr("xmlns:" + prefix, rel_ns, kXmlns);
  reference->SetAttr(prefix + ":id", id, rel_ns);
  model.modified.insert(path);
  return true;
}

std::string LinkedPart(Package& pkg, const std::string& owner, Node* ref, const char* role) {
  Relationships links;
  if (!ref || !pkg.ReadLinks(owner, links)) return {};
  auto it = links.find(ref->Attr("id", Ns::kOfficeRel));
  return it == links.end() || it->second.external || !it->second.Is(role) ? "" : it->second.target;
}

// Keep relationship targets relative to their original directory when one of
// several chart frames (or two worksheets sharing a drawing) is edited.
std::string CopyPeer(Model& model, const std::string& source, const std::string& stem) {
  auto& pkg = *model.package;
  const auto dest = NewPart(pkg, source, stem);
  if (!pkg.Part(source) || !pkg.AddPart(dest, pkg.xml.at(source)->Serialize(), pkg.Type(source))) return {};
  model.modified.insert(dest);
  model.modified.insert("[Content_Types].xml");
  const auto rels = pkg.RelationshipPart(source);
  if (!rels.empty()) {
    const size_t pos = dest.rfind('/') + 1;
    const auto copy = dest.substr(0, pos) + "_rels/" + dest.substr(pos) + ".rels";
    if (!pkg.Part(rels) || !pkg.AddPart(copy, pkg.xml.at(rels)->Serialize(), pkg.Type(rels))) return {};
    model.modified.insert(copy);
  }
  return dest;
}

bool SharedChart(Package& pkg, const std::set<std::string>& drawings, const std::string& path,
                 const std::string& owner, const Node& reference) {
  const auto rid = reference.Attr("id", Ns::kOfficeRel);
  for (const auto& other : drawings) {
    Relationships links;
    if (!pkg.ReadLinks(other, links)) continue;
    for (const auto& [id, rel] : links)
      if (rel.Is("chart") && !rel.external && rel.target == path && (owner != other || id != rid)) return true;
  }
  std::vector<Node*> pending{pkg.Part(owner)};
  while (!pending.empty()) {
    const auto* node = pending.back();
    pending.pop_back();
    if (node != &reference && node->Is(C, "chart") && node->Attr("id", Ns::kOfficeRel) == rid) return true;
    for (const auto& child : node->children) pending.push_back(child.get());
  }
  return false;
}

Node* FindFrame(Package& pkg, Node* drawing, const std::string& owner, const std::string& id) {
  Relationships links;
  if (!pkg.ReadLinks(owner, links)) return nullptr;
  Node* match = nullptr;
  std::vector<Node*> pending{drawing};
  while (!pending.empty()) {
    auto* node = pending.back();
    pending.pop_back();
    if (IsAlternate(*node)) {
      if (auto* branch = SelectBranch(*node, &pkg, &links)) pending.push_back(branch);
    } else if (node->uri == drawing->uri && node->Local() == "graphicFrame") {
      if (Attr(Child(Child(node, "nvGraphicFramePr"), "cNvPr"), "id") != id) continue;
      if (match) return nullptr;
      match = node;
    } else {
      for (const auto& child : node->children) pending.push_back(child.get());
    }
  }
  return match;
}

void SetMarkers(Node* anchor, CellRange range) {
  // Convert one-cell and absolute anchors in place, keeping the drawing object
  // and its nonvisual properties. Both addresses identify top-left cell edges.
  anchor->name = anchor->name.substr(0, anchor->name.rfind(':') + 1) + "twoCellAnchor";
  std::erase_if(anchor->attrs, [](const Attribute& attr) { return attr.name == "editAs"; });
  for (auto key : {"from", "to", "pos", "ext"})
    if (auto* old = Child(anchor, key)) anchor->Take(old);
  auto* before = anchor->children.empty() ? nullptr : anchor->children.front().get();
  auto write = [&](const char* tag, CellAddress cell) {
    auto* marker = anchor->Add(tag, before);
    marker->Add("col")->SetText(base::NumberToString(cell.column));
    marker->Add("colOff")->SetText("0");
    marker->Add("row")->SetText(base::NumberToString(cell.row - 1));
    marker->Add("rowOff")->SetText("0");
  };
  write("from", range.first);
  write("to", range.last);
}

void SetTitle(Node* chart, const std::string& text, const std::string& drawing_ns) {
  auto* title = Element(chart, "title", " autoTitleDeleted pivotFmts view3D floor sideWall backWall plotArea legend plotVisOnly dispBlanksAs showDLblsOverMax extLst ");
  auto* tx = Element(title, "tx", " layout overlay spPr txPr extLst ");
  // Keep the first text run's formatting when replacing a rich title.
  auto* rich = Child(tx, "rich");
  if (!rich) {
    tx->children.clear();
    rich = tx->Add("rich");
    Foreign(rich, "a:bodyPr", drawing_ns);
  }
  auto paras = rich->All(A, "p");
  auto* para = paras.empty() ? Foreign(rich, "a:p", drawing_ns) : paras.front();
  for (size_t i = 1; i < paras.size(); ++i) rich->Take(paras[i]);
  auto* first = para->First(A, "r");
  std::erase_if(para->children, [&](const auto& item) {
    return item.get() != first && (item->Is(A, "r") || item->Is(A, "br") || item->Is(A, "fld"));
  });
  if (!first) first = para->Add("r", para->First(A, "endParaRPr"));
  Element(first, "t")->SetText(text, true);
  if (auto* deleted = Child(chart, "autoTitleDeleted")) deleted->SetAttr("val", "0");
}

std::string Absolute(CellAddress at) {
  auto name = at.Name();
  name.insert(name.find_first_of("0123456789"), "$");
  return "$" + name;
}

void BindSeries(Model& model, Node* bars, const std::string& path, const SheetCommand::RangeArgument& source) {
  const auto& area = source.cells;
  auto name = EncodeSheetString(model.doc->sections[source.sheet]);
  base::ReplaceSubstringsAfterOffset(&name, 0, "'", "''");
  const auto qualifier = "'" + name + "'!";
  auto bind = [&](Node* node, bool numeric, CellRange cells) {
    node->children.clear();
    auto* ref = node->Add(numeric ? "numRef" : "strRef");
    auto formula = qualifier + Absolute(cells.first);
    if (cells.first != cells.last) formula += ":" + Absolute(cells.last);
    ref->Add("f")->SetText(formula);
    model.chart_sources.emplace(ref, Model::ChartSource{path, ref, {source.sheet, cells}});
  };
  auto series = bars->All(C, "ser");
  const auto count = static_cast<size_t>(area.Width() - 1);
  while (series.size() > count) {
    bars->Take(series.back());
    series.pop_back();
  }
  std::set<std::string> used;
  for (auto* ser : series) used.insert(Attr(ser->First(C, "idx"), "val"));
  unsigned next = 0;
  for (size_t i = 0; i < count; ++i) {
    Node* ser;
    if (i < series.size()) {
      ser = series[i];
    } else {
      ser = bars->Add("ser", Before(bars, " dLbls gapWidth overlap serLines axId extLst "));
      while (used.contains(base::NumberToString(next))) ++next;
      ser->Add("idx")->SetAttr("val", base::NumberToString(next++));
      ser->Add("order")->SetAttr("val", base::NumberToString(i));
    }
    const int col = area.first.column + 1 + static_cast<int>(i);
    CellAddress header{area.first.row, col};
    bind(Element(ser, "tx", " spPr invertIfNegative pictureOptions dPt dLbls trendline errBars cat val shape extLst "),
         false, {header, header});
    bind(Element(ser, "cat", " val shape extLst "), false,
         {{area.first.row + 1, area.first.column}, {area.last.row, area.first.column}});
    bind(Element(ser, "val", " shape extLst "), true, {{area.first.row + 1, col}, {area.last.row, col}});
  }
}

Node* ColumnChartAxis(Node* bars, bool category) {
  Node* plot = bars->parent;
  const auto refs = bars->All(C, "axId");
  Node* axis = nullptr;
  for (const auto& child : plot->children) {
    const bool matches = category ? child->Is(C, "catAx") || child->Is(C, "dateAx") : child->Is(C, "valAx");
    if (!matches) continue;
    const auto id = Attr(Child(child.get(), "axId"), "val");
    if (!refs.empty() && !std::ranges::any_of(refs, [&](const Node* ref) { return ref->Attr("val") == id; })) continue;
    if (axis) return nullptr;
    axis = child.get();
  }
  return axis;
}

void SetCategoryLabelRotation(Node* axis, int degrees, const std::string& drawing_ns) {
  auto* text = Element(axis, "txPr", " crossAx crosses crossesAt auto lblAlgn lblOffset tickLblSkip tickMarkSkip noMultiLvlLbl baseTimeUnit majorUnit majorTimeUnit minorUnit minorTimeUnit extLst ");
  auto* body = text->First(A, "bodyPr");
  if (!body) body = Foreign(text, "a:bodyPr", drawing_ns, text->children.empty() ? nullptr : text->children.front().get());
  body->SetAttr("vert", "horz");
  body->SetAttr("rot", base::NumberToString(degrees * 60000));
  if (!text->First(A, "p")) Foreign(text, "a:p", drawing_ns);
}

bool SetColumnAxes(Node* bars, const DocumentEdits::SheetChartEdit& edit, const std::string& drawing_ns) {
  if (edit.category_label_rotation || edit.category_label_interval) {
    auto* axis = ColumnChartAxis(bars, true);
    if (!axis) return false;
    if (edit.category_label_rotation) {
      const int degrees = *edit.category_label_rotation;
      if (degrees < -90 || degrees > 90) return false;
      SetCategoryLabelRotation(axis, degrees, drawing_ns);
    }
    if (edit.category_label_interval) {
      const int interval = *edit.category_label_interval;
      if (!axis->Is(C, "catAx") || interval < 0) return false;
      if (interval) Element(axis, "tickLblSkip", " tickMarkSkip noMultiLvlLbl extLst ")->SetAttr("val", base::NumberToString(interval));
      else if (auto* skip = Child(axis, "tickLblSkip")) axis->Take(skip);
    }
  }
  if (edit.value_axis.empty()) return true;
  auto* axis = ColumnChartAxis(bars, false);
  if (!axis) return false;
  auto* scaling = Element(axis, "scaling", " delete axPos majorGridlines minorGridlines title numFmt majorTickMark minorTickMark tickLblPos spPr txPr crossAx crosses crossesAt crossBetween majorUnit minorUnit dispUnits extLst ");
  const bool logarithmic = Child(scaling, "logBase") != nullptr;
  for (const auto& [tag, value] : edit.value_axis) {
    const bool unit = tag == "majorUnit";
    if (!unit && tag != "max" && tag != "min") return false;
    Node* parent = unit ? axis : scaling;
    if (!value) {
      if (auto* previous = Child(parent, tag)) parent->Take(previous);
      continue;
    }
    if (!std::isfinite(*value) || (unit && logarithmic) || ((unit || logarithmic) && *value <= 0)) return false;
    const char* following = unit ? " minorUnit dispUnits extLst " : tag == "max" ? " min extLst " : " extLst ";
    Element(parent, tag, following)->SetAttr("val", base::NumberToString(*value));
  }
  const auto low = ParseSheetNumber(Attr(Child(scaling, "min"), "val"));
  const auto high = ParseSheetNumber(Attr(Child(scaling, "max"), "val"));
  return !low || !high || (*low < *high && std::isfinite(*high - *low));
}

bool SetSeriesFill(Node* bars, const DocumentEdits::SheetChartEdit::SeriesFill& fill, const std::string& drawing_ns) {
  Node* series = nullptr;
  for (auto* candidate : bars->All(C, "ser")) {
    uint32_t id;
    if (!base::StringToUint(Attr(Child(candidate, "idx"), "val"), &id) || id != fill.id) continue;
    if (series) return false;
    series = candidate;
  }
  if (!series) return false;
  Node* owner = series;
  if (fill.point) {
    Node* point = nullptr;
    for (auto* candidate : series->All(C, "dPt")) {
      size_t id;
      if (!base::StringToSizeT(Attr(Child(candidate, "idx"), "val"), &id) || id != *fill.point) continue;
      if (point) return false;
      point = candidate;
    }
    if (!point) {
      point = series->Add("dPt", Before(series, " dLbls trendline errBars cat val shape extLst "));
      point->Add("idx")->SetAttr("val", base::NumberToString(*fill.point));
    }
    owner = point;
  }
  auto* props = Element(owner, "spPr", fill.point ? " pictureOptions extLst " :
      " invertIfNegative pictureOptions dPt dLbls trendline errBars cat val shape extLst ");
  // Replace only the fill choice. Per-point overrides, the outline and other effects survive.
  std::erase_if(props->children, [](const auto& child) {
    return child->Is(A, "noFill") || child->Is(A, "solidFill") || child->Is(A, "gradFill") ||
           child->Is(A, "blipFill") || child->Is(A, "pattFill") || child->Is(A, "grpFill");
  });
  Node* before = nullptr;
  for (const auto& child : props->children) {
    if (child->Is(A, "ln") || child->Is(A, "effectLst") || child->Is(A, "effectDag") ||
        child->Is(A, "scene3d") || child->Is(A, "sp3d") || child->Is(A, "extLst")) {
      before = child.get();
      break;
    }
  }
  auto* solid = Foreign(props, "a:solidFill", drawing_ns, before);
  solid->Add("srgbClr")->SetAttr("val", base::StringPrintf("%06X", fill.rgb));
  return true;
}

void AddAxes(Node* plot, Node* bars) {
  for (auto id : {"1", "2"}) bars->Add("axId")->SetAttr("val", id);
  for (bool category : {true, false}) {
    auto* axis = plot->Add(category ? "catAx" : "valAx");
    axis->Add("axId")->SetAttr("val", category ? "1" : "2");
    axis->Add("scaling")->Add("orientation")->SetAttr("val", "minMax");
    axis->Add("axPos")->SetAttr("val", category ? "b" : "l");
    if (!category) axis->Add("majorGridlines");
    axis->Add("crossAx")->SetAttr("val", category ? "2" : "1");
    axis->Add("crosses")->SetAttr("val", "autoZero");
    if (!category) axis->Add("crossBetween")->SetAttr("val", "between");
  }
}

}  // namespace

Node* WorksheetColumnBars(Node* chart) {
  auto* plot = First(chart, C, "plotArea");
  auto* bars = First(plot, C, "barChart");
  if (!bars || Attr(bars->First(C, "barDir"), "val") != "col") return nullptr;
  for (const auto& group : plot->children)
    if (group.get() != bars && group->Local().ends_with("Chart")) return nullptr;
  return bars;
}

bool Model::WriteSheetChart(const DocumentEdits::SheetChartEdit& edit) {
  const bool create = edit.id.empty();
  if (edit.sheet >= worksheets.size() || doc->sheet_locked[edit.sheet] ||
      (create && (!edit.source || !edit.type || !edit.placement))) return false;
  const auto& sheet_path = worksheets[edit.sheet];
  auto* sheet = package->Part(sheet_path);
  if (!sheet || !sheet->Is(S, "worksheet")) return false;
  if (auto* protection = sheet->First(S, "sheetProtection")) {
    const auto value = protection->Attr("objects");
    if (value == "1" || value == "true") return false;
  }
  if (edit.source) {
    const auto& area = edit.source->cells;
    if (edit.source->sheet >= worksheets.size() || doc->worksheet_styles[edit.source->sheet].chart_sheet ||
        !area.IsValid() || area.Width() < 2 || area.Width() > 256 || area.Height() < 2 ||
        area.Height() > 32769 || area.CellCount() > 65536) return false;
  }
  if (edit.placement && (!edit.placement->IsValid() || edit.placement->Width() < 2 || edit.placement->Height() < 2)) return false;
  if (edit.type && *edit.type != "columnClustered" && *edit.type != "columnStacked") return false;
  const bool strict = sheet->uri.starts_with("http://purl.oclc.org/");
  const std::string ns = strict ? "http://purl.oclc.org/ooxml/" : "http://schemas.openxmlformats.org/";
  const auto drawing_base = ns + (strict ? "drawingml/" : "drawingml/2006/");
  const auto drawing_ns = drawing_base + "main";
  const auto chart_ns = drawing_base + "chart";
  const auto rel_ns = ns + (strict ? "officeDocument/relationships" : "officeDocument/2006/relationships");
  auto* drawing_ref = sheet->First(S, "drawing");
  auto drawing_path = LinkedPart(*package, sheet_path, drawing_ref, "drawing");
  if (!drawing_ref && create) {
    drawing_path = NewPart(*package, package->main, "drawings/drawing");
    if (!package->AddPart(drawing_path, "<xdr:wsDr xmlns:xdr=\"" + drawing_base + "spreadsheetDrawing\"/>",
                          "application/vnd.openxmlformats-officedocument.drawing+xml")) return false;
    drawing_ref = sheet->Add("drawing", Before(sheet, " legacyDrawing legacyDrawingHF drawingHF picture oleObjects controls webPublishItems tableParts extLst "));
    if (!LinkPart(*this, sheet_path, drawing_ref, rel_ns, "drawing", drawing_path)) return false;
    modified.insert(sheet_path);
  }
  std::set<std::string> drawing_parts;
  bool shared_drawing = false;
  for (const auto& other : worksheets) {
    const auto part = LinkedPart(*package, other, First(package->Part(other), S, "drawing"), "drawing");
    if (part.empty()) continue;
    drawing_parts.insert(part);
    shared_drawing |= other != sheet_path && part == drawing_path;
  }
  if (shared_drawing) {
    drawing_path = CopyPeer(*this, drawing_path, "drawing");
    if (drawing_path.empty() || !LinkPart(*this, sheet_path, drawing_ref, rel_ns, "drawing", drawing_path)) return false;
    modified.insert(sheet_path);
    drawing_parts.insert(drawing_path);
  }
  auto* drawing = drawing_path.empty() ? nullptr : package->Part(drawing_path);
  if (!drawing || drawing->Local() != "wsDr") return false;
  Node* anchor = nullptr;
  std::string path;
  if (create) {
    std::set<std::string> ids;
    std::vector<Node*> nodes{drawing};
    while (!nodes.empty()) {
      auto* node = nodes.back();
      nodes.pop_back();
      if (node->Local() == "cNvPr") ids.insert(node->Attr("id"));
      for (const auto& child : node->children) nodes.push_back(child.get());
    }
    unsigned id = 1;
    while (ids.contains(base::NumberToString(id))) ++id;
    anchor = drawing->Add("twoCellAnchor", Child(drawing, "extLst"));
    auto* frame = anchor->Add("graphicFrame");
    frame->SetAttr("macro", "");
    auto* nv = frame->Add("nvGraphicFramePr");
    auto* props = nv->Add("cNvPr");
    props->SetAttr("id", base::NumberToString(id));
    props->SetAttr("name", "Chart " + base::NumberToString(id));
    nv->Add("cNvGraphicFramePr");
    auto* transform = frame->Add("xfrm");
    auto* off = Foreign(transform, "a:off", drawing_ns);
    off->SetAttr("x", "0");
    off->SetAttr("y", "0");
    auto* extent = Foreign(transform, "a:ext", drawing_ns);
    extent->SetAttr("cx", "0");
    extent->SetAttr("cy", "0");
    auto* data = Foreign(frame, "a:graphic", drawing_ns)->Add("graphicData");
    data->SetAttr("uri", chart_ns);
    auto* ref = Foreign(data, "c:chart", chart_ns);
    path = NewPart(*package, package->main, "charts/chart");
    if (!package->AddPart(path, "<c:chartSpace xmlns:c=\"" + chart_ns + "\"/>",
                          "application/vnd.openxmlformats-officedocument.drawingml.chart+xml") ||
        !LinkPart(*this, drawing_path, ref, rel_ns, "chart", path)) return false;
    anchor->Add("clientData");
    auto* chart = package->Part(path)->Add("chart");
    auto* plot = chart->Add("plotArea");
    auto* bars = plot->Add("barChart");
    bars->Add("barDir")->SetAttr("val", "col");
    AddAxes(plot, bars);
    chart->Add("legend")->Add("legendPos")->SetAttr("val", "r");
    chart->Add("plotVisOnly")->SetAttr("val", "1");
    modified.insert("[Content_Types].xml");
  } else {
    auto* frame = FindFrame(*package, drawing, drawing_path, edit.id);
    if (!frame) return false;
    anchor = frame->parent;
    while (anchor && anchor->Local() != "twoCellAnchor" && anchor->Local() != "oneCellAnchor" &&
           anchor->Local() != "absoluteAnchor") {
      if (edit.placement && anchor->Local() == "grpSp") return false;
      anchor = anchor->parent;
    }
    if (!anchor || anchor->uri != drawing->uri) return false;
    if (edit.ChangesChartPart()) {
      auto* data = First(First(frame, A, "graphic"), A, "graphicData");
      auto* reference = First(data, C, "chart");
      path = LinkedPart(*package, drawing_path, reference, "chart");
      if (path.empty()) return false;
      if (SharedChart(*package, drawing_parts, path, drawing_path, *reference)) {
        path = CopyPeer(*this, path, "chart");
        if (path.empty() || !LinkPart(*this, drawing_path, reference, rel_ns, "chart", path)) return false;
        modified.insert(drawing_path);
      }
    }
  }
  if (edit.placement) {
    SetMarkers(anchor, *edit.placement);
    modified.insert(drawing_path);
  }
  if (!edit.ChangesChartPart()) return true;
  auto* chart = First(package->Part(path), C, "chart");
  if (!chart) return false;
  // The imported references borrow XML nodes. Release them before replacing
  // titles or series, then register the new references for cache generation.
  if (edit.source || edit.title)
    std::erase_if(chart_sources, [&](const auto& entry) { return entry.second.part == path; });
  if (edit.title) SetTitle(chart, *edit.title, drawing_ns);
  if (edit.legend_visible == false) {
    if (auto* legend = Child(chart, "legend")) chart->Take(legend);
  } else if (edit.legend_position || edit.legend_visible) {
    auto* legend = Element(chart, "legend", " plotVisOnly dispBlanksAs showDLblsOverMax extLst ");
    if (edit.legend_position) {
      Element(legend, "legendPos", " legendEntry layout overlay spPr txPr extLst ")->SetAttr("val", *edit.legend_position);
      if (auto* layout = Child(legend, "layout"))
        if (auto* manual = Child(layout, "manualLayout")) layout->Take(manual);
    }
  }
  if (edit.type || edit.source || edit.label_values || edit.category_label_rotation ||
      edit.category_label_interval || !edit.value_axis.empty() || edit.series_fill) {
    auto* bars = WorksheetColumnBars(chart);
    if (!bars || !SetColumnAxes(bars, edit, drawing_ns)) return false;
    if (edit.series_fill && !SetSeriesFill(bars, *edit.series_fill, drawing_ns)) return false;
    if (edit.type) {
      const bool stacked = *edit.type == "columnStacked";
      Element(bars, "grouping", " varyColors ser dLbls gapWidth overlap serLines axId extLst ")->SetAttr("val", stacked ? "stacked" : "clustered");
      Element(bars, "overlap", " serLines axId extLst ")->SetAttr("val", stacked ? "100" : "0");
    }
    if (edit.source) {
      BindSeries(*this, bars, path, *edit.source);
      if (!WriteChartCaches({}, true, path)) return false;
    }
    if (edit.label_values) {
      const bool show = *edit.label_values;
      auto set_value = [&](Node* labels) {
        if (auto* deleted = Child(labels, "delete")) {
          if (!show && deleted->Attr("val") != "0" && deleted->Attr("val") != "false") return;
          labels->Take(deleted);
        }
        Element(labels, "showVal", " showCatName showSerName showPercent showBubbleSize separator showLeaderLines leaderLines extLst ")
            ->SetAttr("val", show ? "1" : "0");
      };
      auto apply = [&](Node* labels) {
        if (!labels) return;
        set_value(labels);
        for (const auto& child : labels->children)
          if (child->Is(C, "dLbl")) set_value(child.get());
      };
      apply(show ? Element(bars, "dLbls", " gapWidth overlap serLines axId extLst ") : Child(bars, "dLbls"));
      for (const auto& series : bars->children)
        if (series->Is(C, "ser")) apply(Child(series.get(), "dLbls"));
    }
  }
  modified.insert(path);
  return true;
}
}  // namespace croffice::ooxml
