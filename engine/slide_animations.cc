#include "crOffice/engine/slide_animations.h"

#include "base/memory/raw_ref.h"

#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "crOffice/engine/chart_xml.h"
#include "crOffice/engine/model.h"

namespace croffice::ooxml {
namespace {

using RegionKey = std::pair<std::string, int>;

template <typename Fn>
void Visit(Node* node, const Fn& fn) {
  if (!node || !fn(node)) return;
  for (const auto& child : node->children) Visit(child.get(), fn);
}

Node* Child(Node* node, std::string_view name) { return First(node, P, name); }

bool HasOnly(Node* node, std::initializer_list<std::string_view> children,
             std::initializer_list<std::string_view> attributes) {
  if (!node) return false;
  for (const auto& attr : node->attrs)
    if (attr.uri != "http://www.w3.org/2000/xmlns/" &&
        (!attr.uri.empty() || !std::ranges::contains(attributes, attr.name))) return false;
  for (const auto& child : node->children)
    if (!child->name.empty() && (Namespace(child->uri) != P || !std::ranges::contains(children, child->Local()))) return false;
  return true;
}

bool IsChartBuild(const SlideObjectAnimation& effect) {
  return effect.by == "series" || effect.by == "category";
}

Node* ChartBuild(Node* entry) { return First(Child(entry, "bldSub"), A, "bldChart"); }

bool ReadEffectClock(Node* clock, SlideObjectAnimation& effect) {
  const auto repeat = Attr(clock, "repeatCount");
  const bool finite_repeat = repeat.empty() || (base::StringToInt(repeat, &effect.repeats_milli) && effect.repeats_milli > 0);
  if (!finite_repeat) effect.repeats_milli = -1;
  const auto reverse = Attr(clock, "autoRev");
  effect.auto_reverse = reverse == "true" || reverse == "1";
  return finite_repeat && (reverse.empty() || reverse == "0" || reverse == "false" || effect.auto_reverse);
}

// The editable emphasis presets use a relative spin and uniform scale from 100%.
bool ReadEmphasis(Node* leaf, SlideObjectAnimation& effect) {
  if (leaf->Is(P, "animRot")) {
    effect.effect = "rotation";
    return HasOnly(leaf, {"cBhvr"}, {"by"}) && base::StringToInt(leaf->Attr("by"), &effect.rotation_units);
  }
  effect.effect = "scale";
  auto* dest = Child(leaf, "by");
  if (!HasOnly(leaf, {"cBhvr", "by"}, {}) || !HasOnly(dest, {}, {"x", "y"})) return false;
  const double x = DrawingPercent(dest->Attr("x"), NAN, -INFINITY, INFINITY);
  const double y = DrawingPercent(dest->Attr("y"), NAN, -INFINITY, INFINITY);
  const double units = std::round(x * 100000);
  if (!std::isfinite(units) || x != y || units < 1 || units > INT_MAX) return false;
  effect.scale_units = static_cast<int>(units);
  auto* names = Child(Child(leaf, "cBhvr"), "attrNameLst");
  bool scales_width = false, scales_height = false;
  if (names) for (auto* attr : names->All(P, "attrName")) {
    scales_width |= base::EqualsCaseInsensitiveASCII(attr->Value(), "ScaleX");
    scales_height |= base::EqualsCaseInsensitiveASCII(attr->Value(), "ScaleY");
  }
  return scales_width && scales_height;
}

std::string StartType(std::string_view type) {
  if (type == "afterEffect") return "afterPrevious";
  if (type == "withEffect") return "withPrevious";
  if (type == "clickEffect") return "onClick";
  return "unknown";
}

int ShapeNumber(const std::map<std::string, int>& shapes, Node* target) {
  auto it = shapes.find(Attr(target, "spid"));
  return it == shapes.end() ? -1 : it->second;
}

struct Region {
  raw_ptr<Node> list = nullptr;
  raw_ptr<Node> before = nullptr;
  std::vector<Node*> groups;
};

class Timeline {
 public:
  Timeline(Node* timing, const std::map<std::string, int>& shapes) : shapes_(shapes) {
    Visit(timing, [&](Node* n) {
      if (n->Is(P, "cTn")) {
        auto id = n->Attr("id");
        uint32_t number;
        if (base::StringToUint(id, &number)) max_id = std::max(max_id, number);
        if (!seen_.insert(id).second) protected_ids_.insert(id);
        const auto group_id = n->Attr("grpId");
        if (!group_id.empty()) {
          std::set<std::string> drawings;
          Visit(n, [&](Node* child) {
            if (child != n && child->Is(P, "cTn") && !child->Attr("grpId").empty()) return false;
            if (child->Is(P, "cBhvr")) drawings.insert(Attr(Child(Child(child, "tgtEl"), "spTgt"), "spid"));
            return true;
          });
          for (const auto& drawing : drawings) ++build_uses_[{drawing, group_id}];
        }
        if (n->Attr("nodeType") == "tmRoot") root = n;
      }
      if (n->Is(P, "tn")) {
        auto* cond = n->parent.get();
        auto* start = cond && cond->parent ? cond->parent.get() : nullptr;
        auto* clock = start ? start->parent.get() : nullptr;
        auto* container = clock ? clock->parent.get() : nullptr;
        const auto event = Attr(cond, "evt");
        const auto kind = Attr(clock, "nodeType");
        bool sibling_link = false;
        if (start && start->Is(P, "stCondLst") && container && container->parent &&
            ((kind == "withEffect" && event == "onBegin") || (kind == "afterEffect" && event == "onEnd"))) {
          Node* preceding = nullptr;
          for (const auto& sibling : container->parent->children) {
            if (sibling.get() == container) break;
            if (!sibling->name.empty()) preceding = Child(sibling.get(), "cTn");
          }
          sibling_link = preceding && preceding->Attr("id") == n->Attr("val");
        }
        if (sibling_link) sibling_conditions_.insert(cond);
        else protected_ids_.insert(n->Attr("val"));
      }
      if (n->Is(P, "bldP") || n->Is(P, "bldGraphic")) builds_[{n->Attr("spid"), n->Attr("grpId")}] = n;
      return true;
    });
    Visit(timing, [&](Node* n) {
      if (!n->Is(P, "cTn")) return true;
      const auto type = n->Attr("nodeType");
      if (type != "mainSeq" && type != "interactiveSeq") return true;
      ReadSequence(n, type == "mainSeq");
      return false;
    });
    // Some imported timelines have behaviors outside the normal main/interactive sequence.
    Visit(timing, [&](Node* n) {
      if (n->Is(P, "cTn") && (n->Attr("nodeType") == "mainSeq" || n->Attr("nodeType") == "interactiveSeq")) return false;
      if (IsEffect(n)) {
        auto e = Describe(n, "other", -1, -1);
        effects.push_back(std::move(e));
        return false;
      }
      return true;
    });
    if (timing && !root && Child(timing, "tnLst")) main_tail = -1;
  }

