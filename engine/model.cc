#include "crOffice/engine/model.h"
#include "crOffice/engine/chart_xml.h"

#include "url/gurl.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

#include "base/numerics/safe_conversions.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"

#include "third_party/icu/source/common/unicode/uloc.h"
#include "ui/gfx/color_conversions.h"
#include "ui/gfx/color_utils.h"

#include "third_party/skia/include/utils/SkParse.h"

namespace croffice::ooxml {
namespace {
constexpr std::string_view kSvg = "http://schemas.microsoft.com/office/drawing/2016/SVG/main";
constexpr std::string_view kMc = "http://schemas.openxmlformats.org/markup-compatibility/2006";

std::string ThemeScript(const std::string& language) {
  if (language.empty()) return {};
  UErrorCode status = U_ZERO_ERROR;
  char locale[ULOC_FULLNAME_CAPACITY];
  int locale_length = uloc_addLikelySubtags(language.c_str(), locale, sizeof(locale), &status);
  if (U_FAILURE(status) || locale_length >= static_cast<int>(sizeof(locale))) return {};
  char script[ULOC_SCRIPT_CAPACITY];
  int length = uloc_getScript(locale, script, sizeof(script), &status);
  if (U_FAILURE(status)) return {};
  std::string result(script, length);
  return result == "Kore" ? "Hang" : result;
}

bool Understands(Node* choice, std::string_view prefix, Package* package, const Relationships* links) {
  const Node* element = choice;
  const std::string declaration = "xmlns:" + std::string(prefix);
  for (; element; element = element->parent) {
    for (const auto& a : element->attrs) {
      if (a.name != declaration) continue;
      if (a.value == kSvg) return true;
      if (a.value == "http://schemas.microsoft.com/office/word/2012/wordml") {
        bool repeating = false;
        auto supported = [&](auto& self, const Node& node) -> bool {
          if (node.uri == a.value) {
            const auto tag = node.Local();
            if (tag == "repeatingSection" || tag == "repeatingSectionItem") repeating = true;
            else if (tag != "dataBinding" && tag != "doNotAllowInsertDeleteSection" && tag != "sectionTitle" &&
                     tag != "appearance" && tag != "color") return false;
          }
          return std::ranges::all_of(node.children, [&](const auto& child) { return self(self, *child); });
        };
        return supported(supported, *choice) && repeating;
      }
      if (a.value == "http://schemas.microsoft.com/office/word/2010/wordprocessingShape" ||
          a.value == "http://schemas.microsoft.com/office/word/2010/wordprocessingGroup")
        return SupportsWordShapeChoice(*choice);
      if (a.value == "http://schemas.microsoft.com/office/powerpoint/2010/main" ||
          a.value == "http://schemas.microsoft.com/office/powerpoint/2015/09/main") {
        return SupportedSlideTransition(choice->First(P, "transition")) != nullptr;
      }
      Ns ns = Namespace(a.value);
      if (ns == Ns::kChartEx || (a.value.starts_with("http://schemas.microsoft.com/office/drawing/2015/") && a.value.ends_with("/chartex"))) {
        if (!package || !links) return false;
        auto supported = [&](auto& self, Node* part) -> bool {
          if (part->Is(Ns::kChartEx, "chart")) return HasExtendedChart(*package, *links, part);
          return std::ranges::any_of(part->children, [&](const auto& child) { return self(self, child.get()); });
        };
        return supported(supported, choice);
      }
      if (ns == Ns::kChart2010) {
        auto* style = choice->First(ns, "style");
        int id;
        return style && choice->parent && choice->parent->parent &&
               choice->parent->parent->Is(Ns::kChart, "chartSpace") &&
               base::StringToInt(style->Attr("val"), &id) && id >= 101 && id <= 148;
      }
      return ns == W || ns == S || ns == P || ns == A;
    }
  }
  return false;
}
}  // namespace

Node* SupportedSlideTransition(Node* transition) {
  if (!transition) return nullptr;
  for (const auto& child : transition->children) {
    if (child->uri == "http://schemas.microsoft.com/office/powerpoint/2015/09/main" &&
        child->Local() == "morph" && child->Attr("option") == "byObject") return child.get();
    const auto name = child->Local();
    if (Namespace(child->uri) == P && name != "none" && name != "morph" && SlideTransitionSettings::CanSetType(name))
      return child.get();
  }
  return nullptr;
}

void Orient(gfx::Transform& matrix, Node* transform) {
  int angle = 0;
  base::StringToInt(Attr(transform, "rot"), &angle);
  matrix.Rotate(angle / 60000.0);
  auto sign = [&](const char* key) { auto value = Attr(transform, key); return value == "true" || value == "1" ? -1 : 1; };
  matrix.Scale(sign("flipH"), sign("flipV"));
}

std::optional<gfx::RectF> Coordinates(Node* transform, std::string_view offset,
                                      std::string_view extent, bool line) {
  auto* off = First(transform, A, offset);
  auto* ext = First(transform, A, extent);
  int64_t x, y, w, h;
  if (!base::StringToInt64(Attr(off, "x"), &x) || !base::StringToInt64(Attr(off, "y"), &y) ||
      !base::StringToInt64(Attr(ext, "cx"), &w) || !base::StringToInt64(Attr(ext, "cy"), &h) ||
      w < 0 || h < 0 || ((!w || !h) && !line)) return {};
  return gfx::RectF(x / 9525.0, y / 9525.0, w / 9525.0, h / 9525.0);
}

gfx::Transform GroupTransform(Node* xfrm, gfx::Transform parent) {
  auto outer = Coordinates(xfrm, "off", "ext");
  auto inner = Coordinates(xfrm, "chOff", "chExt");
  if (outer && inner) {
    parent.Translate(outer->CenterPoint().x(), outer->CenterPoint().y());
    Orient(parent, xfrm);
    parent.Scale(outer->width() / inner->width(), outer->height() / inner->height());
    parent.Translate(-inner->CenterPoint().x(), -inner->CenterPoint().y());
  }
  return parent;
}


std::string ThemeTypeface(Node* group, std::string_view slot, const std::string& language,
                          const std::string& alternate) {
  auto family = Attr(First(group, A, slot), "typeface");
  if (!family.empty() || !group || slot == "latin") return family;
  for (const auto* lang : {&language, &alternate}) {
    const auto script = ThemeScript(*lang);
    const bool east = script == "Hans" || script == "Hant" || script == "Jpan" || script == "Hang" ||
                      script == "Hani" || script == "Bopo" || script == "Yiii";
    if (script.empty() || script == "Latn" || (slot == "ea") != east) continue;
    for (auto* entry : group->All(A, "font"))
      if (entry->Attr("script") == script && !entry->Attr("typeface").empty()) return entry->Attr("typeface");
  }
  return {};
}

void ResolveDrawingFonts(Node* scheme, const std::string& language, const std::string& alternate, Run& run) {
  for (auto* family : {&run.family, &run.east_asian_family, &run.complex_family}) {
    if (!family->starts_with("+mj-") && !family->starts_with("+mn-")) continue;
    auto* group = First(scheme, A, family->starts_with("+mj-") ? "majorFont" : "minorFont");
    *family = ThemeTypeface(group, family->ends_with("-lt") ? "latin" : family->ends_with("-ea") ? "ea" : "cs",
                            language, alternate);
  }
  run.high_ansi_family = run.family;
}

std::string ExternalOfficeLink(const std::string& address, const std::string& anchor) {
  GURL url(address);
  if (!url.is_valid() || !(url.SchemeIsHTTPOrHTTPS() || url.SchemeIs("mailto"))) return {};
  if (!anchor.empty()) {
    GURL::Replacements replace;
    replace.SetRefStr(anchor);
    url = url.ReplaceComponents(replace);
  }
  return kExternalLink + url.spec();
}

bool IsAlternate(const Node& node) {
  return node.uri == kMc && node.Local() == "AlternateContent";
}

Node* SelectBranch(Node& alternate, Package* package, const Relationships* links) {
  Node* fallback = nullptr;
  for (const auto& branch : alternate.children) {
    if (branch->uri != kMc) continue;
    if (branch->Local() == "Fallback") fallback = branch.get();
    if (branch->Local() != "Choice") continue;
    const auto required = branch->Attr("Requires");
    auto prefixes = base::SplitStringPiece(required, base::kWhitespaceASCII,
                                          base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
    if (!prefixes.empty() && std::ranges::all_of(prefixes, [&](auto prefix) {
          return Understands(branch.get(), prefix, package, links);
        })) return branch.get();
  }
  return fallback;
}

bool CheckRequiredMarkup(Node& root, Package& package, const Relationships& links) {
  auto supported = [&](Node& node, std::string_view prefix) {
    const auto uri = NamespaceForPrefix(node, prefix);
    switch (Namespace(uri)) {
      case Ns::kWord: case Ns::kSheet: case Ns::kPresentation: case Ns::kDrawing: case Ns::kChart:
      case Ns::kMath: case Ns::kTypes: case Ns::kOfficeRel: case Ns::kPackageRel: return true;
      default: break;
    }
    if (uri == kMc || uri == "http://www.w3.org/XML/1998/namespace") return true;
    constexpr std::string_view transitional = "http://schemas.openxmlformats.org/drawingml/2006/";
    constexpr std::string_view strict = "http://purl.oclc.org/ooxml/drawingml/";
    if (uri.starts_with(transitional) || uri.starts_with(strict)) {
      const auto suffix = uri.substr(uri.starts_with(transitional) ? transitional.size() : strict.size());
      if (suffix == "picture" || suffix == "diagram" || suffix == "wordprocessingDrawing" ||
          suffix == "spreadsheetDrawing" || suffix == "chartDrawing") return true;
    }
    return Understands(&node, prefix, &package, &links);
  };
  std::map<std::string_view, size_t> ignored;
  auto visit = [&](auto& self, Node& node) -> bool {
    if (node.name.empty() || node.name.front() == '#') return true;
    std::vector<std::string_view> added;
    for (const auto& a : node.attrs) if (a.uri == kMc && a.name.ends_with(":Ignorable"))
      for (auto token : base::SplitStringPiece(a.value, base::kWhitespaceASCII, base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
        const auto uri = NamespaceForPrefix(node, token);
        if (!uri.empty() && !supported(node, token)) { ++ignored[uri]; added.push_back(uri); }
      }
    bool ok = true;
    if (!ignored.contains(node.uri) || node.process_content) {
      if (!ignored.contains(node.uri)) {
        for (const auto& a : node.attrs) if (a.uri == kMc && a.name.ends_with(":MustUnderstand"))
          for (auto token : base::SplitStringPiece(a.value, base::kWhitespaceASCII, base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY))
            if (!supported(node, token)) return false;
      }
      if (IsAlternate(node)) {
        if (auto* selected = SelectBranch(node, &package, &links)) ok = self(self, *selected);
      } else {
        for (const auto& child : node.children) if (!self(self, *child)) { ok = false; break; }
      }
    }
    for (auto uri : added) if (!--ignored[uri]) ignored.erase(uri);
    return ok;
  };
  return visit(visit, root);
}

Node* First(Node* node, Ns ns, std::string_view local) {
  return node ? node->First(ns, local) : nullptr;
}
std::optional<TextOverflow> ReadTextOverflow(Node* body) {
  const auto value = Attr(body, "vertOverflow");
  if (value == "clip") return TextOverflow::kClip;
  if (value == "ellipsis") return TextOverflow::kEllipsis;
  if (value == "overflow") return TextOverflow::kOverflow;
  return {};
}

std::string Attr(Node* node, std::string_view key, Ns ns) {
  return node ? node->Attr(key, ns) : "";
}
std::string Value(Node* node) { return node ? node->Value() : ""; }
double DrawingPercent(std::string_view value, double fallback, double low, double high) {
  const bool percent = value.ends_with('%');
  if (percent) value.remove_suffix(1);
  double number;
  if (!base::StringToDouble(value, &number) || !std::isfinite(number)) return fallback;
  return std::clamp(number / (percent ? 100.0 : 100000.0), low, high);
}

SlideGradient ReadDrawingGradient(Node* gradient, base::FunctionRef<std::optional<uint32_t>(Node*)> color, Node* inherited) {
  SlideGradient result;
  if (!gradient) return result;
  auto* stops = First(gradient, A, "gsLst");
  if (!stops) stops = First(inherited, A, "gsLst");
  if (!stops) return result;
  auto* path = First(gradient, A, "path");
  auto* linear = First(gradient, A, "lin");
  if (!path && !linear) {
    path = First(inherited, A, "path");
    linear = First(inherited, A, "lin");
  }
  if (path) {
    using Path = SlideGradient::Path;
    const auto type = Attr(path, "path");
    result.path = type == "circle" ? Path::kCircle : type == "rect" ? Path::kRectangle : Path::kShape;
    auto* rect = First(path, A, "fillToRect");
    auto edge = [&](const char* key) { return DrawingPercent(Attr(rect, key), .5, -100, 100); };
    const double left = edge("l"), top = edge("t");
    result.focus = gfx::RectF(left, top, std::max(0., 1 - left - edge("r")), std::max(0., 1 - top - edge("b")));
  }
  for (auto* stop : stops->All(A, "gs")) {
    if (auto stop_color = color(stop))
      result.stops.emplace_back(DrawingPercent(stop->Attr("pos"), 0, 0, 1), *stop_color);
  }
  std::stable_sort(result.stops.begin(), result.stops.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  if (result.stops.empty()) return result;
  if (result.stops.front().first > 0) result.stops.insert(result.stops.begin(), {0, result.stops.front().second});
  if (result.stops.back().first < 1) result.stops.emplace_back(1, result.stops.back().second);
  int angle = 0;
  base::StringToInt(Attr(linear, "ang"), &angle);
  result.angle = angle / 60000.;
  result.scaled = (Attr(linear, "scaled") == "1" || Attr(linear, "scaled") == "true");
  auto flip = Attr(gradient, "flip");
  if (flip.empty()) flip = Attr(inherited, "flip");
  result.tile_flip_x = flip == "x" || flip == "xy";
  result.tile_flip_y = flip == "y" || flip == "xy";
  auto* tile = First(gradient, A, "tileRect");
  if (!tile) tile = First(inherited, A, "tileRect");
  if (tile) {
    auto edge = [&](const char* side) { return DrawingPercent(tile->Attr(side), 0, -100, 100); };
    const double l = edge("l"), t = edge("t"), w = 1 - l - edge("r"), h = 1 - t - edge("b");
    if (w > 0 && h > 0) result.tile = gfx::RectF(l, t, w, h);
  }
  auto rotation = Attr(gradient, "rotWithShape");
  if (rotation.empty()) rotation = Attr(inherited, "rotWithShape");
  result.rotate_with_shape = rotation != "0" && rotation != "false";
  return result;
}

std::string EmbeddedImage(const Package& package, const Relationships& links, Node* blip, bool svg) {
  auto link = links.find(Attr(blip, "embed", Ns::kOfficeRel));
  if (link == links.end() || link->second.external || !link->second.Is("image")) return {};
  const auto type = package.Type(link->second.target);
  return (svg ? type == "image/svg+xml" : type == "image/bmp" || type == "image/png" || type == "image/gif" || type == "image/jpeg" ||
      type == "image/wmf" || type == "image/x-wmf" || type == "image/emf" || type == "image/x-emf") ?
      link->second.target : std::string();
}

std::string EmbeddedSvg(const Package& package, const Relationships& links, Node* blip) {
  auto svg = EmbeddedImage(package, links, blip, true);
  if (auto* extensions = First(blip, A, "extLst")) {
    for (auto* ext : extensions->All(A, "ext")) {
      for (const auto& item : ext->children) {
        if (item->Local() == "svgBlip" && item->uri == kSvg) {
          if (auto part = EmbeddedImage(package, links, item.get(), true); !part.empty()) svg = std::move(part);
        }
      }
    }
  }
  return svg;
}

std::optional<WordShading> DrawingPattern(std::string_view name, uint32_t foreground, uint32_t background) {
  WordShading result;
  result.background = background;
  result.foreground = foreground;
  result.coverage = 1;
  if (name.starts_with("pct")) {
    if (!base::StringToInt(name.substr(3), &result.coverage) || result.coverage < 0 || result.coverage > 100) return {};
    result.pattern = WordShading::kPercent;
  } else if (name == "cross") result.pattern = WordShading::kCross;
  else if (name == "diagCross") result.pattern = WordShading::kDiagonalCross;
  else {
    if (name.starts_with("dk") || name.starts_with("wd")) result.coverage = 3;
    if (name == "dashHorz" || name == "dashVert") {
      result.pattern = WordShading::kTile;
      result.tile = name == "dashHorz" ? 0x000000f00000000fULL : 0x1010101001010101ULL;
    } else if (name == "dnDiag" || (name != "dashDnDiag" && name.ends_with("DnDiag"))) result.pattern = WordShading::kDown;
    else if (name == "upDiag" || (name != "dashUpDiag" && name.ends_with("UpDiag"))) result.pattern = WordShading::kUp;
    else if (name == "horz" || name.ends_with("Horz")) result.pattern = WordShading::kHorizontal;
    else if (name == "vert" || name.ends_with("Vert")) result.pattern = WordShading::kVertical;
    else {
      // A preset tile can be reused by the shape and slide-background painters.
      // Each byte describes one horizontal row, starting at its low bit.
      static constexpr std::pair<std::string_view, std::array<uint8_t, 8>> tiles[] = {
        {"smConfetti", {0x21,0x04,0x40,0x12,0x80,0x08,0x42,0x10}},
        {"lgConfetti", {0x03,0x03,0x60,0x60,0x0c,0x0c,0xc0,0xc0}},
        {"smCheck", {0x33,0x33,0xcc,0xcc,0x33,0x33,0xcc,0xcc}},
        {"lgCheck", {0x0f,0x0f,0x0f,0x0f,0xf0,0xf0,0xf0,0xf0}},
        {"smGrid", {0xff,0x11,0x11,0x11,0xff,0x11,0x11,0x11}},
        {"lgGrid", {0xff,1,1,1,1,1,1,1}}, {"dotGrid", {0x11,0,0,0,0x11,0,0,0}},
        {"dotDmnd", {0x11,0,0x44,0,0x11,0,0x44,0}},
        {"openDmnd", {0x10,0x28,0x44,0x82,0x01,0x82,0x44,0x28}},
        {"solidDmnd", {0x10,0x38,0x7c,0xfe,0xff,0xfe,0x7c,0x38}},
        {"horzBrick", {0xff,1,1,1,0xff,0x10,0x10,0x10}},
        {"diagBrick", {0x11,0x22,0x44,0x88,0x11,0x2a,0x44,0xa8}},
        {"dashDnDiag", {1,2,4,0,0x10,0x20,0x40,0}},
        {"dashUpDiag", {0x80,0x40,0x20,0,8,4,2,0}},
        {"zigZag", {0x01,0x82,0x44,0x28,0x10,0x28,0x44,0x82}},
        {"wave", {0,0x83,0x44,0x38,0,0x38,0x44,0x83}},
        {"plaid", {0xff,0xff,0x33,0x33,0xff,0x33,0x33,0x33}},
        {"trellis", {0x99,0x5a,0x3c,0xff,0x99,0xa5,0xc3,0xff}},
        {"weave", {0x81,0x42,0x24,0x18,0x18,0x24,0x42,0x81}},
        {"divot", {0,0x05,0x02,0,0,0x50,0x20,0}},
        {"shingle", {0xff,0x10,0x08,0x04,0xff,1,0x80,0x40}},
        {"sphere", {0x3c,0x42,0x81,0x91,0xa1,0xc1,0x42,0x3c}},
      };
      auto tile = std::ranges::find(tiles, name, [](const auto& item) { return item.first; });
      if (tile == std::end(tiles)) return {};
      result.pattern = WordShading::kTile;
      for (size_t row = 0; row < tile->second.size(); ++row)
        result.tile |= uint64_t(tile->second[row]) << (8 * row);
    }
  }
  return result;
}

void ReadPictureEffects(InlinePicture& picture, Node* blip,
                        base::FunctionRef<std::optional<uint32_t>(Node*)> resolve) {
  if (!blip) return;
  for (const auto& effect : blip->children) {
    if (effect->Is(A, "blur")) {
      double radius = 0;
      if (base::StringToDouble(effect->Attr("rad"), &radius) && std::isfinite(radius) && radius > 0) {
        const auto grow = effect->Attr("grow");
        picture.color_effects.emplace_back(InlinePicture::Blur{static_cast<float>(std::min(radius / 9525., 4096.)),
                                                              grow != "0" && grow != "false"});
      }
    } else if (effect->Is(A, "alphaModFix")) {
      picture.color_effects.emplace_back(InlinePicture::AlphaMod{static_cast<float>(DrawingPercent(effect->Attr("amt"), 1, 0, 1))});
    } else if (effect->Is(A, "alphaRepl") && !effect->Attr("a").empty()) {
      picture.color_effects.emplace_back(InlinePicture::AlphaReplace{static_cast<float>(DrawingPercent(effect->Attr("a"), 1, 0, 1))});
    } else if (effect->Is(A, "alphaBiLevel") && !effect->Attr("thresh").empty()) {
      picture.color_effects.emplace_back(InlinePicture::AlphaBiLevel{DrawingPercent(effect->Attr("thresh"), .5, 0, 1)});
    } else if (effect->Is(A, "alphaCeiling") || effect->Is(A, "alphaFloor")) {
      // The renderer uses an inclusive threshold on an eight-bit alpha channel.
      picture.color_effects.emplace_back(InlinePicture::AlphaBiLevel{effect->Is(A, "alphaFloor") ? 1. : 1. / 255.});
    } else if (effect->Is(A, "clrRepl")) {
      for (const auto& child : effect->children) {
        if (Namespace(child->uri) != A) continue;
        if (auto color = resolve(child.get())) picture.color_effects.emplace_back(InlinePicture::ColorReplacement{*color});
        break;
      }
    } else if (effect->Is(A, "clrChange")) {
      auto endpoint = [&](const char* tag) -> std::optional<uint32_t> {
        if (auto* parent = effect->First(A, tag)) for (const auto& child : parent->children)
          if (Namespace(child->uri) == A) return resolve(child.get());
        return {};
      };
      auto from = endpoint("clrFrom"), to = endpoint("clrTo");
      const auto use = effect->Attr("useA");
      if (from && to) picture.color_effects.emplace_back(InlinePicture::ColorChange{*from, *to, use != "0" && use != "false"});
    } else if (effect->Is(A, "lum")) {
      const double bright = DrawingPercent(effect->Attr("bright"), 0, -1, 1);
      const double contrast = DrawingPercent(effect->Attr("contrast"), 0, -1, 1);
      if (bright || contrast) picture.color_effects.emplace_back(InlinePicture::Luminance{bright, contrast});
    } else if (effect->Is(A, "biLevel") && !effect->Attr("thresh").empty()) {
      picture.color_effects.emplace_back(InlinePicture::BiLevel{DrawingPercent(effect->Attr("thresh"), .5, 0, 1)});
    } else if (effect->Is(A, "grayscl")) {
      // A black-to-white duotone maps source luminance to equal RGB channels.
      picture.color_effects.emplace_back(InlinePicture::Duotone{0x000000, 0xffffff});
    } else if (effect->Is(A, "duotone")) {
      std::array<uint32_t, 2> endpoints;
      size_t count = 0;
      for (const auto& node : effect->children) {
        if (Namespace(node->uri) != A) continue;
        auto color = resolve(node.get());
        if (!color || count == endpoints.size()) { count = 0; break; }
        endpoints[count++] = *color;
      }
      if (count == endpoints.size()) picture.color_effects.emplace_back(endpoints);
    }
  }
}

gfx::RectF PictureSource(Node* fill) {
  auto* crop = First(fill, A, "srcRect");
  auto edge = [&](const char* key) { return DrawingPercent(Attr(crop, key), 0, -100, 100); };
  double left = edge("l"), top = edge("t");
  return gfx::RectF(left, top, 1 - left - edge("r"), 1 - top - edge("b"));
}

std::optional<SlideGeometry::Kind> PresetShape(std::string_view preset) {
  using Kind = SlideGeometry::Kind;
  static constexpr std::pair<std::string_view, Kind> presets[] = {
      {"actionButtonForwardNext", Kind::kActionNext}, {"actionButtonBackPrevious", Kind::kActionPrevious},
      {"actionButtonHome", Kind::kActionHome}, {"sun", Kind::kSun}, {"star5", Kind::kStar5}, {"hexagon", Kind::kHexagon}, {"rect", Kind::kRectangle}, {"roundRect", Kind::kRoundedRectangle}, {"ellipse", Kind::kEllipse},
      {"line", Kind::kLine}, {"straightConnector1", Kind::kLine}, {"bentConnector2", Kind::kLine}, {"bentConnector5", Kind::kLine}, {"curvedConnector2", Kind::kLine},
      {"curvedConnector4", Kind::kLine}, {"curvedConnector5", Kind::kLine}, {"bentConnector3", Kind::kLine}, {"bentConnector4", Kind::kLine}, {"curvedConnector3", Kind::kLine}, {"triangle", Kind::kTriangle},
      {"diamond", Kind::kDiamond}, {"rightArrow", Kind::kRightArrow}, {"chevron", Kind::kChevron},
      {"leftArrow", Kind::kLeftArrow}, {"upArrow", Kind::kUpArrow}, {"downArrow", Kind::kDownArrow},
      {"leftRightArrow", Kind::kLeftRightArrow}, {"parallelogram", Kind::kParallelogram},
      {"trapezoid", Kind::kTrapezoid}, {"flowChartProcess", Kind::kRectangle}, {"flowChartDecision", Kind::kDiamond},
      {"flowChartTerminator", Kind::kTerminator}, {"flowChartDocument", Kind::kFlowDocument},
      {"flowChartMultidocument", Kind::kFlowMultidocument}, {"flowChartMagneticDisk", Kind::kFlowDisk},
      {"flowChartInputOutput", Kind::kInputOutput}, {"flowChartPredefinedProcess", Kind::kPredefinedProcess}, {"flowChartExtract", Kind::kTriangle}, {"flowChartDelay", Kind::kDelay},
      {"wedgeRoundRectCallout", Kind::kCallout}, {"pie", Kind::kPie}};
  auto match = std::ranges::find_if(presets, [&](const auto& entry) { return entry.first == preset; });
  if (match == std::end(presets)) return {};
  return match->second;
}

void ApplyPresetAdjustments(Node* preset, SlideGeometry& shape) {
  using Kind = SlideGeometry::Kind;
  const Kind kind = shape.kind;
  const auto type = Attr(preset, "prst");
  using Route = SlideGeometry::ConnectorRoute;
  if (type == "bentConnector2") shape.route = Route::kBent2;
  if (type == "bentConnector5") shape.route = Route::kBent5;
  if (type == "curvedConnector2") shape.route = Route::kCurved2;
  if (type == "curvedConnector4") shape.route = Route::kCurved4;
  if (type == "curvedConnector5") shape.route = Route::kCurved5;
  if (type == "bentConnector4") shape.route = SlideGeometry::ConnectorRoute::kBent4;
  if (type == "curvedConnector3") shape.route = SlideGeometry::ConnectorRoute::kCurved3;
  shape.adjustment = kind == Kind::kStar5 ? .19098f : .5f;
  if (kind == Kind::kRoundedRectangle) shape.adjustment = 16667.f / 100000;
  if (kind == Kind::kTrapezoid || kind == Kind::kParallelogram || kind == Kind::kHexagon || kind == Kind::kSun) shape.adjustment = .25f;
  if (kind == Kind::kPie || kind == Kind::kCallout) {
    shape.adjustment = kind == Kind::kPie ? 0.f : -.20833f;
    shape.head_adjustment = kind == Kind::kPie ? 270.f : .625f;
  }
  if (auto* guides = First(preset, A, "avLst")) {
    for (auto* guide : guides->All(A, "gd")) {
      auto formula = guide->Attr("fmla");
      int value;
      if (!formula.starts_with("val ") || !base::StringToInt(std::string_view(formula).substr(4), &value)) continue;
      auto name = guide->Attr("name");
      const float guide_value = kind == Kind::kPie ? std::clamp(value, 0, 21599999) / 60000.f : value / 100000.f;
      if (name == "adj" || name == "adj1") shape.adjustment = guide_value;
      if (name == "adj2") shape.head_adjustment = guide_value;
      if (name == "adj3" && (shape.route == Route::kBent5 || shape.route == Route::kCurved5)) shape.third_adjustment = guide_value;
      if (name == "adj3" && kind == Kind::kCallout) shape.corner = guide_value;
    }
  }
}

gfx::Vector2dF DrawingLightDirection(Node* properties) {
  auto* rig = First(First(properties, A, "scene3d"), A, "lightRig");
  const auto dir = Attr(rig, "dir");
  const double x = dir.contains('l') ? -1 : dir.contains('r') ? 1 : 0;
  const double y = dir.empty() || dir.contains('t') ? -1 : dir.contains('b') ? 1 : 0;
  auto* rotation = First(rig, A, "rot");
  if (!rotation) return {static_cast<float>(x), static_cast<float>(y)};
  auto radians = [&](const char* key) {
    int angle = 0;
    base::StringToInt(rotation->Attr(key), &angle);
    return angle * (std::numbers::pi / 10800000.);
  };
  const double lat = radians("lat"), lon = radians("lon"), rev = radians("rev");
  // MS-OI29500 2.1.1274: rot overrides dir. Our bevel renderer uses
  // the primary light of each rig, projected into screen coordinates.
  const auto preset = rig->Attr("rig");
  std::array<double, 3> key = {0, -1, 0};
  if (preset == "threePt") key = {-.6515, -.2693, -.7093};
  else if (preset == "balanced") key = {.5263, -.4092, -.7453};
  else if (preset == "twoPt") key = {.5266, -.4089, -.7454};
  else if (preset == "soft") key = {-.6897, .2484, -.6802};
  else if (preset == "harsh") key = {.6689, -.6755, -.3104};
  else if (preset == "flood") key = {.5685, -.7651, -.3022};
  else if (preset == "flat") key = {-.9546, -.1619, -.2502};
  else if (preset == "morning" || preset == "sunrise" || preset == "sunset" ||
           preset == "chilly" || preset == "freezing") key = {.6574, -.7316, -.1806};
  const double rx = key[1] * std::cos(rev) + key[0] * std::sin(rev);
  const double ry = key[1] * std::sin(rev) - key[0] * std::cos(rev);
  const double rz = ry * std::sin(lat) - key[2] * std::cos(lat);
  return {static_cast<float>(rx * std::cos(lon) + rz * std::sin(lon)),
          static_cast<float>(ry * std::cos(lat) + key[2] * std::sin(lat))};
}

float ReadSoftEdge(Node* effects) {
  int64_t radius;
  if (!base::StringToInt64(Attr(First(effects, A, "softEdge"), "rad"), &radius)) return 0;
  return std::clamp(radius / 9525., 0., 32000.);
}

static double EncodedSRGB(double linear) {
  return linear <= .0031308 ? 12.92 * linear : 1.055 * std::pow(linear, 1. / 2.4) - .055;
}

std::optional<uint32_t> DrawingComponentColor(Node* source) {
  if (source->Is(A, "hslClr")) {
    int hue;
    if (!base::StringToInt(source->Attr("hue"), &hue)) return {};
    color_utils::HSL hsl{std::clamp(hue / 21600000., 0., 1.),
        DrawingPercent(source->Attr("sat"), 0, 0, 1), DrawingPercent(source->Attr("lum"), 0, 0, 1)};
    return color_utils::HSLToSkColor(hsl, 255);
  }
  if (source->Is(A, "scrgbClr")) {
    auto channel = [&](const char* key) {
      double linear = DrawingPercent(source->Attr(key), 0, 0, 1);
      return static_cast<float>(EncodedSRGB(linear));
    };
    return SkColor4f{channel("r"), channel("g"), channel("b"), 1}.toSkColor();
  }
  return {};
}

std::optional<SkColor> PresetColor(std::string name) {
  if (name.starts_with("dk")) name.replace(0, 2, "dark");
  else if (name.starts_with("lt")) name.replace(0, 2, "light");
  else if (name.starts_with("med") && name.size() > 3 && base::IsAsciiUpper(name[3]))
    name.replace(0, 3, "medium");
  name = base::ToLowerASCII(name);
  base::ReplaceSubstringsAfterOffset(&name, 0, "grey", "gray");
  if (name == "lightgray") name = "lightgrey";  // Spelling in Skia's named-color table.
  SkColor color;
  return SkParse::FindNamedColor(name.c_str(), name.size(), &color) ? std::optional(color) : std::nullopt;
}

SkColor MixDrawingColor(SkColor color, bool tint, float retained) {
  const auto srgb = SkColor4f::FromColor(color);
  auto [x, y, z] = gfx::SRGBToXYZD50(srgb.fR, srgb.fG, srgb.fB);
  const float base = tint ? 1.f : 0.f;
  auto [bx, by, bz] = gfx::SRGBToXYZD50(base, base, base);
  auto [r, g, b] = gfx::XYZD50ToSRGB(std::lerp(bx, x, retained), std::lerp(by, y, retained), std::lerp(bz, z, retained));
  return SkColor4f{r, g, b, srgb.fA}.toSkColor();
}

uint32_t ApplyDrawingColorTransforms(Node* source, uint32_t color) {
  if (source->children.empty()) return color;
  double alpha = SkColorGetA(color) / 255.;
  color_utils::HSL hsl;
  color_utils::SkColorToHSL(color | SK_ColorBLACK, &hsl);
  std::optional<std::array<double, 3>> linear;
  auto flush_channels = [&] {
    if (!linear) return;
    const auto& rgb = *linear;
    color_utils::SkColorToHSL(SkColor4f{static_cast<float>(EncodedSRGB(rgb[0])),
        static_cast<float>(EncodedSRGB(rgb[1])), static_cast<float>(EncodedSRGB(rgb[2])), 1}.toSkColor(), &hsl);
    linear.reset();
  };
  for (const auto& child : source->children) {
    if (Namespace(child->uri) != A) continue;
    auto tag = child->Local();
    const bool mod = tag.ends_with("Mod"), off = tag.ends_with("Off");
    if (mod || off) tag.remove_suffix(3);
    if (tag == "red" || tag == "green" || tag == "blue") {
      if (!linear) {
        const auto rgb = SkColor4f::FromColor(color_utils::HSLToSkColor(hsl, 255));
        auto decode = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
        linear.emplace(std::array{decode(rgb.fR), decode(rgb.fG), decode(rgb.fB)});
      }
      double& v = (*linear)[tag == "red" ? 0 : tag == "green" ? 1 : 2];
      const double pct = DrawingPercent(child->Attr("val"), mod ? 1 : off ? 0 : v, off ? -1 : 0, mod ? 1000 : 1);
      v = std::clamp(mod ? v * pct : off ? v + pct : pct, 0., 1.);
      continue;
    }
    if (tag != "alpha") flush_channels();
    if (child->Is(A, "hue")) {
      int angle;
      if (base::StringToInt(child->Attr("val"), &angle) && angle >= 0 && angle < 21600000)
        hsl.h = angle / 21600000.;
    } else if (child->Is(A, "sat")) hsl.s = DrawingPercent(child->Attr("val"), hsl.s, 0, 1);
    else if (child->Is(A, "lum")) hsl.l = DrawingPercent(child->Attr("val"), hsl.l, 0, 1);
    else if (child->Is(A, "lumMod")) hsl.l *= DrawingPercent(child->Attr("val"), 1, 0, 1000);
    else if (child->Is(A, "lumOff")) hsl.l += DrawingPercent(child->Attr("val"), 0, -1, 1);
    else if (child->Is(A, "hueMod")) hsl.h = std::fmod(hsl.h * DrawingPercent(child->Attr("val"), 1, 0, 1000), 1.);
    else if (child->Is(A, "hueOff")) {
      int angle;
      if (base::StringToInt(child->Attr("val"), &angle)) {
        hsl.h += angle / 21600000.;
        hsl.h -= std::floor(hsl.h);
      }
    } else if (child->Is(A, "satOff")) hsl.s += DrawingPercent(child->Attr("val"), 0, -1, 1);
    else if (child->Is(A, "satMod")) hsl.s *= DrawingPercent(child->Attr("val"), 1, 0, 1000);
    else if (child->Is(A, "tint") || child->Is(A, "shade")) {
      const auto mixed = MixDrawingColor(color_utils::HSLToSkColor(hsl, 255), child->Is(A, "tint"),
                                        DrawingPercent(child->Attr("val"), 1, 0, 1));
      color_utils::SkColorToHSL(mixed, &hsl);
    } else if (child->Is(A, "alpha")) alpha = DrawingPercent(child->Attr("val"), 1, 0, 1);
    else if (child->Is(A, "alphaMod")) alpha *= DrawingPercent(child->Attr("val"), 1, 0, 1000);
    else if (child->Is(A, "alphaOff")) alpha += DrawingPercent(child->Attr("val"), 0, -1, 1);
    else continue;
    alpha = std::clamp(alpha, 0., 1.);
    hsl.s = std::clamp(hsl.s, 0., 1.);
    hsl.l = std::clamp(hsl.l, 0., 1.);
  }
  flush_channels();
  return color_utils::HSLToSkColor(hsl, static_cast<int>(255 * alpha + .5));
}

static DrawingLinePattern::Dash LineDash(std::string_view value) {
  using Dash = DrawingLinePattern::Dash;
  if (value == "dot") return Dash::kDot;
  if (value == "dash") return Dash::kDash;
  if (value == "lgDash") return Dash::kLongDash;
  if (value == "dashDot") return Dash::kDashDot;
  if (value == "lgDashDot") return Dash::kLongDashDot;
  if (value == "lgDashDotDot") return Dash::kLongDashDotDot;
  if (value == "sysDash") return Dash::kSystemDash;
  if (value == "sysDot") return Dash::kSystemDot;
  if (value == "sysDashDot") return Dash::kSystemDashDot;
  if (value == "sysDashDotDot") return Dash::kSystemDashDotDot;
  return Dash::kSolid;
}

std::optional<DrawingShadow> ReadDrawingShadow(Node* node, std::optional<uint32_t> color) {
  if (!node || !color) return {};
  auto units = [&](const char* key) {
    int64_t value = 0;
    base::StringToInt64(node->Attr(key), &value);
    return value;
  };
  const double angle = units("dir") * (std::numbers::pi / 10800000.);
  const double distance = std::clamp(units("dist") / 9525., 0., 32768.);
  return DrawingShadow{static_cast<float>(distance * std::cos(angle)), static_cast<float>(distance * std::sin(angle)),
      static_cast<float>(std::clamp(units("blurRad") / 9525., 0., 1024.)), *color,
      node->Attr("rotWithShape") != "0" && node->Attr("rotWithShape") != "false"};
}

// VML child rectangles are expressed in their containing group's coordinate
// system. Physical units occur on the outer group, not on its children.
std::map<std::string, std::string> ShapeStyle(Node* shape) {
  std::map<std::string, std::string> result;
  auto style = Attr(shape, "style");
  for (auto item : base::SplitStringPiece(style, ";", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
    size_t colon = item.find(':');
    if (colon != item.npos) result.emplace(base::TrimWhitespaceASCII(item.substr(0, colon), base::TRIM_ALL),
                                         base::TrimWhitespaceASCII(item.substr(colon + 1), base::TRIM_ALL));
  }
  return result;
}

double ShapeUnit(std::string_view value, double fallback) {
  double scale = 1;
  if (value.ends_with("pt")) { scale = 96.0 / 72; value.remove_suffix(2); }
  else if (value.ends_with("in")) { scale = 96; value.remove_suffix(2); }
  else if (value.ends_with("cm")) { scale = 96 / 2.54; value.remove_suffix(2); }
  else if (value.ends_with("mm")) { scale = 96 / 25.4; value.remove_suffix(2); }
  else if (value.ends_with("px")) value.remove_suffix(2);
  double n;
  return base::StringToDouble(value, &n) && std::isfinite(n) ? std::clamp(n * scale, -1e7, 1e7) : fallback;
}

void ReadLineDash(Node* line, DrawingLinePattern& pattern) {
  using Compound = DrawingLinePattern::Compound;
  const auto compound = Attr(line, "cmpd");
  if (compound == "sng") pattern.compound = Compound::kSingle;
  else if (compound == "dbl") pattern.compound = Compound::kDouble;
  else if (compound == "thickThin") pattern.compound = Compound::kThickThin;
  else if (compound == "thinThick") pattern.compound = Compound::kThinThick;
  else if (compound == "tri") pattern.compound = Compound::kTriple;
  using Join = DrawingLinePattern::Join;
  if (First(line, A, "round")) pattern.join = Join::kRound;
  else if (First(line, A, "bevel")) pattern.join = Join::kBevel;
  else if (auto* miter = First(line, A, "miter")) {
    pattern.join = Join::kMiter;
    pattern.miter = DrawingPercent(miter->Attr("lim"), 8, 0, 1000);
  }
  if (auto* preset = First(line, A, "prstDash")) {
    pattern.preset = LineDash(preset->Attr("val"));
    pattern.intervals.clear();
  } else if (auto* custom = First(line, A, "custDash")) {
    pattern.preset = DrawingLinePattern::Dash::kSolid;
    pattern.intervals.clear();
    for (const auto& part : custom->children) {
      if (!part->Is(A, "ds")) continue;
      const auto dash = DrawingPercent(part->Attr("d"), -1, 0, 1000000);
      const auto space = DrawingPercent(part->Attr("sp"), -1, 0, 1000000);
      if (dash < 0 || space < 0) { pattern.intervals.clear(); return; }
      pattern.intervals.push_back(dash);
      pattern.intervals.push_back(space);
    }
    if (std::ranges::none_of(pattern.intervals, [](float per_unit) { return per_unit > 0; }))
      pattern.intervals.clear();
  }
}

int Units(std::string_view value, double per_pixel, int fallback, int low, int high) {
  int64_t n;
  if (!base::StringToInt64(value, &n)) return fallback;
  return static_cast<int>(std::clamp(std::round(n / per_pixel), double(low), double(high)));
}
const Relationship* Related(const Relationships& links, std::string_view role) {
  for (const auto& [id, link] : links)
    if (link.Is(role)) return &link;
  return nullptr;
}
bool ContentType(const Package& package, const std::string& path, std::string_view suffix) {
  return package.Type(path) ==
      "application/vnd.openxmlformats-officedocument." + std::string(suffix) + "+xml";
}

Model::Model(Package& p, OfficeDocument& document) : package(p), doc(document) {}
Model::~Model() = default;
bool Model::AccountText(size_t units) {
  if (units > (16u << 20) - text_units_) return false;
  text_units_ += units;
  return true;
}

bool Model::Add(Block block, Binding binding) {
  if (bindings.size() >= kMaxDocumentBlocks || doc->sections.empty()) return false;
  if (block.runs.empty()) block.runs.emplace_back();
  // Many cells can reference a single large shared string. Bound the
  // materialized editor model independently of the compressed and XML sizes.
  if (block.runs.size() > 400000 - run_count_) return false;
  run_count_ += block.runs.size();
  if (!AccountText(block.formula_text.size())) return false;
  const size_t hint_units = block.runs.front().phonetics.size() * (sizeof(PhoneticSpan) / sizeof(char16_t));
  if (!AccountText(hint_units)) return false;
  for (const auto& span : block.runs.front().phonetics)
    if (!AccountText(span.reading.size())) return false;
  for (size_t i = 0; i < block.runs.size(); ++i) {
    if (!AccountText(block.runs[i].text.size())) return false;
    block.runs[i].origin = i;
  }
  block.source_index = doc->blocks.size();
  block.original = block.runs;
  block.original_alignment = block.alignment;
  block.editable &= !package->signed_package && !doc->opening_viewport;
  block.section = doc->format == "docx" ? word_section : doc->sections.size() - 1;
  doc->blocks.push_back(std::move(block));
  bindings.push_back(discard_row_bindings ? Binding{} : std::move(binding));
  return true;
}

namespace {

struct NoteSection {
  Node* owner;
  Node* before = nullptr;
  std::vector<Node*> leaves;
  std::u16string text;
};

std::u16string NoteLeafText(Node* leaf) {
  if (leaf->Is(W, "tab")) return u"\t";
  if (leaf->Is(W, "br") || leaf->Is(W, "cr")) return u"\n";
  return base::UTF8ToUTF16(leaf->Value());
}

void SetNoteLeaf(Node* leaf, Ns ns, const std::u16string& text) {
  if (ns != W || (leaf->Is(W, "t") && text.find_first_of(u"\n\t") == text.npos)) {
    leaf->SetText(base::UTF16ToUTF8(text), ns == W);
    return;
  }
  Node* run = leaf->parent.get();
  for (size_t i = 0; i < text.size();) {
    const auto end = text.find_first_of(u"\n\t", i);
    if (end != i) run->Add("t", leaf)->SetText(base::UTF16ToUTF8(text.substr(i, end-i)), true);
    if (end == text.npos) break;
    run->Add(text[end] == u'\t' ? "tab" : "br", leaf);
    i = end + 1;
  }
  run->Take(leaf);
}

bool ReadNoteRuns(Node* owner, Ns ns, std::vector<NoteSection>& sections) {
  for (const auto& run : owner->children) {
    if (run->name.empty() || run->Is(ns, "pPr") || run->Is(A, "endParaRPr") ||
        run->Is(W, "bookmarkStart") || run->Is(W, "bookmarkEnd") || run->Is(W, "proofErr")) continue;
    if (ns == W && owner->Is(W, "p") && run->Is(W, "hyperlink")) {
      sections.back().before = run.get();
      sections.push_back({run.get()});
      if (!ReadNoteRuns(run.get(), ns, sections)) return false;
      sections.push_back({owner});
      continue;
    }
    if (!run->Is(ns, "r")) return false;
    for (const auto& leaf : run->children) {
      if (leaf->name.empty() || leaf->Is(ns, "rPr") || leaf->Is(W, "footnoteRef") || leaf->Is(W, "endnoteRef")) continue;
      const bool soft_break = leaf->Is(W, "br") && (leaf->Attr("type", W).empty() || leaf->Attr("type", W) == "textWrapping");
      if (!leaf->Is(ns, "t") && !leaf->Is(W, "tab") && !leaf->Is(W, "cr") && !soft_break) return false;
      sections.back().leaves.push_back(leaf.get());
      sections.back().text += NoteLeafText(leaf.get());
    }
  }
  return true;
}

bool ReadNoteParagraph(Node* paragraph, Ns ns, std::vector<Node*>& leaves, std::u16string& value) {
  std::vector<NoteSection> sections{{paragraph}};
  if (!paragraph || !paragraph->Is(ns, "p") || !ReadNoteRuns(paragraph, ns, sections) || sections.size() != 1) return false;
  leaves = std::move(sections.front().leaves);
  value += sections.front().text;
  return true;
}

bool ReplaceNoteText(NoteSection& section, Ns ns, const std::u16string& value) {
  const auto& old = section.text;
  auto& leaves = section.leaves;
  if (old == value) return true;
  if (leaves.empty()) {
    if (section.owner->Is(W, "r")) leaves.push_back(section.owner->Add("t", section.before));
    else leaves.push_back(section.owner->Add("r", section.before ? section.before : section.owner->First(A, "endParaRPr"))->Add("t"));
  }
  size_t first = std::mismatch(old.begin(), old.end(), value.begin(), value.end()).first - old.begin();
  if (first < old.size() && first && old[first] >= 0xdc00 && old[first] <= 0xdfff) --first;
  size_t tail = 0;
  while (tail < old.size() - first && tail < value.size() - first &&
         old[old.size()-tail-1] == value[value.size()-tail-1]) ++tail;
  if (tail && old[old.size()-tail] >= 0xdc00 && old[old.size()-tail] <= 0xdfff) --tail;
  const size_t last = old.size() - tail;
  bool inserted = false;
  size_t start = 0;
  for (auto* leaf : leaves) {
    auto original = NoteLeafText(leaf);
    const size_t end = start + original.size();
    if ((end > first || (end == first && (first == last || end == old.size()))) && start <= last) {
      auto replacement = original.substr(0, std::clamp(first, start, end) - start);
      if (!inserted) { replacement.append(value, first, value.size() - tail - first); inserted = true; }
      replacement.append(original, std::clamp(last, start, end) - start);
      if (replacement != original) SetNoteLeaf(leaf, ns, replacement);
    }
    start = end;
  }
  return true;
}
bool ReplaceNoteSection(NoteSection& section, Ns ns, const std::u16string& value) {
  if (ns != W || value == section.text) return ReplaceNoteText(section, ns, value);
  std::u16string markers;
  for (const auto* leaf : section.leaves) {
    if (leaf->Is(W, "tab")) markers.push_back(u'\t');
    if (leaf->Is(W, "br") || leaf->Is(W, "cr")) markers.push_back(u'\n');
  }
  if (markers.empty()) return ReplaceNoteText(section, ns, value);
  std::u16string edited_markers;
  for (char16_t c : value) if (c == u'\n' || c == u'\t') edited_markers.push_back(c);
  if (markers != edited_markers) return ReplaceNoteText(section, ns, value);

  // Edit around unchanged control nodes so their run styling and break
  // attributes survive even when the user changes text on both sides.
  size_t start = 0;
  NoteSection chunk{section.owner, section.before};
  for (Node* leaf : section.leaves) {
    if (leaf->Is(W, "t")) {
      chunk.leaves.push_back(leaf);
      chunk.text += NoteLeafText(leaf);
      continue;
    }
    const size_t end = value.find_first_of(u"\n\t", start);
    chunk.owner = leaf->parent.get();
    chunk.before = leaf;
    ReplaceNoteText(chunk, ns, value.substr(start, end - start));
    chunk = {leaf->parent.get(), leaf->Next()};
    start = end + 1;
  }
  return ReplaceNoteText(chunk, ns, value.substr(start));
}
bool ReplaceNoteParagraph(Node* paragraph, Ns ns, const std::u16string& value) {
  std::vector<NoteSection> sections{{paragraph}};
  return paragraph && paragraph->Is(ns, "p") && ReadNoteRuns(paragraph, ns, sections) && sections.size() == 1 &&
         ReplaceNoteSection(sections.front(), ns, value);
}
}  // namespace

void Model::RegisterNote(NoteKey key, const std::string& part, Node* content) {
  if (package->signed_package || doc->opening_viewport) return;
  if (note_targets.contains(key)) { doc->editable_note_text.erase(key); doc->linked_note_sections.erase(key); return; }
  const bool speaker = key.kind == NoteKind::kSpeaker;
  std::vector<Node*> paragraphs;
  if (!speaker) paragraphs.push_back(content);
  else if (content && content->Is(P, "txBody")) paragraphs = content->All(A, "p");
  note_targets.emplace(key, std::pair{part, content});
  std::u16string value;
  for (auto* p : paragraphs) {
    if (p != paragraphs.front()) value += u'\n';
    std::vector<NoteSection> sections{{p}};
    if (!p || !p->Is(speaker ? A : W, "p") || !ReadNoteRuns(p, speaker ? A : W, sections)) return;
    for (const auto& section : sections) value += section.text;
    if (sections.size() > 1)
      for (auto& section : sections) doc->linked_note_sections[key].push_back(std::move(section.text));
  }
  doc->editable_note_text.emplace(key, std::move(value));
}

Node* Model::CreateSpeakerNote(size_t section, std::string& part) {
  auto source = std::ranges::find_if(doc->slide_by_part, [&](const auto& entry) { return entry.second == section; });
  if (source == doc->slide_by_part.end()) return nullptr;
  const auto& slide = source->first;
  auto* slide_root = package->Part(slide);
  if (!slide_root) return nullptr;
  const auto& p = slide_root->uri;
  const bool strict = p.starts_with("http://purl.oclc.org/");
  const std::string a = strict ? "http://purl.oclc.org/ooxml/drawingml/main" : "http://schemas.openxmlformats.org/drawingml/2006/main";
  const std::string rel_ns = strict ? "http://purl.oclc.org/ooxml/officeDocument/relationships/" :
                                      "http://schemas.openxmlformats.org/officeDocument/2006/relationships/";
  auto relate = [&](const std::string& from, const std::string& role, const std::string& to) {
    std::string path = package->RelationshipPart(from);
    if (path.empty()) {
      size_t dir = from.rfind('/') + 1;
      path = from.substr(0, dir) + "_rels/" + from.substr(dir) + ".rels";
      if (!package->AddPart(path, "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\"/>",
                            "application/vnd.openxmlformats-package.relationships+xml")) return false;
    }
    Relationships existing;
    if (!package->ReadLinks(from, existing)) return false;
    std::string id;
    size_t n = 1;
    do { id = "rId" + base::NumberToString(n++); } while (existing.contains(id));
    auto* link = package->Part(path)->Add("Relationship");
    link->SetAttr("Id", id);
    link->SetAttr("Type", rel_ns + role);
    link->SetAttr("Target", "/" + to);
    modified.insert(path);
    return true;
  };
  if (part == slide) {
    const auto dir = package->main.substr(0, package->main.rfind('/') + 1);
    size_t n = section + 1;
    do { part = dir + "notesSlides/notesSlide" + base::NumberToString(n++) + ".xml"; } while (!package->FindPart(part).empty());
    const std::string xml = "<p:notes xmlns:p=\"" + p + "\" xmlns:a=\"" + a +
        "\"><p:cSld><p:spTree><p:nvGrpSpPr><p:cNvPr id=\"1\" name=\"\"/><p:cNvGrpSpPr/><p:nvPr/></p:nvGrpSpPr>"
        "<p:grpSpPr/></p:spTree></p:cSld><p:clrMapOvr><a:masterClrMapping/></p:clrMapOvr></p:notes>";
    if (!package->AddPart(part, xml, "application/vnd.openxmlformats-officedocument.presentationml.notesSlide+xml") ||
        !relate(slide, "notesSlide", part) || !relate(part, "slide", slide)) return nullptr;
    if (const auto* master = Related(links, "notesMaster"); master && !master->target.empty() &&
        !relate(part, "notesMaster", master->target)) return nullptr;
    modified.insert("[Content_Types].xml");
  }
  auto* tree = First(First(package->Part(part), P, "cSld"), P, "spTree");
  if (!tree) return nullptr;
  Node* shape = nullptr;
  for (auto* existing : tree->All(P, "sp")) {
    auto* nv = First(existing->First(P, "nvSpPr"), P, "nvPr");
    if (Attr(First(nv, P, "ph"), "type") == "body") { shape = existing; break; }
  }
  if (!shape) {
    std::set<unsigned> ids;
    std::vector<Node*> nodes{tree};
    for (size_t i = 0; i < nodes.size(); ++i) for (const auto& child : nodes[i]->children) {
      unsigned id;
      if (child->Is(P, "cNvPr") && base::StringToUint(child->Attr("id"), &id)) ids.insert(id);
      if (!child->children.empty()) nodes.push_back(child.get());
    }
    unsigned id = 2;
    while (ids.contains(id)) ++id;
    shape = tree->Add("sp", tree->First(P, "extLst"));
    auto* nonvisual = shape->Add("nvSpPr");
    auto* props = nonvisual->Add("cNvPr");
    props->SetAttr("id", base::NumberToString(id));
    props->SetAttr("name", "Notes");
    nonvisual->Add("cNvSpPr");
    auto* placeholder = nonvisual->Add("nvPr")->Add("ph");
    placeholder->SetAttr("type", "body");
    placeholder->SetAttr("idx", "1");
    shape->Add("spPr");
  }
  auto* body = shape->Add("txBody", shape->First(P, "extLst"));
  body->SetAttr("xmlns:a", a, "http://www.w3.org/2000/xmlns/");
  for (auto tag : {"bodyPr", "lstStyle", "p"}) {
    auto child = std::make_unique<Node>();
    child->uri = a;
    child->name = std::string("a:") + tag;
    body->Insert(std::move(child));
  }
  return body;
}

bool Model::WriteNote(NoteKey key, const std::u16string& value, const std::vector<std::u16string>& sections) {
  if (!doc->editable_note_text.contains(key) || value.size() > (1u << 20)) return false;
  const bool linked = doc->linked_note_sections.contains(key);
  if (linked != !sections.empty()) return false;
  if (doc->editable_note_text.at(key) == value && (!linked || sections == doc->linked_note_sections.at(key))) return true;
  if (std::ranges::any_of(value, [](char16_t c) { return (c < 32 && c != u'\n' && c != u'\t') || c == 0xfffe || c == 0xffff; })) return false;
  auto [part, node] = note_targets.at(key);
  if (key.kind != NoteKind::kSpeaker) {
    if (linked) {
      std::vector<NoteSection> targets{{node}};
      if (!ReadNoteRuns(node, W, targets) || targets.size() != sections.size()) return false;
      std::u16string_view rest(value);
      for (const auto& section : sections) {
        if (!rest.starts_with(section)) return false;
        rest.remove_prefix(section.size());
      }
      if (!rest.empty()) return false;
      for (size_t i = 0; i < sections.size(); ++i) ReplaceNoteSection(targets[i], W, sections[i]);
    } else if (!ReplaceNoteParagraph(node, W, value)) return false;
  } else {
    if ((!node || !node->Is(P, "txBody")) && !(node = CreateSpeakerNote(key.id, part))) return false;
    auto paragraphs = node->All(A, "p");
    if (paragraphs.empty()) return false;
    // Match the common suffix before adding/removing paragraphs, so an insertion
    // near the beginning preserves the formatting of the paragraphs after it.
    auto lines = base::SplitString(value, u"\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL);
    if (lines.empty()) lines.emplace_back();
    if (lines.size() > kMaxDocumentBlocks) return false;
    size_t old_end = paragraphs.size(), new_end = lines.size();
    while (old_end && new_end) {
      std::vector<Node*> leaves;
      std::u16string old;
      if (!ReadNoteParagraph(paragraphs[old_end-1], A, leaves, old)) return false;
      if (old != lines[new_end-1]) break;
      --old_end; --new_end;
    }
    for (size_t i = 0; i < std::min(new_end, old_end); ++i)
      if (!ReplaceNoteParagraph(paragraphs[i], A, lines[i])) return false;
    for (size_t i = old_end; i < new_end; ++i) {
      auto p = paragraphs.front()->Clone(false);
      if (auto* style = paragraphs[i && old_end ? old_end-1 : 0]->First(A, "pPr")) p->Insert(style->Clone());
      auto* inserted = node->Insert(std::move(p), old_end < paragraphs.size() ? paragraphs[old_end] : nullptr);
      if (!ReplaceNoteParagraph(inserted, A, lines[i])) return false;
    }
    for (size_t i = new_end; i < old_end; ++i) node->Take(paragraphs[i]);
  }
  modified.insert(part);
  return true;
}

bool ReadModel(Package& package, OfficeDocument& doc, DocumentEdits edits,
               std::map<std::string, std::string>& replacements, const WordFieldValues& fields) {
  Model model(package, doc);
  model.saving = !edits.empty();
  Node* root = package.Part(package.main);
  if (!root || !package.ReadLinks(package.main, model.links)) return false;
  if (root->Is(W, "document") && ContentType(package, package.main, "wordprocessingml.document.main")) {
    doc.format = "docx";
    if (!model.Word(root, edits)) return false;
  } else if (root->Is(S, "workbook") && ContentType(package, package.main, "spreadsheetml.sheet.main")) {
    doc.format = "xlsx";
    doc.range_grants = std::move(edits.range_grants);
    for (const auto& [index, edit] : edits.blocks)
      if (edit.new_cell) model.addressed_edits.try_emplace(*edit.new_cell);
    if (!model.Workbook(root) || !model.AppendWorksheets(root, edits.added_worksheets)) return false;
    model.DetachSharedFormulas(edits.blocks);
  } else if (root->Is(P, "presentation") && ContentType(package, package.main, "presentationml.presentation.main")) {
    doc.format = "pptx";
    if (!model.Slides(root) || (!edits.slide_objects.slides.empty() && !model.AppendSlides(edits.slide_objects))) return false;
  } else {
    return false;
  }

  if (!edits.sheet_note_texts.empty() && (doc.format != "xlsx" || !model.WriteSheetNotes(edits.sheet_note_texts))) return false;
  for (const auto& [slide, text] : edits.speaker_note_edits)
    if (doc.format != "pptx" || !model.WriteNote({NoteKind::kSpeaker, slide}, text, {})) return false;
  for (const auto& [key, text] : edits.word_note_edits)
    if (doc.format != "docx" || key.kind == NoteKind::kSpeaker || !model.WriteNote(key, text, {})) return false;
  if (edits.note_text && !model.WriteNote(edits.note_text->first, edits.note_text->second, edits.note_sections)) return false;
  WordFieldValues saved_dates;
  if (!doc.last_word_save.is_null() && doc.has_property_fields && !doc.filling_forms)
    saved_dates = OfficeDocument::SavedPropertyValues(doc.blocks, doc.last_word_save, doc.path, doc.word_revision);
  auto write_field = [&](const auto& position, const auto& value) {
    const auto [block, run] = position;
    if (doc.format != "docx" || doc.track_revisions || block >= doc.blocks.size() ||
        run >= doc.blocks[block].original.size()) return false;
    const auto& cached_run = doc.blocks[block].original[run];
    if (cached_run.field_code.empty() || (!doc.reliable_page_fields && !cached_run.sequence_result && !cached_run.property_result && !cached_run.text_reference &&
        !cached_run.toc_page && cached_run.section_field != Run::SectionField::kNumber))
      return false;
    auto& binding = model.bindings[block];
    if (run >= binding.leaves.size() || !model.WriteWordField(binding.leaves[run], cached_run, value)) return false;
    model.modified.insert(binding.part);
    return true;
  };
  for (const auto& [position, value] : fields)
    if (!saved_dates.contains(position) && !write_field(position, value)) return false;
  for (const auto& [position, value] : saved_dates)
    if (doc.blocks[position.first].runs[position.second].text != value && !write_field(position, value)) return false;

  std::set<Node*> edited_diagram_paragraphs;
  for (const auto& [index, edit] : edits.blocks) {
    if (edit.refresh_cache) {
      if (doc.format != "xlsx" || index >= model.bindings.size() || !doc.blocks[index].HasStoredFormula()) return false;
      auto& binding = model.bindings[index];
      auto* cell = binding.container.get();
      if (!cell || !cell->First(S, "f")) return false;
      model.UpdateFormulaCache(cell, edit.refreshed_cache);
      model.modified.insert(binding.part);
      continue;
    }
    if (edit.new_cell) {
      const auto& [sheet, addr] = *edit.new_cell;
      if (index < kMaxDocumentBlocks || sheet >= model.worksheets.size() || edit.runs.size() != 1 ||
          !doc.CanWriteFormula(sheet, {Aggregate::kUnevaluated, {}, addr, {}})) return false;
      Block cell;
      cell.section = sheet;
      cell.row = addr.row;
      cell.column = addr.column;
      cell.sheet_value = SheetValue::kBlank;
      cell.cell_style = doc.worksheet_styles[sheet].At(addr);
      auto& binding = model.addressed_edits.at(*edit.new_cell);
      if (binding.container) {
        cell = doc.ExpandScalar(sheet, addr, doc.worksheet_styles[sheet].scalars->at(addr));
      } else binding.part = model.worksheets[sheet];
      if (!model.UpdateCell(binding, cell, edit.runs)) return false;
      model.modified.insert(binding.part);
      continue;
    }
    if (edit.sheet_formula) {
      if (!model.UpdateFormula(*edit.sheet_formula)) return false;
      continue;
    }
    const auto& runs = edit.runs;
    if (index >= model.bindings.size() || !doc.blocks[index].editable || runs.empty()) return false;
    auto& binding = model.bindings[index];
    const Block& block = doc.blocks[index];
    for (const auto& run : runs) {
      std::string utf8;
      if (run.origin >= block.original.size() ||
          !base::UTF16ToUTF8(run.text.data(), run.text.size(), &utf8)) return false;
      for (char16_t c : run.text)
        if (doc.format != "xlsx" && ((c < 32 && c != 9 && c != 10 && c != 13) ||
                                     c == 0xfffe || c == 0xffff)) return false;
    }
    if (doc.format == "docx") {
      if (!model.UpdateWord(binding, block, edit)) return false;
    } else if (doc.format == "xlsx") {
      if (runs.size() != block.original.size() || !model.UpdateCell(binding, block, runs)) return false;
    } else {
      if (!std::ranges::is_sorted(runs, {}, &Run::origin)) return false;
      // Generated values (notably the current time) can change between the
      // editor and the save reader. Verify the field's origin, then retain XML.
      size_t pos = 0;
      for (size_t origin = 0; origin < block.original.size(); ++origin) {
        size_t first = pos;
        while (pos < runs.size() && runs[pos].origin == origin) {
          if (runs[pos].slide_field != block.original[origin].slide_field) return false;
          ++pos;
        }
        if (block.original[origin].slide_field && pos != first + 1) return false;
      }
      if (edit.slide_font_scale) {
        auto* props = First(binding.container->parent.get(), A, "bodyPr");
        if (!block.normal_autofit_scale || !props || *edit.slide_font_scale < 1000 || *edit.slide_font_scale > 100000) return false;
        auto* fit = props->First(A, "normAutofit");
        if (!fit) {
          Node* before = nullptr;
          for (const auto& child : props->children)
            if (child->Is(A, "scene3d") || child->Is(A, "sp3d") || child->Is(A, "flatTx") || child->Is(A, "extLst")) { before = child.get(); break; }
          fit = props->Add("normAutofit", before);
          if (block.slide_line_reduction)
            fit->SetAttr("lnSpcReduction", base::NumberToString(base::ClampRound(block.slide_line_reduction * 100000)));
        }
        fit->SetAttr("fontScale", base::NumberToString(*edit.slide_font_scale));
      }
      if (edit.slide_size && !model.ResizeSlideShape(binding, block, *edit.slide_size)) return false;
      if (auto data = model.diagram_data_bindings.find(index); data != model.diagram_data_bindings.end()) {
        // Several slide frames may reference the same diagram part.
        if (!edited_diagram_paragraphs.insert(data->second.container).second ||
            !edited_diagram_paragraphs.insert(binding.container).second) return false;
        model.UpdateSlide(data->second, block, edit);
        if (std::ranges::any_of(runs, [](const Run& run) { return !run.text.empty(); })) {
          auto* point = data->second.container->parent->parent.get();
          for (const auto& properties : point->children)
            if (properties->uri == point->uri && properties->Local() == "prSet" && !properties->Attr("phldr").empty())
              properties->SetAttr("phldr", "0");
        }
        model.modified.insert(data->second.part);
      }
      model.UpdateSlide(binding, block, edit);
    }
    model.modified.insert(binding.part);
  }
  if (model.saving && !model.rich_controls.empty() && !model.WriteRichBindings()) return false;
  if (edits.sheet_action && (doc.format != "xlsx" || !model.WriteSheetAction(root, *edits.sheet_action))) return false;
  for (const auto& outline : edits.outline_actions) {
    using Kind = DocumentEdits::SheetAction::Kind;
    if (doc.format != "xlsx" || (outline.kind != Kind::kRowOutline && outline.kind != Kind::kColumnOutline) ||
        !model.WriteSheetAction(root, outline)) return false;
  }
  if (edits.slide_last_view || edits.slide_outline_collapse) {
    if (doc.format != "pptx" || package.signed_package) return false;
    auto* rel = Related(model.links, "viewProps");
    std::string path;
    if (rel) path = rel->target;
    else {
      const std::string dir = package.main.substr(0, package.main.rfind('/') + 1);
      size_t n = 0;
      do { path = dir + "viewProps" + (n ? base::NumberToString(n) : "") + ".xml"; ++n; }
      while (!package.FindPart(path).empty());
      const std::string xml = "<p:viewPr xmlns:p=\"" + root->uri + "\"/>";
      if (!package.AddPart(path, xml, "application/vnd.openxmlformats-officedocument.presentationml.viewProps+xml")) return false;
      auto relpath = package.RelationshipPart(package.main);
      auto* rels = package.Part(relpath);
      if (!rels) return false;
      auto* link = rels->Add("Relationship");
      n = 1;
      while (model.links.contains("rId" + base::NumberToString(n))) ++n;
      link->SetAttr("Id", "rId" + base::NumberToString(n));
      const bool strict = root->uri.starts_with("http://purl.oclc.org/");
      link->SetAttr("Type", strict ? "http://purl.oclc.org/ooxml/officeDocument/relationships/viewProps" :
          "http://schemas.openxmlformats.org/officeDocument/2006/relationships/viewProps");
      link->SetAttr("Target", "/" + path);
      model.modified.insert(relpath);
      model.modified.insert("[Content_Types].xml");
    }
    auto* view = package.Part(path);
    if (!view || !view->Is(P, "viewPr")) return false;
    if (edits.slide_last_view) view->SetAttr("lastView", *edits.slide_last_view);
    if (edits.slide_outline_collapse) {
      const auto [section, collapse] = *edits.slide_outline_collapse;
      auto target = std::ranges::find_if(doc.slide_by_part, [&](const auto& item) { return item.second == section; });
      if (target == doc.slide_by_part.end()) return false;
      Relationships relations;
      if (!package.ReadLinks(path, relations)) return false;
      auto* outline = view->First(P, "outlineViewPr");
      if (!outline) {
        outline = chart_xml::Element(view, "outlineViewPr", " notesTextViewPr sorterViewPr notesViewPr gridSpacing extLst ");
        auto* common = outline->Add("cViewPr");
        auto* scale = common->Add("scale");
        const std::string drawing = root->uri.starts_with("http://purl.oclc.org/") ?
            "http://purl.oclc.org/ooxml/drawingml/main" : "http://schemas.openxmlformats.org/drawingml/2006/main";
        for (const char* axis : {"sx", "sy"}) {
          auto* fraction = scale->Add(axis);
          fraction->name = std::string("a:") + axis;
          fraction->uri = drawing;
          fraction->SetAttr("xmlns:a", drawing);
          fraction->SetAttr("n", "1");
          fraction->SetAttr("d", "1");
        }
        auto* origin = common->Add("origin");
        origin->SetAttr("x", "0");
        origin->SetAttr("y", "0");
      }
      auto* list = outline->First(P, "sldLst");
      if (!list) list = outline->Add("sldLst", outline->First(P, "extLst"));
      const std::string ns = root->uri.starts_with("http://purl.oclc.org/") ?
          "http://purl.oclc.org/ooxml/officeDocument/relationships" : "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
      Node* entry = nullptr;
      std::string id;
      for (auto* node : list->All(P, "sld")) {
        auto it = relations.find(node->Attr("id", Ns::kOfficeRel));
        if (it != relations.end() && it->second.Is("slide") && it->second.target == target->first) { entry = node; break; }
      }
      if (!entry) {
        for (const auto& [key, link] : relations)
          if (!link.external && link.Is("slide") && link.target == target->first) { id = key; break; }
        entry = list->Add("sld");
        if (id.empty()) {
          if (!chart_xml::LinkPart(model, path, entry, ns, "slide", target->first)) return false;
          model.modified.insert("[Content_Types].xml");
        } else {
          entry->SetAttr("xmlns:r", ns, "http://www.w3.org/2000/xmlns/");
          entry->SetAttr("r:id", id, ns);
        }
      }
      entry->SetAttr("collapse", collapse ? "1" : "0");
    }
    model.modified.insert(path);
  }
  if (edits.slide_action && (doc.format != "pptx" || !model.WriteSlideAction(root, *edits.slide_action))) return false;
  if (!edits.slide_objects.empty() && (doc.format != "pptx" || !model.WriteSlideObjects(edits.slide_objects, replacements))) return false;
  for (const auto& [shape, size] : edits.picture_sizes)
    if (doc.format != "pptx" || !model.WritePictureSize(shape, size)) return false;
  // Transform around the resized object's center before applying translations.
  // Connector endpoints receive their slide-space translation separately.
  std::map<int, gfx::Transform> transform_deltas;
  for (const auto& transform : edits.slide_transform_edits) {
    if (doc.format != "pptx" || !model.WriteSlideTransform(transform, transform_deltas[transform.shape])) return false;
  }
  for (const auto& [shape, offset] : edits.shape_offsets)
    if (doc.format != "pptx" || !model.WriteShapeOffset(shape, offset)) return false;
  for (const auto& [shape, bend] : edits.connector_bends) {
    if (doc.format != "pptx" || !model.WriteConnectorBend(shape, bend)) return false;
    doc.connector_bends.at(shape) = bend;
  }
  if ((!transform_deltas.empty() || !edits.shape_offsets.empty() || !edits.picture_sizes.empty() || !doc.fitted_slide_sizes.empty() || !edits.connector_bends.empty()) &&
      !model.WriteSlideConnections(edits.shape_offsets, transform_deltas)) return false;
  if (!edits.slide_objects.connectors.empty() && !model.AddSlideConnectors(edits.slide_objects.connectors)) return false;
  for (const auto& [shape, fill] : edits.shape_fills) {
    auto outline = edits.shape_outlines.find(shape);
    if (doc.format != "pptx" || !model.WriteShapeStyle(shape, &fill,
        outline == edits.shape_outlines.end() ? nullptr : &outline->second)) return false;
  }
  for (const auto& [shape, outline] : edits.shape_outlines) {
    if (!edits.shape_fills.contains(shape) && (doc.format != "pptx" || !model.WriteShapeStyle(shape, nullptr, &outline))) return false;
  }
  if (!edits.cell_formats.empty() && (doc.format != "xlsx" || !model.WriteCellFormats(edits))) return false;
  if (edits.workbook_tabs && (doc.format != "xlsx" || !model.WriteWorkbookTabs(root, *edits.workbook_tabs))) return false;
  for (const auto& [sheet, selection] : edits.sheet_selections)
    if (doc.format != "xlsx" || !model.WriteSheetSelection(sheet, selection)) return false;
  for (const auto& [track, size] : edits.track_sizes)
    if (doc.format != "xlsx" || !model.WriteTrackSize(track, size, edits.automatic_track_sizes.contains(track))) return false;
  if (!edits.lookup_arrays.empty() && (doc.format != "xlsx" || !model.WriteLookupArrays(edits))) return false;
  if (edits.table_appearance && (doc.format != "xlsx" || !model.SetTableAppearance(*edits.table_appearance))) return false;
  if (edits.new_sheet_table && (doc.format != "xlsx" || !model.CreateSheetTable(*edits.new_sheet_table))) return false;
  if (edits.extend_table) {
    const auto [sheet, at] = *edits.extend_table;
    if (doc.format != "xlsx") return false;
    const auto table = std::ranges::find_if(doc.sheet_tables, [&](const auto& item) {
      return item.second.sheet == sheet && item.second.range.Contains(at);
    });
    if (table == doc.sheet_tables.end()) return false;
    const int rows = edits.append_table_rows.value_or(1);
    if (rows < 1 || rows > 1048576 - table->second.range.last.row) return false;
    for (int i = 0; i < rows; ++i) {
      if (!model.ExtendTable(sheet, at, !edits.append_table_rows)) return false;
      ++table->second.range.last.row;
    }
  }
  if (edits.filter && (doc.format != "xlsx" || !model.WriteValueFilter(*edits.filter))) return false;
  if (edits.refresh_pivots && (doc.format != "xlsx" || !model.RefreshPivotTables(root, edits))) return false;
  const bool filter_changed = edits.filter && (!edits.filter->reapply_sort || !model.modified.empty());
  const bool reordered = edits.sheet_action && (edits.sheet_action->kind == DocumentEdits::SheetAction::Kind::kMove ||
      edits.sheet_action->kind == DocumentEdits::SheetAction::Kind::kRename);
  const bool package_recalculation = filter_changed || edits.new_sheet_table || edits.extend_table || reordered ||
      (edits.sheet_action && edits.sheet_action->kind == DocumentEdits::SheetAction::Kind::kCustomView) ||
      (edits.refresh_pivots && !model.modified.empty());
  if (doc.format == "xlsx" && (edits.save_completed_calculation || !edits.blocks.empty() ||
      !edits.lookup_arrays.empty() || package_recalculation) &&
      !model.FinishWorkbook(edits.save_completed_calculation && !package_recalculation,
                            std::ranges::any_of(edits.lookup_arrays, [](const auto& item) { return item.second.sequence.has_value(); }))) return false;
  if (doc.format == "xlsx" && !model.WriteChartCaches(edits)) return false;
  if (edits.conditional_edit && (doc.format != "xlsx" || !model.WriteConditional(*edits.conditional_edit))) return false;
  if (edits.sheet_hyperlink && (doc.format != "xlsx" || !model.WriteSheetHyperlink(*edits.sheet_hyperlink))) return false;
  if (edits.validation_edit && (doc.format != "xlsx" || !model.WriteValidation(*edits.validation_edit))) return false;
  if (edits.freeze_panes && (doc.format != "xlsx" || !model.WriteFreezePanes(*edits.freeze_panes))) return false;
  if (!edits.word_body_edits.empty() && (doc.format != "docx" || !model.WriteWordBodyEdits(edits.word_body_edits, replacements))) return false;
  if (edits.sheet_chart && (doc.format != "xlsx" || !model.WriteSheetChart(*edits.sheet_chart, replacements))) return false;
  for (const auto& workbook : edits.chart_workbooks)
    if ((doc.format != "pptx" && !doc.can_edit_word_charts) || !WriteChartWorkbook(package, workbook, replacements)) return false;
  if (!package.unsupported_part.empty()) return false;
  for (const auto& path : model.modified)
    replacements.emplace(path, package.xml.at(path)->Serialize());
  return true;
}
}  // namespace croffice::ooxml
