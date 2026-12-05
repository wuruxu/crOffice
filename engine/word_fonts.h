#ifndef CROFFICE_ENGINE_WORD_FONTS_H_
#define CROFFICE_ENGINE_WORD_FONTS_H_

#include <array>
#include <map>
#include <memory>
#include <string>

#include "base/files/scoped_temp_dir.h"
#include "third_party/skia/include/core/SkTypeface.h"

struct _PangoFontMap;
namespace croffice {
namespace ooxml { class Package; }

struct WordFonts {
  struct Face { base::FilePath file; sk_sp<SkTypeface> typeface; };
  static std::shared_ptr<WordFonts> Read(ooxml::Package& package, const std::string& table);
  void ReadDrawingSubstitutes(const ooxml::Package& package);
  static std::string MathFamily(const WordFonts* fonts, const std::string& requested);
  sk_sp<SkTypeface> Match(const std::string& family, bool bold, bool italic) const;
  const std::string& ResolveFamily(const std::string& family) const;
  std::map<std::string, std::string> substitutes;
  base::ScopedTempDir directory;
  std::map<std::string, std::array<Face, 4>> families;
  // Initialized on the UI thread, after the document is delivered.
  mutable std::shared_ptr<_PangoFontMap> pango;
};
}  // namespace croffice
#endif