  std::vector<SlideObjectAnimation> effects;
  std::map<RegionKey, Region> regions;
  std::map<std::string, Node*> sequence_nodes, originals, build_entries;
  raw_ptr<Node> root = nullptr;
  uint32_t max_id = 0;
  int main_tail = 0;

 private:
  bool IsEffect(Node* node) const {
    if (node->Is(P, "cTn")) return !node->Attr("presetClass").empty() ||
        StartType(node->Attr("nodeType")) != "unknown";
    return Child(node, "cBhvr") != nullptr;
  }

  SlideObjectAnimation Describe(Node* node, const std::string& seq, int region, int trigger) {
    SlideObjectAnimation e;
    e.sequence = seq;
    e.region = region;
    e.trigger_shape = trigger;
    auto* common = node->Is(P, "cTn") ? node : Child(Child(node, "cBhvr"), "cTn");
    ReadEffectClock(common, e);
    e.id = Attr(common, "id");
    e.start = StartType(Attr(common, "nodeType"));
    auto* condition = Child(Child(common, "stCondLst"), "cond");
    base::StringToInt(Attr(condition, "delay"), &e.delay_ms);
    std::string drawing;
    bool multi_target = false;
    Visit(node, [&](Node* n) {
      if (auto* behavior = Child(n, "cBhvr")) {
        auto* target = Child(Child(behavior, "tgtEl"), "spTgt");
        if (!drawing.empty() && drawing != Attr(target, "spid")) multi_target = true;
        drawing = Attr(target, "spid");
        e.shape = ShapeNumber(*shapes_, target);
        int ms;
        if (base::StringToInt(Attr(Child(behavior, "cTn"), "dur"), &ms)) e.duration_ms = std::max(e.duration_ms, ms);
        const bool out = n->Attr("transition") == "out";
        const auto filter = n->Attr("filter");
        if (n->Is(P, "animEffect") && filter == "fade") e.effect = out ? "fadeOut" : "fadeIn";
        else if (n->Is(P, "animEffect") && filter.starts_with("wipe(") && filter.ends_with(")")) {
          e.effect = out ? "wipeOut" : "wipeIn";
          e.direction = filter.substr(5, filter.size() - 6);
        } else if (n->Is(P, "animMotion")) e.effect = "motionPath";
        else if (n->Is(P, "animRot") || n->Is(P, "animScale")) ReadEmphasis(n, e);
        else if (n->Is(P, "animClr")) e.effect = "color";
        else if (n->Is(P, "set") && e.effect == "unknown" &&
                   Value(Child(Child(behavior, "attrNameLst"), "attrName")) == "style.visibility") {
          const auto flag = Attr(Child(Child(n, "to"), "strVal"), "val");
          if (flag == "hidden" || flag == "visible") e.effect = flag == "hidden" ? "disappear" : "appear";
        }
        return false;
      }
      return true;
    });
    if (multi_target) e.shape = -1;
    const auto group_id = Attr(common, "grpId");
    auto build = builds_.find({drawing, group_id});
    if (build != builds_.end()) {
      if (auto* chart = ChartBuild(build->second)) {
        const auto mode = chart->Attr("bld");
        if (mode == "series" || mode == "category") e.by = mode;
        e.animate_background = chart->Attr("animBg") == "1" || chart->Attr("animBg") == "true";
      } else if (build->second->Attr("build") == "p") e.by = "paragraph";
      build_entries[e.id] = build->second;
    }
    return e;
  }

