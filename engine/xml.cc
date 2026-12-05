#include "crOffice/engine/xml.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <utility>

#include "base/memory/raw_ref.h"
#include "base/pickle.h"
#include "base/strings/string_split.h"
#include "crOffice/engine/xml_tokens.rs.h"

namespace croffice::ooxml {
namespace {
std::string_view LocalName(std::string_view name) {
  return name.substr(name.find(':') + 1);
}

constexpr std::string_view kMc = "http://schemas.openxmlformats.org/markup-compatibility/2006";
bool ShouldProcessContent(const Node& node) {
  if (node.uri.empty() || node.uri == kMc || Namespace(node.uri) != Ns::kOther) return false;
  bool ignore = false, process = false;
  for (const Node* scope = &node; scope; scope = scope->parent) {
    for (const auto& attr : scope->attrs) {
      if (attr.uri != kMc) continue;
      const auto local = std::string_view(attr.name).substr(attr.name.find(':') + 1);
      if (local != "Ignorable" && local != "ProcessContent") continue;
      for (auto token : base::SplitStringPiece(attr.value, base::kWhitespaceASCII,
               base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
        if (local == "Ignorable") ignore |= NamespaceForPrefix(*scope, token) == node.uri;
        else {
          const auto colon = token.find(':');
          const auto name = token.substr(colon == token.npos ? 0 : colon + 1);
          if (name == node.Local() || name == "*")
            process |= NamespaceForPrefix(*scope, colon == token.npos ? std::string_view() : token.substr(0, colon)) == node.uri;
        }
      }
    }
    if (ignore && process) return true;
  }
  return false;
}

void Escape(std::string_view value, bool attribute, std::string& output) {
  for (char c : value) {
    switch (c) {
      case '&': output += "&amp;"; break;
      case '<': output += "&lt;"; break;
      case '>': output += "&gt;"; break;
      case '"': output += attribute ? "&quot;" : "\""; break;
      case '\r': output += "&#13;"; break;
      case '\n': output += attribute ? "&#10;" : "\n"; break;
      case '\t': output += attribute ? "&#9;" : "\t"; break;
      default: output += c;
    }
  }
}

void EmitTagPrefix(const Node& node, std::string& out) {
  out += '<';
  out += node.name;
  for (const auto& a : node.attrs) {
    out += " " + a.name + "=\"";
    Escape(a.value, true, out);
    out += '"';
  }
}

void Emit(const Node& node, std::string& out) {
  if (node.name == "#packed") {
    // Produced only by PackRowChildren from already parsed XML.
    out += node.text;
  } else if (node.name.empty()) {
    Escape(node.text, false, out);
  } else if (node.name == "#comment") {
    out += "<!--" + node.text + "-->";
  } else if (node.name.front() == '?') {
    out += "<" + node.name + (node.text.empty() ? "" : " " + node.text) + "?>";
  } else {
    EmitTagPrefix(node, out);
    if (node.children.empty()) {
      out += "/>";
      return;
    }
    out += '>';
    for (const auto& child : node.children)
      Emit(*child, out);
    out += "</" + node.name + ">";
  }
}
}  // namespace

std::string_view NamespaceForPrefix(const Node& scope, std::string_view prefix) {
  if (prefix == "xml") return "http://www.w3.org/XML/1998/namespace";
  const std::string declaration = prefix.empty() ? "xmlns" : "xmlns:" + std::string(prefix);
  for (const Node* n = &scope; n; n = n->parent)
    for (const auto& attr : n->attrs) if (attr.name == declaration) return attr.value;
  return {};
}

Ns Namespace(std::string_view uri) {
  if (uri == "http://schemas.microsoft.com/office/spreadsheetml/2009/9/main") return Ns::kSheet2010;
  if (uri == "http://schemas.microsoft.com/office/excel/2006/main") return Ns::kExcel2006;
  if (uri == "http://schemas.microsoft.com/office/spreadsheetml/2009/9/ac") return Ns::kSheetAc;
  if (uri == "http://schemas.microsoft.com/office/drawing/2014/chartex") return Ns::kChartEx;
  if (uri == "http://schemas.microsoft.com/office/drawing/2012/chart") return Ns::kChart2012;
  if (uri == "http://schemas.microsoft.com/office/drawing/2007/8/2/chart") return Ns::kChart2010;
  constexpr std::string_view trans = "http://schemas.openxmlformats.org/";
  constexpr std::string_view strict = "http://purl.oclc.org/ooxml/";
  if (uri.starts_with(trans)) {
    uri.remove_prefix(trans.size());
    if (uri == "package/2006/relationships") return Ns::kPackageRel;
    if (uri == "package/2006/content-types") return Ns::kTypes;
    if (uri == "wordprocessingml/2006/main") return Ns::kWord;
    if (uri == "spreadsheetml/2006/main") return Ns::kSheet;
    if (uri == "presentationml/2006/main") return Ns::kPresentation;
    if (uri == "officeDocument/2006/math") return Ns::kMath;
    if (uri == "drawingml/2006/chart") return Ns::kChart;
    if (uri == "drawingml/2006/main") return Ns::kDrawing;
    if (uri == "officeDocument/2006/relationships") return Ns::kOfficeRel;
  } else if (uri.starts_with(strict)) {
    uri.remove_prefix(strict.size());
    if (uri == "wordprocessingml/main") return Ns::kWord;
    if (uri == "spreadsheetml/main") return Ns::kSheet;
    if (uri == "presentationml/main") return Ns::kPresentation;
    if (uri == "officeDocument/math") return Ns::kMath;
    if (uri == "drawingml/chart") return Ns::kChart;
    if (uri == "drawingml/main") return Ns::kDrawing;
    if (uri == "officeDocument/relationships") return Ns::kOfficeRel;
  }
  return Ns::kOther;
}

std::string_view Node::Local() const { return LocalName(name); }
bool Node::Is(Ns ns, std::string_view local) const {
  return Namespace(uri) == ns && Local() == local;
}
Node* Node::First(Ns ns, std::string_view local) const {
  for (const auto& child : children) {
    if (child->process_content) {
      if (auto* nested = child->First(ns, local)) return nested;
    } else if (child->Is(ns, local)) return child.get();
  }
  return nullptr;
}
std::vector<Node*> Node::All(Ns ns, std::string_view local) const {
  std::vector<Node*> result;
  auto collect = [&](auto&& self, const Node& parent_node) -> void {
    for (const auto& child : parent_node.children) {
      if (child->process_content) self(self, *child);
      else if (child->Is(ns, local)) result.push_back(child.get());
    }
  };
  collect(collect, *this);
  return result;
}
std::string Node::Attr(std::string_view local, Ns ns) const {
  for (const auto& a : attrs)
    if (LocalName(a.name) == local && (ns == Ns::kOther ? a.uri.empty() : Namespace(a.uri) == ns))
      return a.value;
  return {};
}
std::string Node::Value() const {
  std::string result;
  for (const auto& child : children)
    if (child->name.empty()) result += child->text;
  return result;
}
void Node::SetAttr(std::string qname, std::string value, std::string uri_value) {
  for (auto& a : attrs) {
    if (a.uri == uri_value && LocalName(a.name) == LocalName(qname)) {
      a.value = std::move(value);
      return;
    }
  }
  attrs.push_back({std::move(qname), std::move(uri_value), std::move(value)});
}
void Node::SetText(std::string value, bool preserve_space) {
  std::erase_if(children, [](auto& n) { return n->name.empty(); });
  if (preserve_space && !value.empty() &&
      (value.find_first_of(" \t\r\n") == 0 || value.find_last_of(" \t\r\n") == value.size() - 1))
    SetAttr("xml:space", "preserve", "http://www.w3.org/XML/1998/namespace");
  auto child = std::make_unique<Node>();
  child->text = std::move(value);
  Insert(std::move(child));
}
std::unique_ptr<Node> Node::Clone(bool deep) const {
  auto copy = std::make_unique<Node>();
  copy->name = name;
  copy->uri = uri;
  copy->attrs = attrs;
  copy->process_content = process_content;
  copy->text = text;
  if (deep)
    for (const auto& child : children) copy->Insert(child->Clone());
  return copy;
}
Node* Node::Insert(std::unique_ptr<Node> child, Node* before) {
  if (before && before->parent != this) {
    Node* owner = before->parent;
    while (owner && owner != this && owner->process_content) owner = owner->parent;
    if (owner == this && before->parent) return before->parent->Insert(std::move(child), before);
  }
  child->parent = this;
  Node* result = child.get();
  auto pos = before ? std::ranges::find(children, before, &std::unique_ptr<Node>::get) : children.end();
  children.insert(pos, std::move(child));
  return result;
}
Node* Node::Add(std::string_view local, Node* before) {
  auto child = std::make_unique<Node>();
  child->name = name.substr(0, name.find(':') + 1) + std::string(local);
  child->uri = uri;
  return Insert(std::move(child), before);
}
std::unique_ptr<Node> Node::Take(Node* child) {
  auto it = std::ranges::find(children, child, &std::unique_ptr<Node>::get);
  if (it == children.end()) {
    auto* owner = child ? child->parent.get() : nullptr;
    while (owner && owner != this && owner->process_content) owner = owner->parent;
    return owner == this && child->parent != this ? child->parent->Take(child) : nullptr;
  }
  auto removed = std::move(*it);
  children.erase(it);
  removed->parent = nullptr;
  return removed;
}
Node* Node::Next() const {
  if (!parent) return nullptr;
  auto it = std::ranges::find(parent->children, this, &std::unique_ptr<Node>::get);
  return ++it == parent->children.end() ? nullptr : it->get();
}
void Node::PackRowChildren() {
  if (children.empty()) return;
  auto fragment = std::make_unique<Node>();
  fragment->name = "#packed";
  for (const auto& child : children) Emit(*child, fragment->text);
  children.clear();
  Insert(std::move(fragment));
}

bool Node::UnpackRowChildren() {
  if (children.size() != 1 || children.front()->name != "#packed") return true;
  // Reconstruct the namespace environment of the row before parsing its fragment.
  Node wrapper;
  wrapper.name = name;
  std::set<std::string> seen;
  for (const Node* p = this; p; p = p->parent)
    for (const auto& a : p->attrs)
      if (a.uri == "http://www.w3.org/2000/xmlns/" && seen.insert(a.name).second) wrapper.attrs.push_back(a);
  wrapper.Insert(children.front()->Clone());
  std::string source;
  Emit(wrapper, source);
  auto parsed = XmlPart::Parse(source, 400000);
  if (!parsed || !parsed->root) return false;
  children = std::move(parsed->root->children);
  for (auto& child : children) child->parent = this;
  return true;
}

// Keep row payloads compact until metadata following sheetData has been read.
// Element and attribute names (including resolved namespace URIs) recur in
// every complex row. Store them once for the worksheet.
struct BufferedWorksheetRows {
  struct Row {
    xml::PlainRow prefix;
    std::unique_ptr<base::Pickle> tokens;
  };
  std::deque<Row> rows;
  std::vector<std::string> symbols;
};

struct WorksheetIndex {
  rust::Vec<xml::RowBody> bodies;
};

XmlPart::XmlPart() = default;
XmlPart::~XmlPart() = default;

namespace {
void AppendTokens(rust::Slice<const xml::Token> tokens, size_t first, std::vector<Node*>& nodes) {
  for (size_t i = first; i < tokens.size(); ++i) {
    const auto& t = tokens[i];
    auto node = std::make_unique<Node>();
    node->name = std::string(t.name);
    node->uri = std::string(t.uri);
    node->text = std::string(t.text);
    for (const auto& a : t.attrs)
      node->attrs.push_back({std::string(a.name), std::string(a.uri), std::string(a.value)});
    nodes.push_back(nodes[t.parent]->Insert(std::move(node)));
  }
}

std::string_view TokenString(const rust::String& str) {
  return {str.data(), str.size()};
}

// Common spreadsheet rows contain only <c> elements with an optional <v>.
// Anything else uses the full node reader, including formulas and inline runs.
bool ReadPlainCells(rust::Slice<const xml::Token> tokens, std::vector<WorksheetCellView>& cells) {
  cells.clear();
  auto is_element = [](const xml::Token& token, std::string_view local) {
    return LocalName(TokenString(token.name)) == local && Namespace(TokenString(token.uri)) == Ns::kSheet;
  };
  for (size_t i = 2; i < tokens.size();) {
    const size_t cell_index = i++;
    const auto& cell = tokens[cell_index];
    if (cell.parent != 1 || !is_element(cell, "c")) return false;
    auto& view = cells.emplace_back();
    for (const auto& attr : cell.attrs) {
      if (!attr.uri.empty()) return false;
      const auto name = TokenString(attr.name);
      if (name == "r") view.reference = TokenString(attr.value);
      else if (name == "s") view.style = TokenString(attr.value);
      else if (name == "t") view.type = TokenString(attr.value);
      else return false;
    }
    if (i == tokens.size() || tokens[i].parent == 1) continue;
    const size_t value_index = i++;
    const auto& value = tokens[value_index];
    if (value.parent != cell_index || !is_element(value, "v") || !value.attrs.empty()) return false;
    view.value = std::string_view();
    if (i < tokens.size() && tokens[i].parent == value_index && tokens[i].name.empty()) {
      view.value = TokenString(tokens[i++].text);
    }
  }
  return true;
}

// Most large sheets only need the four scalar fields. Keep those in contiguous
// storage until trailing worksheet metadata is available. For complex rows,
// retain token data and materialize only one row of nodes at a time.
class OpeningRowSink final : public xml::WorksheetRowSink {
 public:
  explicit OpeningRowSink(BufferedWorksheetRows& buffered) : buffered_(buffered) {}
  bool Accept(rust::Slice<const xml::Token> tokens, xml::PlainRow prefix) const override {
    auto& row = buffered_->rows.emplace_back();
    row.prefix = std::move(prefix);
    if (tokens.size() == 2) return true;
    row.tokens = std::make_unique<base::Pickle>();
    auto& out = *row.tokens;
    for (size_t i = 2; i < tokens.size(); ++i) {
      const auto& token = tokens[i];
      out.WriteUInt32(token.parent);
      out.WriteUInt32(Symbol(token.name));
      out.WriteUInt32(Symbol(token.uri));
      out.WriteString(TokenString(token.text));
      out.WriteUInt32(token.attrs.size());
      for (const auto& attr : token.attrs) {
        out.WriteUInt32(Symbol(attr.name));
        out.WriteUInt32(Symbol(attr.uri));
        out.WriteString(TokenString(attr.value));
      }
    }
    return true;
  }
 private:
  uint32_t Symbol(const rust::String& symbol) const {
    const auto name = TokenString(symbol);
    auto found = ids_.find(name);
    if (found != ids_.end()) return found->second;
    uint32_t index = buffered_->symbols.size();
    buffered_->symbols.emplace_back(name);
    ids_.emplace(buffered_->symbols.back(), index);
    return index;
  }
  const raw_ref<BufferedWorksheetRows> buffered_;
  mutable std::map<std::string, uint32_t, std::less<>> ids_;
};

bool RestoreRow(const base::Pickle& tokens, const std::vector<std::string>& symbols, Node* row) {
  base::PickleIterator in(tokens);
  auto symbol = [&](std::string& text) {
    uint32_t index;
    if (!in.ReadUInt32(&index) || index >= symbols.size()) return false;
    text = symbols[index];
    return true;
  };
  std::vector<Node*> nodes{nullptr, row};
  while (!in.ReachedEnd()) {
    uint32_t parent, attrs;
    auto node = std::make_unique<Node>();
    if (!in.ReadUInt32(&parent) || !parent || parent >= nodes.size() ||
        !symbol(node->name) || !symbol(node->uri) || !in.ReadString(&node->text) || !in.ReadUInt32(&attrs))
      return false;
    for (uint32_t i = 0; i < attrs; ++i) {
      auto& attr = node->attrs.emplace_back();
      if (!symbol(attr.name) || !symbol(attr.uri) || !in.ReadString(&attr.value)) return false;
    }
    nodes.push_back(nodes[parent]->Insert(std::move(node)));
  }
  return true;
}

void ReadPrefix(const xml::PlainRow& prefix, std::vector<WorksheetCellView>& cells) {
  cells.clear();
  if (prefix.cells.empty()) return;
  const std::string_view bytes(reinterpret_cast<const char*>(prefix.bytes.data()), prefix.bytes.size());
  uint32_t offset = 0;
  auto field = [&](uint32_t end) {
    const auto value = bytes.substr(offset, end - offset);
    offset = end;
    return value;
  };
  for (const auto& cell : prefix.cells) {
    const auto& ends = cell.offsets;
    cells.push_back({field(ends[0]), field(ends[1]), field(ends[2]),
                     ends[3] == UINT32_MAX ? std::nullopt : std::optional(field(ends[3]))});
  }
}

class RowSink final : public xml::WorksheetRowSink {
 public:
  RowSink(const std::vector<Node*>& rows, bool retain, WorksheetRowVisitor visit)
      : rows_(rows), retain_(retain), visit_(visit) {}
  bool Accept(rust::Slice<const xml::Token> tokens, xml::PlainRow prefix) const override {
    if (next_ == rows_->size() || tokens.size() < 2 || (retain_ && !prefix.cells.empty())) return false;
    auto* row = (*rows_)[next_++];
    if (!retain_ && prefix.cells.empty() && ReadPlainCells(tokens, cells_)) return visit_(row, cells_);
    ReadPrefix(prefix, cells_);
    if (tokens.size() == 2) return visit_(row, cells_);
    std::vector<Node*> nodes{nullptr, row};
    AppendTokens(tokens, 2, nodes);
    const bool ok = visit_(row, cells_);
    if (!retain_) row->children.clear();
    return ok;
  }
  bool complete() const { return next_ == rows_->size(); }
 private:
  const raw_ref<const std::vector<Node*>> rows_;
  const bool retain_;
  const WorksheetRowVisitor visit_;
  mutable std::vector<WorksheetCellView> cells_;
  mutable size_t next_ = 0;
};
}  // namespace

std::unique_ptr<XmlPart> XmlPart::Parse(const std::string& input, size_t budget, bool stream_rows, bool opening_sheet, bool* depth_exceeded) {
  bool too_deep = false;
  const rust::Slice<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(input.data()), input.size());
  auto part = std::make_unique<XmlPart>();
  rust::Vec<xml::Token> tokens;
  // UTF-16 parts carry the same attributes, but their names are not ASCII byte strings.
  const bool wide = input.size() >= 2 && (!input[0] || !input[1] || input.starts_with("\xff\xfe") ||
                                           input.starts_with("\xfe\xff"));
  auto has_attribute_name = [&](std::string_view name) {
    if (!wide) return input.contains(name);
    const bool little_endian = !input[1] || input.starts_with("\xff\xfe");
    std::string encoded(name.size() * 2, '\0');
    for (size_t i = 0; i < name.size(); ++i) encoded[2 * i + !little_endian] = name[i];
    return input.contains(encoded);
  };
  const bool compatibility = has_attribute_name(":ProcessContent");
  const bool check_required = has_attribute_name(":MustUnderstand");
  // Row streaming indexes physical worksheet children. A compatibility wrapper
  // can introduce logical rows/cells with namespace declarations from an ancestor.
  if (compatibility || check_required) stream_rows = false;
  if (stream_rows && opening_sheet) {
    auto index = std::make_unique<WorksheetIndex>();
    tokens = xml::worksheet_index(bytes, budget, part->nodes, index->bodies);
    if (!tokens.empty()) {
      part->row_index = std::move(index);
    } else {
      part->opening_rows = std::make_unique<BufferedWorksheetRows>();
      OpeningRowSink sink(*part->opening_rows);
      tokens = xml::worksheet_open(bytes, budget, part->nodes, sink);
    }
  } else {
    tokens = stream_rows ? xml::worksheet_metadata(bytes, budget, part->nodes) : xml::tokenize(bytes, budget, too_deep);
  }
  if (depth_exceeded) *depth_exceeded = too_deep;
  if (tokens.empty()) return nullptr;
  part->streamed_rows = stream_rows;
  if (!stream_rows) part->nodes = tokens.size();
  std::vector<Node*> nodes{&part->tree};
  AppendTokens({tokens.data(), tokens.size()}, 1, nodes);
  if (compatibility) for (auto* node : nodes) node->process_content = ShouldProcessContent(*node);
  if (check_required) part->has_must_understand = std::ranges::any_of(nodes, [](const Node* node) {
    return std::ranges::any_of(node->attrs, [](const Attribute& attr) {
      return attr.uri == kMc && LocalName(attr.name) == "MustUnderstand";
    });
  });
  for (const auto& child : part->tree.children)
    if (!child->name.empty() && child->name.front() != '?' && child->name.front() != '#') part->root = child.get();
  return part;
}

bool XmlPart::ReadRows(const std::string& input, Node& data, bool retain, WorksheetRowVisitor visit, size_t budget,
                       std::optional<base::span<const size_t>> selected) {
  auto rows = data.All(Ns::kSheet, "row");
  if (!streamed_rows) {
    if (selected) return std::ranges::all_of(*selected, [&](size_t i) { return visit(rows.at(i), {}); });
    return std::ranges::all_of(rows, [&](Node* row) { return visit(row, {}); });
  }
  if (row_index) {
    if (retain || rows.size() != row_index->bodies.size()) return false;
    if (!selected) {
      // Validate the entire original worksheet, streaming each decoded row
      // directly to the model. The metadata pass already provided row geometry.
      RowSink sink(rows, false, visit);
      const rust::Slice<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(input.data()), input.size());
      auto metadata = xml::worksheet_open(bytes, budget, nodes, sink);
      return !metadata.empty() && sink.complete();
    }
    // Preserve all inherited namespace declarations on the worksheet, sheetData
    // and row. Cell bytes remain in the original immutable part until requested.
    std::string fragment;
    auto start = [&](const Node& node) {
      EmitTagPrefix(node, fragment);
      fragment += '>';
    };
    auto end = [&](const Node& node) { fragment += "</" + node.name + ">"; };
    start(*root);
    start(data);
    std::vector<Node*> targets;
    targets.reserve(selected->size());
    for (size_t i : *selected) {
      if (i >= rows.size()) return false;
      const auto& body = row_index->bodies[i];
      if (body.begin > body.end || body.end > input.size()) return false;
      targets.push_back(rows[i]);
      start(*rows[i]);
      fragment.append(input, body.begin, body.end - body.begin);
      end(*rows[i]);
    }
    end(data);
    end(*root);
    RowSink sink(targets, false, visit);
    return xml::worksheet_rows({reinterpret_cast<const uint8_t*>(fragment.data()), fragment.size()}, budget, sink) && sink.complete();
  }
  if (opening_rows) {
    if (retain || opening_rows->rows.size() != rows.size()) return false;
    std::vector<WorksheetCellView> cells;
    auto unpack = [&](Node* row, const BufferedWorksheetRows::Row& input_row) {
      if (input_row.tokens) {
        if (!RestoreRow(*input_row.tokens, opening_rows->symbols, row)) {
          row->children.clear();
          return false;
        }
      }
      ReadPrefix(input_row.prefix, cells);
      const bool ok = visit(row, cells);
      row->children.clear();
      return ok;
    };
    // A preview borrows the indexed row payloads. The subsequent full read
    // consumes them in order, releasing each buffer as soon as it is modeled.
    if (selected) return std::ranges::all_of(*selected, [&](size_t i) {
      return unpack(rows.at(i), opening_rows->rows.at(i));
    });
    for (auto* row : rows) {
      if (!unpack(row, opening_rows->rows.front())) return false;
      opening_rows->rows.pop_front();
    }
    opening_rows.reset();
    return true;
  }
  if (selected) return false;
  RowSink sink(rows, retain, visit);
  return xml::worksheet_rows({reinterpret_cast<const uint8_t*>(input.data()), input.size()}, nodes, sink) && sink.complete();
}
std::string XmlPart::Serialize() const {
  std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";
  for (const auto& child : tree.children) Emit(*child, out);
  return out;
}
}  // namespace croffice::ooxml
