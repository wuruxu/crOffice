#ifndef CROFFICE_ENGINE_XML_H_
#define CROFFICE_ENGINE_XML_H_

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/containers/span.h"
#include "base/functional/function_ref.h"
#include "base/memory/raw_ptr.h"

namespace croffice::ooxml {

enum class Ns { kOther, kWord, kSheet, kSheetAc, kSheet2010, kExcel2006, kPresentation, kDrawing, kChart, kChart2010, kChart2012, kChartEx, kMath, kOfficeRel, kPackageRel, kTypes };
Ns Namespace(std::string_view uri);
struct Node;
std::string_view NamespaceForPrefix(const Node& scope, std::string_view prefix);

struct Attribute {
  std::string name;
  std::string uri;
  std::string value;
};

struct Node {
  std::string name;
  std::string uri;
  std::string text;
  std::vector<Attribute> attrs;
  std::vector<std::unique_ptr<Node>> children;
  raw_ptr<Node> parent = nullptr;
  bool process_content = false;  // Expose the children while preserving the original XML envelope.

  std::string_view Local() const;
  bool Is(Ns ns, std::string_view local) const;
  Node* First(Ns ns, std::string_view local) const;
  std::vector<Node*> All(Ns ns, std::string_view local) const;
  std::string Attr(std::string_view local, Ns ns = Ns::kOther) const;
  std::string Value() const;
  void SetAttr(std::string name, std::string value, std::string uri = {});
  void SetText(std::string value, bool preserve_space = false);
  std::unique_ptr<Node> Clone(bool deep = true) const;
  Node* Insert(std::unique_ptr<Node> child, Node* before = nullptr);
  Node* Add(std::string_view local, Node* before = nullptr);
  std::unique_ptr<Node> Take(Node* child);
  Node* Next() const;
  void PackRowChildren();
  bool UnpackRowChildren();
};

// Views for the leading plain cells borrow their text for the visit. Remaining
// cells, if any, are in the row node and follow these views in document order.
struct WorksheetCellView {
  std::string_view reference;
  std::string_view style;
  std::string_view type;
  std::optional<std::string_view> value;
};
using WorksheetRowVisitor = base::FunctionRef<bool(Node*, base::span<const WorksheetCellView>)>;

struct BufferedWorksheetRows;
struct WorksheetIndex;

struct XmlPart {
  XmlPart();
  ~XmlPart();
  Node tree;
  raw_ptr<Node> root = nullptr;
  size_t nodes = 0;
  bool streamed_rows = false;
  bool has_must_understand = false;
  std::unique_ptr<BufferedWorksheetRows> opening_rows;
  std::unique_ptr<WorksheetIndex> row_index;
  bool ReadRows(const std::string& input, Node& data, bool retain,
                WorksheetRowVisitor visit, size_t budget, std::optional<base::span<const size_t>> selected = std::nullopt);
  static std::unique_ptr<XmlPart> Parse(const std::string& input, size_t budget, bool stream_rows = false,
                                        bool opening_sheet = false, bool* depth_exceeded = nullptr);
  std::string Serialize() const;
};

}  // namespace croffice::ooxml
#endif