  bool PlainCondition(Node* common, bool wrapper) const {
    auto* start = Child(common, "stCondLst");
    if (!start) return true;
    auto* cond = Child(start, "cond");
    if (!HasOnly(start, {"cond"}, {}) || start->All(P, "cond").size() != 1) return false;
    if (!HasOnly(cond, {}, {"delay"}) && (wrapper || !sibling_conditions_.contains(cond) ||
        !HasOnly(cond, {"tn"}, {"evt", "delay"}))) return false;
    const auto delay = cond->Attr("delay");
    if (wrapper) return delay == "0" || delay == "indefinite";
    int ms;
    return base::StringToInt(delay, &ms) && ms >= 0;
  }

  // Regroup only simple PresentationML click containers. An opaque sibling or
  // referenced clock splits the sequence into independent editable regions.
  bool PlainTree(Node* node, const std::vector<SlideObjectAnimation>& parsed) const {
    bool ok = true;
    Visit(node, [&](Node* n) {
      if (n->name.empty()) return false;
      if (n->Is(P, "cTn") && protected_ids_.contains(n->Attr("id"))) ok = false;
      if (n->Is(P, "par")) ok &= HasOnly(n, {"cTn"}, {}) && n->All(P, "cTn").size() == 1;
      else if (n->Is(P, "cTn") && IsEffect(n)) {
        auto e = std::ranges::find(parsed, n->Attr("id"), &SlideObjectAnimation::id);
        const auto category = n->Attr("presetClass");
        SlideObjectAnimation checked;
        const bool emphasis = category == "emph";
        if (!ReadEffectClock(n, checked) || e == parsed.end() || e->shape == -1 || e->effect == "unknown" || e->start == "unknown" ||
            (!emphasis && category != "entr" && category != "exit") ||
            !HasOnly(n, {"stCondLst", "childTnLst"}, {"id", "fill", "nodeType", "presetClass", "presetID", "presetSubtype", "grpId", "repeatCount", "autoRev"}) ||
            !PlainCondition(n, false) || !HasOnly(Child(n, "childTnLst"), {"animEffect", "set", "animRot", "animScale"}, {})) ok = false;
        if (!n->Attr("grpId").empty()) {
          const auto found = build_entries.find(n->Attr("id"));
          if (found == build_entries.end()) ok = false;
          else {
            auto* build = found->second;
            const auto usage = build_uses_.find({build->Attr("spid"), n->Attr("grpId")});
            const auto mode = build->Attr("build");
            if (usage == build_uses_.end() || usage->second != 1) ok = false;
            if (build->Is(P, "bldGraphic")) {
              auto* sub = Child(build, "bldSub");
              auto* chart = ChartBuild(build);
              if (!HasOnly(build, {"bldSub"}, {"spid", "grpId", "uiExpand"}) || !chart ||
                  !std::ranges::all_of(sub->children, [&](const auto& child) { return child->name.empty() || child.get() == chart; }) ||
                  !HasOnly(chart, {}, {"bld", "animBg"}) ||
                  (chart->Attr("bld") != "series" && chart->Attr("bld") != "category")) ok = false;
            } else if (!HasOnly(build, {}, {"spid", "grpId", "build", "bldLvl", "uiExpand", "animBg", "rev"}) ||
                       (!mode.empty() && mode != "p" && mode != "whole" && mode != "allAtOnce")) ok = false;
          }
        }
        auto* list = Child(n, "childTnLst");
        if (!list) { ok = false; return false; }
        const auto visuals = list->All(P, "animEffect");
        const auto sets = list->All(P, "set");
        const size_t transforms = list->All(P, "animRot").size() + list->All(P, "animScale").size();
        if (emphasis ? transforms != 1 || !visuals.empty() || !sets.empty() :
            transforms || visuals.size() > 1 || sets.size() > 1 || (visuals.empty() && sets.empty())) ok = false;
        for (const auto& leaf : list->children) {
          if (leaf->name.empty()) continue;
          auto* behavior = Child(leaf.get(), "cBhvr");
          auto* clock = Child(behavior, "cTn");
          auto* target = Child(behavior, "tgtEl");
          if (!HasOnly(behavior, {"cTn", "tgtEl", "attrNameLst"}, {"override"}) ||
              !HasOnly(clock, {"stCondLst"}, {"id", "dur", "fill"}) || !PlainCondition(clock, false) ||
              protected_ids_.contains(Attr(clock, "id")) ||
              !HasOnly(target, {"spTgt"}, {}) || !HasOnly(Child(target, "spTgt"), {}, {"spid"})) ok = false;
          if (leaf->Is(P, "set")) {
            if (!HasOnly(leaf.get(), {"cBhvr", "to"}, {}) ||
                Value(Child(Child(behavior, "attrNameLst"), "attrName")) != "style.visibility" ||
                !Child(Child(leaf.get(), "to"), "strVal")) ok = false;
          } else if (leaf->Is(P, "animRot") || leaf->Is(P, "animScale")) {
            if (!ReadEmphasis(leaf.get(), checked)) ok = false;
          } else {
            const auto filter = leaf->Attr("filter");
            if (!leaf->Is(P, "animEffect") || !HasOnly(leaf.get(), {"cBhvr"}, {"filter", "transition"}) ||
                (leaf->Attr("transition") != "in" && leaf->Attr("transition") != "out") ||
                (filter != "fade" && filter != "wipe(left)" && filter != "wipe(right)" &&
                 filter != "wipe(up)" && filter != "wipe(down)")) ok = false;
          }
        }
        return false;
      } else if (n->Is(P, "cTn")) {
        auto* cond = Child(Child(n, "stCondLst"), "cond");
        if ((Child(node, "cTn") != n && Attr(cond, "delay") == "indefinite") ||
            !HasOnly(n, {"childTnLst", "stCondLst"}, {"id", "fill"}) ||
            (!n->Attr("fill").empty() && n->Attr("fill") != "hold") || !PlainCondition(n, true)) ok = false;
      } else if (n->Is(P, "childTnLst")) ok &= HasOnly(n, {"par"}, {});
      else if (n->Is(P, "stCondLst")) return false;
      else ok = false;
      return ok;
    });
    return ok && !parsed.empty();
  }

