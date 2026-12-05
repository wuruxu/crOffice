#ifndef CROFFICE_DOCUMENT_OBJECT_MENTION_H_
#define CROFFICE_DOCUMENT_OBJECT_MENTION_H_

#include <string>

namespace croffice {

// Identity within the document snapshot and section captured by the composer.
struct DocumentObjectMention {
  enum class Kind { kSlideShape, kTable, kChart, kRange };
  Kind kind;
  int index = -1;  // Slide shape ID or Word paragraph containing the object.
  std::string key;  // Chart drawing ID, formal worksheet table name or A1 address.
};

}  // namespace croffice

#endif  // CROFFICE_DOCUMENT_OBJECT_MENTION_H_
