#ifndef CROFFICE_ENGINE_XML_ROW_SINK_H_
#define CROFFICE_ENGINE_XML_ROW_SINK_H_

#include "third_party/rust/cxx/v1/cxx.h"

namespace croffice::xml {
struct Token;
struct PlainRow;

class WorksheetRowSink {
 public:
  virtual bool Accept(rust::Slice<const Token> tokens, PlainRow prefix) const = 0;

 protected:
  virtual ~WorksheetRowSink() = default;
};
}  // namespace croffice::xml

#endif