  void ReadSequence(Node* seq, bool main) {
    const auto name = main ? std::string("main") : "seq:" + seq->Attr("id");
    sequence_nodes[name] = seq;
    auto* cond = Child(Child(seq, "stCondLst"), "cond");
    const int trigger = Attr(cond, "evt") == "onClick" ? ShapeNumber(*shapes_, Child(Child(cond, "tgtEl"), "spTgt")) : -1;
    const bool simple_trigger = trigger != -1 && HasOnly(Child(seq, "stCondLst"), {"cond"}, {}) &&
        Child(seq, "stCondLst")->All(P, "cond").size() == 1 && HasOnly(cond, {"tgtEl"}, {"evt", "delay"}) &&
        (cond->Attr("delay").empty() || cond->Attr("delay") == "0") &&
        HasOnly(Child(cond, "tgtEl"), {"spTgt"}, {}) && HasOnly(Child(Child(cond, "tgtEl"), "spTgt"), {}, {"spid"});
    int region = 0;
    auto* list = Child(seq, "childTnLst");
    regions[{name, region}].list = list;
    if (!list) return;
    for (const auto& group : list->children) {
      if (group->name.empty()) continue;
      std::vector<SlideObjectAnimation> parsed;
      Visit(group.get(), [&](Node* n) {
        if (!IsEffect(n)) return true;
        parsed.push_back(Describe(n, name, region, trigger));
        if (n->Is(P, "cTn")) originals[parsed.back().id] = n;
        return false;
      });
      auto& current = regions[{name, region}];
      const bool plain = (main || simple_trigger) && PlainTree(group.get(), parsed) &&
          (!region || !current.groups.empty() || parsed.front().start == "onClick");
      if (plain) current.groups.push_back(group.get());
      else {
        current.before = group.get();
        regions[{name, ++region}].list = list;
      }
      for (auto& e : parsed) {
        e.editable = plain;
        effects.push_back(std::move(e));
      }
    }
    if (main) main_tail = region;
  }

