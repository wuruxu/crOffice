#include "crOffice/engine/chart_xml.h"

#include <algorithm>
#include <cmath>

#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"

namespace croffice::ooxml {
namespace chart_xml {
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

Node* Element(Node* parent, std::string_view tag, std::string_view following) {
  if (auto* child = Child(parent, tag)) return child;
  return parent->Add(tag, Before(parent, following));
}

// Declare the prefix locally: imported files can bind a, c or r differently.
Node* Foreign(Node* parent, std::string tag, const std::string& uri, Node* before) {
  auto child = std::make_unique<Node>();
  child->name = tag;
  child->uri = uri;
  child->SetAttr("xmlns:" + tag.substr(0, tag.find(':')), uri, kXmlns);
  return parent->Insert(std::move(child), before);
}

std::string NewPart(Package& pkg, const std::string& directory_of, std::string_view stem, std::string_view extension) {
  const auto dir = directory_of.substr(0, directory_of.rfind('/') + 1);
  for (unsigned i = 1;; ++i) {
    auto path = dir + std::string(stem) + base::NumberToString(i) + std::string(extension);
    if (pkg.FindPart(path).empty()) return path;
  }
}

bool LinkPart(Model& model, const std::string& owner, Node* reference, const std::string& rel_ns,
              const std::string& role, const std::string& target, std::string_view attribute, bool external) {
  auto& pkg = *model.package;
  Relationships links;
  if (!pkg.ReadLinks(owner, links)) return false;
  auto path = pkg.RelationshipPart(owner);
  if (path.empty()) {
    const size_t pos = owner.rfind('/') + 1;
    path = owner.substr(0, pos) + "_rels/" + owner.substr(pos) + ".rels";
    if (!pkg.AddPart(path, std::string("<Relationships xmlns=\"") + kRels + "\"/>",
                     "application/vnd.openxmlformats-package.relationships+xml")) return false;
    model.modified.insert("[Content_Types].xml");
  }
  auto* root = pkg.Part(path);
  if (!root) return false;
  unsigned i = 1;
  std::string id;
  do { id = "rId" + base::NumberToString(i++); } while (links.contains(id));
  auto* rel = root->Add("Relationship");
  rel->SetAttr("Id", id);
  rel->SetAttr("Type", rel_ns + "/" + role);
  rel->SetAttr("Target", external ? target : "/" + target);
  if (external) rel->SetAttr("TargetMode", "External");
  if (reference) {
    const std::string prefix = reference->name.starts_with("r:") ? "officeRel" : "r";
    reference->SetAttr("xmlns:" + prefix, rel_ns, kXmlns);
    reference->SetAttr(prefix + ":" + std::string(attribute), id, rel_ns);
  }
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
  const auto dest = NewPart(pkg, source, stem, pkg.Type(source) == "application/vnd.openxmlformats-officedocument.vmlDrawing" ? ".vml" : ".xml");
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
      ser = bars->Add("ser", Before(bars, " dLbls gapWidth overlap serLines axId firstSliceAng extLst "));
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

bool SetLegendText(Node* chart, const ChartLegendText& edit, const std::string& drawing_ns) {
  auto* legend = Child(chart, "legend");
  if (!legend) return false;
  Node* entry = nullptr;
  for (auto* item : legend->All(C, "legendEntry")) {
    size_t index;
    if (!base::StringToSizeT(Attr(Child(item, "idx"), "val"), &index)) return false;
    if (index != edit.index) continue;
    if (entry) return false;
    entry = item;
  }
  if (!entry) {
    entry = legend->Add("legendEntry", Before(legend, " layout overlay spPr txPr extLst "));
    entry->Add("idx")->SetAttr("val", base::NumberToString(edit.index));
  }
  if (auto* deleted = Child(entry, "delete")) {
    if (deleted->Attr("val") != "0" && deleted->Attr("val") != "false") return false;
    entry->Take(deleted);
  }
  auto* text = Element(entry, "txPr", " extLst ");
  if (!First(text, A, "bodyPr")) Foreign(text, "a:bodyPr", drawing_ns, text->children.empty() ? nullptr : text->children.front().get());
  auto paragraphs = text->All(A, "p");
  if (paragraphs.empty()) paragraphs.push_back(Foreign(text, "a:p", drawing_ns));
  for (auto* paragraph : paragraphs) {
    auto* props = Element(paragraph, "pPr", " r br fld endParaRPr ");
    auto* font = Element(props, "defRPr", " extLst ");
    if (edit.bold) font->SetAttr("b", *edit.bold ? "1" : "0");
    if (edit.color) {
      std::erase_if(font->children, [](const auto& node) {
        return node->Is(A, "noFill") || node->Is(A, "solidFill") || node->Is(A, "gradFill") ||
               node->Is(A, "blipFill") || node->Is(A, "pattFill") || node->Is(A, "grpFill");
      });
      auto* solid = Element(font, "solidFill", " effectLst effectDag highlight uLnTx uLn uFillTx uFill latin ea cs sym hlinkClick hlinkMouseOver rtl extLst ");
      solid->Add("srgbClr")->SetAttr("val", base::StringPrintf("%06X", *edit.color));
    }
  }
  return true;
}

bool SetPaintAlpha(Node* paint, int alpha) {
  auto apply = [alpha](Node* parent) {
    for (auto& node : parent->children) {
      if (!node->Is(A, "srgbClr") && !node->Is(A, "schemeClr") && !node->Is(A, "scrgbClr") &&
          !node->Is(A, "hslClr") && !node->Is(A, "sysClr") && !node->Is(A, "prstClr")) continue;
      std::erase_if(node->children, [](const auto& item) {
        return item->Is(A, "alpha") || item->Is(A, "alphaMod") || item->Is(A, "alphaOff");
      });
      node->Add("alpha")->SetAttr("val", base::NumberToString(alpha));
      return true;
    }
    return false;
  };
  if (paint->Is(A, "solidFill")) return apply(paint);
  auto* list = First(paint, A, "gsLst");
  if (!list) return false;
  const auto stops = list->All(A, "gs");
  return !stops.empty() && std::ranges::all_of(stops, apply);
}

Node* SeriesById(Node* group, uint32_t requested) {
  Node* series = nullptr;
  for (auto* candidate : group->All(C, "ser")) {
    uint32_t id;
    if (!base::StringToUint(Attr(Child(candidate, "idx"), "val"), &id) || id != requested) continue;
    if (series) return nullptr;
    series = candidate;
  }
  return series;
}

Node* IndexedElement(Node* parent, const char* name, size_t index, std::string_view following) {
  Node* match = nullptr;
  for (auto* candidate : parent->All(C, name)) {
    size_t id;
    if (!base::StringToSizeT(Attr(Child(candidate, "idx"), "val"), &id) || id != index) continue;
    if (match) return nullptr;
    match = candidate;
  }
  if (!match) {
    match = parent->Add(name, Before(parent, following));
    match->Add("idx")->SetAttr("val", base::NumberToString(index));
  }
  return match;
}

bool SetSeriesFill(Node* bars, const ChartSeriesFill& fill, const std::string& drawing_ns) {
  auto* series = SeriesById(bars, fill.id);
  if (!series) return false;
  auto* owner = fill.point ? IndexedElement(series, "dPt", *fill.point, " dLbls trendline errBars cat val shape extLst ") : series;
  if (!owner) return false;
  auto* props = Element(owner, "spPr", fill.point ? " pictureOptions extLst " :
      " invertIfNegative pictureOptions explosion dPt dLbls trendline errBars cat val shape extLst ");
  if (fill.preserve_color && fill.alpha) {
    for (auto tag : {"solidFill", "gradFill"})
      if (auto* paint = First(props, A, tag)) return SetPaintAlpha(paint, *fill.alpha);
    if (auto* image = First(props, A, "blipFill")) {
      auto* blip = First(image, A, "blip");
      if (!blip) return false;
      if (auto* old = First(blip, A, "alphaModFix")) blip->Take(old);
      blip->Add("alphaModFix", First(blip, A, "extLst"))->SetAttr("amt", base::NumberToString(*fill.alpha));
      return true;
    }
    if (First(props, A, "pattFill") || First(props, A, "grpFill") || First(props, A, "noFill")) return false;
  }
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
  auto* color = solid->Add("srgbClr");
  color->SetAttr("val", base::StringPrintf("%06X", fill.rgb));
  return !fill.alpha || SetPaintAlpha(solid, *fill.alpha);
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

void SetPresentation(Node* chart, const ChartPresentation& edit, const std::string& drawing_ns) {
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
}

bool SetChartDetails(Node* group, const ChartPresentation& edit) {
  const bool pie = group->Is(C, "pieChart");
  if (edit.first_slice_angle) {
    const int angle = *edit.first_slice_angle;
    if (!pie || angle < 0 || angle >= 360) return false;
    Element(group, "firstSliceAng", " extLst ")->SetAttr("val", base::NumberToString(angle));
  }
  constexpr std::string_view after_labels = " trendline errBars cat val shape gapWidth overlap serLines axId firstSliceAng extLst ";
  constexpr std::string_view label_fields = " numFmt spPr txPr dLblPos showLegendKey showVal showCatName showSerName showPercent showBubbleSize separator showLeaderLines leaderLines extLst ";
  for (const auto& change : edit.details) {
    auto* series = change.series ? SeriesById(group, *change.series) : nullptr;
    if (change.series && !series) return false;
    if (change.explosion) {
      if (!series || !pie || *change.explosion < 0 || *change.explosion > 400) return false;
      auto* point = IndexedElement(series, "dPt", change.point, " dLbls cat val extLst ");
      if (!point) return false;
      Element(point, "explosion", " spPr pictureOptions extLst ")->SetAttr("val", base::NumberToString(*change.explosion));
      continue;
    }
    const auto& patch = change.labels;
    if (patch.percentage && !pie) return false;
    const bool show = patch.value.value_or(false) || patch.category.value_or(false) || patch.percentage.value_or(false);
    auto apply = [&](Node* labels) {
      if (auto* deleted = Child(labels, "delete")) {
        if (!show && deleted->Attr("val") != "0" && deleted->Attr("val") != "false") return;
        labels->Take(deleted);
      }
      auto field = [&](const char* tag) {
        const auto tail = label_fields.substr(label_fields.find(std::string(" ") + tag + " ") + std::string_view(tag).size() + 1);
        return Element(labels, tag, tail);
      };
      if (patch.value) field("showVal")->SetAttr("val", *patch.value ? "1" : "0");
      if (patch.category) field("showCatName")->SetAttr("val", *patch.category ? "1" : "0");
      if (patch.percentage) field("showPercent")->SetAttr("val", *patch.percentage ? "1" : "0");
      if (patch.position) {
        if (auto* layout = Child(labels, "layout"))
          if (auto* manual = Child(layout, "manualLayout")) layout->Take(manual);
        field("dLblPos")->SetAttr("val", *patch.position);
      }
      if (patch.separator) field("separator")->SetText(*patch.separator, true);
      if (patch.number_format) {
        auto* fmt = field("numFmt");
        fmt->SetAttr("formatCode", *patch.number_format);
        fmt->SetAttr("sourceLinked", "0");
      }
    };
    if (series) {
      auto* labels = Element(series, "dLbls", after_labels);
      auto* label = IndexedElement(labels, "dLbl", change.point, " delete numFmt spPr txPr dLblPos showLegendKey showVal showCatName showSerName showPercent showBubbleSize separator showLeaderLines leaderLines extLst ");
      if (!label) return false;
      apply(label);
    } else {
      for (auto* owner : group->All(C, "ser")) {
        if (auto* labels = Child(owner, "dLbls")) {
          apply(labels);
          for (auto* label : labels->All(C, "dLbl")) apply(label);
        }
      }
      auto* labels = Element(group, "dLbls", after_labels);
      apply(labels);
      for (auto* label : labels->All(C, "dLbl")) apply(label);
    }
  }
  return true;
}

// A centered, picture-filled data label stays attached to its category when the chart is resized or recalculated.
bool WritePieIcons(Model& model, const std::string& part, const std::map<size_t, std::string>& icons,
                   const std::map<std::string, std::string>& pngs, std::map<std::string, std::string>& replacements) {
  constexpr Ns chart_ns = Ns::kChart;
  auto& pkg = *model.package;
  auto* group = EditableChartGroup(First(pkg.Part(part), chart_ns, "chart"));
  if (!group || !group->Is(chart_ns, "pieChart") || group->All(chart_ns, "ser").size() != 1) return false;
  auto* series = group->First(chart_ns, "ser");
  const std::string drawing = group->uri.starts_with("http://purl.") ? "http://purl.oclc.org/ooxml/drawingml/main" :
      "http://schemas.openxmlformats.org/drawingml/2006/main";
  const std::string rel_ns = group->uri.starts_with("http://purl.") ? "http://purl.oclc.org/ooxml/officeDocument/relationships" :
      "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
  Relationships links;
  if (!pkg.ReadLinks(part, links)) return false;
  std::map<std::string, std::string> image_ids;
  for (const auto& [rid, link] : links)
    if (!link.external && link.Is("image")) image_ids.emplace(link.target, rid);
  auto* labels = chart_xml::Element(series, "dLbls", " cat val extLst ");
  std::map<size_t, Node*> points;
  for (auto* label : labels->All(chart_ns, "dLbl")) {
    size_t idx;
    if (!base::StringToSizeT(Attr(First(label, chart_ns, "idx"), "val"), &idx) ||
        !points.emplace(idx, label).second) return false;
  }
  for (const auto& [idx, source] : icons) {
    if (auto it = points.find(idx); it != points.end()) {
      // Only replace labels created by this API.
      bool managed = false;
      if (auto* extensions = it->second->First(chart_ns, "extLst")) for (auto* ext : extensions->All(chart_ns, "ext"))
        for (const auto& child : ext->children)
          managed |= child->uri == "urn:croffice:chart:category-icon:1" && child->Local() == "icon";
      if (!managed) return false;
      labels->Take(it->second);
    }
    if (source.empty()) continue;
    std::string media;
    if (source.starts_with("image:")) {
      media = pkg.FindPart(source.substr(6));
      if (media.empty() || (pkg.Type(media) != "image/png" && pkg.Type(media) != "image/jpeg")) return false;
    } else {
      auto bytes = pngs.find(source);
      const bool imported = source.starts_with("import:") && base::ContainsOnlyChars(source.substr(7), "0123456789");
      if (bytes == pngs.end() || (!imported && (!source.starts_with("brand:") ||
          !base::ContainsOnlyChars(source.substr(6), "abcdefghijklmnopqrstuvwxyz-")))) return false;
      const auto stem = pkg.main.substr(0, pkg.main.rfind('/') + 1) + "media/crOffice-" +
          (imported ? "picture" : source.substr(6));
      const bool jpeg = imported && bytes->second.starts_with("\xff\xd8");
      const std::string mime = jpeg ? "image/jpeg" : "image/png";
      for (size_t suffix = 0;; ++suffix) {
        media = stem + (suffix ? "-" + base::NumberToString(suffix) : "") + (jpeg ? ".jpg" : ".png");
        if (pkg.FindPart(media).empty()) {
          if (!pkg.RegisterBinaryPart(media, mime)) return false;
          replacements[media] = bytes->second;
          model.modified.insert("[Content_Types].xml");
          break;
        }
        if (pkg.Type(media) != mime) continue;
        auto staged = replacements.find(media);
        if (staged != replacements.end()) {
          if (staged->second == bytes->second) break;
        } else if (pkg.data->parts.contains(media) && pkg.data->PartSize(media) == bytes->second.size()) {
          std::string storage;
          const auto* original = pkg.data->ReadPart(media, storage);
          if (original && *original == bytes->second) break;
        }
      }
    }
    auto* label = labels->Add("dLbl", chart_xml::Before(labels,
        " delete numFmt spPr txPr dLblPos showLegendKey showVal showCatName showSerName showPercent showBubbleSize separator showLeaderLines leaderLines extLst "));
    label->Add("idx")->SetAttr("val", base::NumberToString(idx));
    // An ideographic space gives the picture fill an area even in readers that size labels to their text.
    auto* rich = label->Add("tx")->Add("rich");
    auto* body = chart_xml::Foreign(rich, "a:bodyPr", drawing);
    for (auto inset : {"lIns", "rIns", "tIns", "bIns"}) body->SetAttr(inset, "0");
    chart_xml::Foreign(rich, "a:lstStyle", drawing);
    auto* run = chart_xml::Foreign(rich, "a:p", drawing)->Add("r");
    auto* props = run->Add("rPr");
    props->SetAttr("sz", "1800");
    props->Add("noFill");
    run->Add("t")->SetText("\u3000", true);
    auto* paint = label->Add("spPr");
    auto* fill = chart_xml::Foreign(paint, "a:blipFill", drawing);
    auto* image = fill->Add("blip");
    if (auto rid = image_ids.find(media); rid != image_ids.end()) {
      image->SetAttr("xmlns:r", rel_ns, "http://www.w3.org/2000/xmlns/");
      image->SetAttr("r:embed", rid->second, rel_ns);
    } else {
      const bool new_links = pkg.RelationshipPart(part).empty();
      if (!chart_xml::LinkPart(model, part, image, rel_ns, "image", media, "embed")) return false;
      if (new_links) model.modified.insert("[Content_Types].xml");
      image_ids.emplace(media, image->Attr("embed", Ns::kOfficeRel));
    }
    fill->Add("stretch")->Add("fillRect");
    chart_xml::Foreign(paint, "a:ln", drawing)->Add("noFill");
    label->Add("dLblPos")->SetAttr("val", "ctr");
    auto* extension = label->Add("extLst")->Add("ext");
    extension->SetAttr("uri", "{56886C67-747B-43D0-9AE5-08E8900BF945}");
    chart_xml::Foreign(extension, "co:icon", "urn:croffice:chart:category-icon:1")->SetAttr("source", source.starts_with("import:") ? "image:" + media : source);
  }
  if (labels->children.empty()) series->Take(labels);
  model.modified.insert(part);
  return true;
}

}  // namespace chart_xml

using namespace chart_xml;

Node* EditableChartGroup(Node* chart) {
  auto* plot = First(chart, C, "plotArea");
  auto* bars = First(plot, C, "barChart");
  if (!bars) bars = First(plot, C, "pieChart");
  if (!bars || (bars->Is(C, "barChart") && Attr(bars->First(C, "barDir"), "val") != "col")) return nullptr;
  for (const auto& group : plot->children)
    if (group.get() != bars && group->Local().ends_with("Chart")) return nullptr;
  return bars;
}

bool Model::WriteSheetChart(const DocumentEdits::SheetChartEdit& edit, std::map<std::string, std::string>& replacements) {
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
  if (edit.type && *edit.type != "columnClustered" && *edit.type != "columnStacked" && *edit.type != "pie") return false;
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
    if (*edit.type == "pie") {
      plot->Add("pieChart")->Add("varyColors")->SetAttr("val", "1");
    } else {
      auto* bars = plot->Add("barChart");
      bars->Add("barDir")->SetAttr("val", "col");
      AddAxes(plot, bars);
    }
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
  if (!edit.category_icons.empty() && !WritePieIcons(*this, path, edit.category_icons, edit.icon_pngs, replacements)) return false;
  SetPresentation(chart, edit, drawing_ns);
  if (edit.legend_text && !SetLegendText(chart, *edit.legend_text, drawing_ns)) return false;
  if (edit.type || edit.source || !edit.details.empty() || edit.first_slice_angle || edit.category_label_rotation ||
      edit.category_label_interval || !edit.value_axis.empty() || edit.series_fill) {
    auto* bars = EditableChartGroup(chart);
    if (!bars) return false;
    const bool pie = bars->Is(C, "pieChart");
    if ((edit.type && ((*edit.type == "pie") != pie)) ||
        (pie && (edit.category_label_rotation || edit.category_label_interval || !edit.value_axis.empty() ||
                 (edit.source && edit.source->cells.Width() != 2)))) return false;
    if (!SetColumnAxes(bars, edit, drawing_ns)) return false;
    if (edit.series_fill && !SetSeriesFill(bars, *edit.series_fill, drawing_ns)) return false;
    if (edit.type && !pie) {
      const bool stacked = *edit.type == "columnStacked";
      Element(bars, "grouping", " varyColors ser dLbls gapWidth overlap serLines axId extLst ")->SetAttr("val", stacked ? "stacked" : "clustered");
      Element(bars, "overlap", " serLines axId extLst ")->SetAttr("val", stacked ? "100" : "0");
    }
    if (edit.source) {
      BindSeries(*this, bars, path, *edit.source);
      if (!WriteChartCaches({}, true, path)) return false;
    }
    if (!SetChartDetails(bars, edit)) return false;
  }
  modified.insert(path);
  return true;
}
}  // namespace croffice::ooxml