  const raw_ref<const std::map<std::string, int>> shapes_;
  std::set<Node*> sibling_conditions_;
  std::set<std::string> seen_, protected_ids_;
  std::map<std::pair<std::string, std::string>, int> build_uses_;
  std::map<std::pair<std::string, std::string>, Node*> builds_;
};

Node* AddClock(Node* owner, uint32_t& next) {
  auto* clock = owner->Add("cTn");
  clock->SetAttr("id", base::NumberToString(++next));
  return clock;
}

Node* Start(Node* clock, const std::string& delay) {
  auto* list = Child(clock, "stCondLst");
  if (!list) list = clock->Add("stCondLst", Child(clock, "childTnLst"));
  auto* condition = Child(list, "cond");
  if (!condition) condition = list->Add("cond");
  condition->SetAttr("delay", delay);
  return condition;
}

Node* Sequence(Node* root, uint32_t& next, const std::string& trigger) {
  auto* entries = chart_xml::Element(root, "childTnLst", " subTnLst ");
  auto* seq = entries->Add("seq");
  seq->SetAttr("concurrent", "1");
  seq->SetAttr("nextAc", "seek");
  auto* clock = AddClock(seq, next);
  clock->SetAttr("nodeType", trigger.empty() ? "mainSeq" : "interactiveSeq");
  if (trigger.empty()) clock->SetAttr("dur", "indefinite");
  else {
    clock->SetAttr("restart", "whenNotActive");
    auto* cond = Start(clock, "0");
    cond->SetAttr("evt", "onClick");
    cond->Add("tgtEl")->Add("spTgt")->SetAttr("spid", trigger);
    auto* end = clock->Add("endSync");
    end->SetAttr("evt", "end");
    end->SetAttr("delay", "0");
    end->Add("rtn")->SetAttr("val", "all");
  }
  clock->Add("childTnLst");
  if (trigger.empty()) {
    for (const auto* tag : {"prevCondLst", "nextCondLst"}) {
      auto* cond = seq->Add(tag)->Add("cond");
      cond->SetAttr("evt", std::string_view(tag) == "prevCondLst" ? "onPrev" : "onNext");
      cond->SetAttr("delay", "0");
      cond->Add("tgtEl")->Add("sldTgt");
    }
  } else {
    auto* cond = seq->Add("nextCondLst")->Add("cond");
    cond->SetAttr("evt", "onClick");
    cond->SetAttr("delay", "0");
    cond->Add("tgtEl")->Add("spTgt")->SetAttr("spid", trigger);
  }
  return clock;
}

Node* NewEffect(Node* list, uint32_t& next, const SlideObjectAnimation& e, const std::string& drawing) {
  const bool exit = e.effect == "fadeOut" || e.effect == "disappear" || e.effect == "wipeOut";
  const bool instant = e.effect == "appear" || e.effect == "disappear";
  const bool wipe = e.effect == "wipeIn" || e.effect == "wipeOut";
  auto* clock = AddClock(list->Add("par"), next);
  const bool spin = e.effect == "rotation", scale = e.effect == "scale";
  clock->SetAttr("presetClass", spin || scale ? "emph" : exit ? "exit" : "entr");
  clock->SetAttr("presetID", spin ? "8" : scale ? "6" : instant ? "1" : wipe ? "22" : "10");
  clock->SetAttr("fill", "hold");
  Start(clock, base::NumberToString(e.delay_ms));
  auto* leaf = clock->Add("childTnLst")->Add(spin ? "animRot" : scale ? "animScale" : instant ? "set" : "animEffect");
  if (spin) leaf->SetAttr("by", base::NumberToString(e.rotation_units));
  else if (!scale && !instant) {
    leaf->SetAttr("transition", exit ? "out" : "in");
    leaf->SetAttr("filter", wipe ? "wipe(" + e.direction + ")" : "fade");
  }
  auto* behavior = leaf->Add("cBhvr");
  auto* simple = AddClock(behavior, next);
  simple->SetAttr("dur", base::NumberToString(e.duration_ms));
  simple->SetAttr("fill", "hold");
  behavior->Add("tgtEl")->Add("spTgt")->SetAttr("spid", drawing);
  if (instant) {
    behavior->Add("attrNameLst")->Add("attrName")->SetText("style.visibility");
    leaf->Add("to")->Add("strVal")->SetAttr("val", exit ? "hidden" : "visible");
  } else if (scale) {
    auto* names = behavior->Add("attrNameLst");
    names->Add("attrName")->SetText("ScaleX");
    names->Add("attrName")->SetText("ScaleY");
    auto* dest = leaf->Add("by");
    dest->SetAttr("x", base::NumberToString(e.scale_units));
    dest->SetAttr("y", base::NumberToString(e.scale_units));
  } else if (spin) behavior->Add("attrNameLst")->Add("attrName")->SetText("r");
  return clock;
}

}  // namespace

void ReadObjectAnimations(Node* timing, const std::map<std::string, int>& shapes,
                          std::vector<SlideObjectAnimation>& effects, int& main_tail) {
  Timeline index(timing, shapes);
  effects = std::move(index.effects);
  main_tail = index.main_tail;
}

bool WriteObjectAnimations(Node* slide, const std::map<int, std::string>& shapes,
                           const std::vector<SlideObjectAnimation>& desired) {
  std::map<std::string, int> by_drawing;
  for (const auto& [id, drawing] : shapes) by_drawing.emplace(drawing, id);
  auto* timing = Child(slide, "timing");
  Timeline index(timing, by_drawing);
  if (index.effects == desired) return true;
  if (index.main_tail < 0) return false;
  if (!timing) timing = slide->Add("timing", Child(slide, "extLst"));
  auto& next = index.max_id;
  // Every newly materialized effect needs at most two containers and two behavior clocks.
  if (uint64_t(next) + 8 * uint64_t(desired.size()) + 8 > UINT32_MAX) return false;
  if (!index.root) {
    auto* list = chart_xml::Element(timing, "tnLst", " bldLst extLst ");
    index.root = AddClock(list->Add("par"), next);
    index.root->SetAttr("nodeType", "tmRoot");
    index.root->SetAttr("dur", "indefinite");
    index.root->SetAttr("restart", "never");
  }
  using Items = std::vector<SlideObjectAnimation>;
  std::map<RegionKey, Items> before, after;
  for (const auto& e : index.effects) if (e.editable) before[{e.sequence, e.region}].push_back(e);
  for (const auto& e : desired) if (e.editable) after[{e.sequence, e.region}].push_back(e);
  for (const auto& [key, entries] : before) after.try_emplace(key);
  // Keep original effect subtrees (including behavior clock IDs) and build entries
  // alive while moving an effect between sequences.
  std::map<std::string, std::unique_ptr<Node>> copies;
  std::map<std::string, const SlideObjectAnimation*> originals;
  for (const auto& e : index.effects)
    if (e.editable) originals[e.id] = &e;
  std::set<std::string> templates;
  for (const auto& [key, entries] : before) {
    if (entries != after[key]) for (const auto& e : entries) templates.insert(e.id);
  }
  for (const auto& e : desired) if (!e.copy_source.empty()) templates.insert(e.copy_source);
  std::map<std::string, std::unique_ptr<Node>> build_templates;
  for (const auto& id : templates) {
    if (!originals.contains(id)) return false;
    if (auto build = index.build_entries.find(id); build != index.build_entries.end())
      build_templates.emplace(id, build->second->Clone());
    auto* owner = index.originals.at(id)->parent.get();
    auto copy = owner->Clone();
    // A moved subtree may have inherited a prefix from its old timing container.
    std::set<std::string> declared;
    for (const auto& attr : copy->attrs) declared.insert(attr.name);
    for (auto* ancestor = owner->parent.get(); ancestor; ancestor = ancestor->parent) {
      for (const auto& attr : ancestor->attrs) {
        if (attr.uri == "http://www.w3.org/2000/xmlns/" && declared.insert(attr.name).second)
          copy->attrs.push_back(attr);
      }
    }
    copies.emplace(id, std::move(copy));
  }
  std::set<std::string> retained_builds;
  for (const auto& e : desired)
    if (originals.contains(e.id) && (originals.at(e.id)->by == e.by ||
        (IsChartBuild(*originals.at(e.id)) && IsChartBuild(e)))) retained_builds.insert(e.id);
  std::set<std::string> build_ids;
  Visit(timing, [&](Node* n) {
    if (!n->Attr("grpId").empty()) build_ids.insert(n->Attr("grpId"));
    return true;
  });
  uint32_t next_build = 0;
  for (auto& [key, items] : after) {
    if (before[key] == items) continue;
    auto& region = index.regions[key];
    if (!region.list) {
      auto*& seq = index.sequence_nodes[key.first];
      if (!seq) {
        if (items.empty()) continue;
        const int trigger = items.front().trigger_shape;
        if (key.first != "main" && !shapes.contains(trigger)) return false;
        seq = Sequence(index.root, next, key.first == "main" ? "" : shapes.at(trigger));
      }
      region.list = chart_xml::Element(seq, "childTnLst", " subTnLst ");
    }
    for (auto* group : region.groups) region.list->Take(group);
    Node* group_list = nullptr;
    Node* previous_effect = nullptr;
    for (const auto& e : items) {
      if (!shapes.contains(e.shape)) return false;
      if (!group_list || e.start == "onClick") {
        auto* clock = AddClock(region.list->Add("par", region.before), next);
        clock->SetAttr("fill", "hold");
        Start(clock, e.start == "onClick" && (key.first == "main" || group_list) ? "indefinite" : "0");
        group_list = clock->Add("childTnLst");
        previous_effect = nullptr;
      }
      const auto& source_id = e.copy_source.empty() ? e.id : e.copy_source;
      const auto prior = originals.find(source_id);
      Node* clock;
      if (prior != originals.end() && prior->second->effect == e.effect && prior->second->direction == e.direction) {
        auto it = copies.find(source_id);
        if (it == copies.end()) return false;
        auto copy = it->second->Clone();
        if (!e.copy_source.empty()) {
          // Editable effect subtrees contain only sibling-relative start links, rewritten below.
          Visit(copy.get(), [&](Node* n) {
            if (n->Is(P, "cTn")) n->SetAttr("id", base::NumberToString(++next));
            if (n->Is(P, "spTgt")) n->SetAttr("spid", shapes.at(e.shape));
            return true;
          });
        }
        clock = Child(group_list->Insert(std::move(copy)), "cTn");
        Visit(Child(clock, "childTnLst"), [&](Node* n) {
          if (prior->second->duration_ms != e.duration_ms &&
              (n->Is(P, "animEffect") || n->Is(P, "animRot") || n->Is(P, "animScale") ||
               (n->Is(P, "set") && (e.effect == "appear" || e.effect == "disappear"))))
            Child(Child(n, "cBhvr"), "cTn")->SetAttr("dur", base::NumberToString(e.duration_ms));
          if (n->Is(P, "animRot") && prior->second->rotation_units != e.rotation_units)
            n->SetAttr("by", base::NumberToString(e.rotation_units));
          if (n->Is(P, "animScale") && prior->second->scale_units != e.scale_units) {
            auto* point = Child(n, "by");
            point->SetAttr("x", base::NumberToString(e.scale_units));
            point->SetAttr("y", base::NumberToString(e.scale_units));
          }
          return true;
        });
      } else {
        clock = NewEffect(group_list, next, e, shapes.at(e.shape));
      }
      if (e.repeats_milli != 1000) clock->SetAttr("repeatCount", base::NumberToString(e.repeats_milli));
      else std::erase_if(clock->attrs, [](const Attribute& a) { return a.name == "repeatCount"; });
      if (e.auto_reverse) clock->SetAttr("autoRev", "1");
      else std::erase_if(clock->attrs, [](const Attribute& a) { return a.name == "autoRev"; });
      clock->SetAttr("nodeType", e.start == "onClick" ? "clickEffect" : e.start == "withPrevious" ? "withEffect" : "afterEffect");
      auto* condition = Start(clock, base::NumberToString(e.delay_ms));
      std::erase_if(condition->attrs, [](const Attribute& a) { return a.name == "evt"; });
      if (auto* prior_clock = Child(condition, "tn")) condition->Take(prior_clock);
      if (previous_effect && e.start != "onClick") {
        condition->SetAttr("evt", e.start == "afterPrevious" ? "onEnd" : "onBegin");
        condition->Add("tn")->SetAttr("val", previous_effect->Attr("id"));
      }
      previous_effect = clock;
      Node* build = nullptr;
      auto existing = index.build_entries.find(e.id);
      if (existing != index.build_entries.end() && retained_builds.contains(e.id)) {
        build = existing->second;
      } else {
        const bool clone_build = !e.copy_source.empty() && build_templates.contains(source_id) &&
            (prior->second->by == e.by || (IsChartBuild(e) && IsChartBuild(*prior->second)));
        if (clone_build || e.by != "object") {
          auto* builds = chart_xml::Element(timing, "bldLst", " extLst ");
          if (clone_build) build = builds->Insert(build_templates.at(source_id)->Clone());
          else if (IsChartBuild(e)) {
            build = builds->Add("bldGraphic");
            const auto* ns = slide->uri.starts_with("http://purl.") ? "http://purl.oclc.org/ooxml/drawingml/main" :
                "http://schemas.openxmlformats.org/drawingml/2006/main";
            chart_xml::Foreign(build->Add("bldSub"), "a:bldChart", ns);
          } else {
            build = builds->Add("bldP");
            build->SetAttr("build", "p");
            build->SetAttr("bldLvl", "9");
          }
          while (build_ids.contains(base::NumberToString(next_build))) ++next_build;
          build->SetAttr("grpId", base::NumberToString(next_build++));
          build->SetAttr("spid", shapes.at(e.shape));
        }
      }
      if (build) {
        clock->SetAttr("grpId", build->Attr("grpId"));
        if (auto* chart = ChartBuild(build)) {
          chart->SetAttr("bld", e.by);
          chart->SetAttr("animBg", e.animate_background ? "1" : "0");
        }
      } else std::erase_if(clock->attrs, [](const Attribute& a) { return a.name == "grpId"; });
    }
  }
  for (const auto& [id, build] : index.build_entries) {
    if (!originals.contains(id)) continue;
    if (!retained_builds.contains(id))
      build->parent->Take(build);
  }
  if (auto* builds = Child(timing, "bldLst"); builds && std::ranges::none_of(builds->children,
      [](const auto& child) { return !child->name.empty(); })) timing->Take(builds);
  std::set<std::string> removed_sequences;
  for (const auto& [key, old] : before) {
    if (key.first == "main" || removed_sequences.contains(key.first) || old.empty() || !after[key].empty()) continue;
    auto* seq = index.sequence_nodes.at(key.first);
    if (auto* list = Child(seq, "childTnLst"); list && std::ranges::none_of(list->children,
        [](const auto& n) { return !n->name.empty(); }) &&
        HasOnly(seq, {"stCondLst", "endSync", "childTnLst"}, {"id", "nodeType", "restart", "dur"}) &&
        HasOnly(seq->parent, {"cTn", "nextCondLst"}, {"concurrent", "nextAc"})) {
      // Leave external references to the sequence clock valid.
      bool referenced = false;
      Visit(timing, [&](Node* n) { referenced |= n->Is(P, "tn") && n->Attr("val") == seq->Attr("id"); return !referenced; });
      if (!referenced) {
        for (auto& [region_key, region] : index.regions)
          if (region_key.first == key.first) { region.list = nullptr; region.before = nullptr; }
        removed_sequences.insert(key.first);
        seq->parent->parent->Take(seq->parent);
      }
    }
  }
  return true;
}
}  // namespace croffice::ooxml
