/*
 * Forgent3D structured export (`-o out.fgjson`): the evaluated node tree as JSON.
 *
 * The .csg export is the same tree printed as OpenSCAD text, and a consumer that rebuilds geometry from
 * it runs into everything text loses:
 *  - numbers are cut to 6 significant digits (here: shortest text that reads back to the same double);
 *  - no node says where it came from (here: every node carries file:line:col of the call that made it,
 *    and user-module groups carry the module's name — the instance path is the chain of ancestors);
 *  - strings are printed unescaped, inf/nan are bare words, some arguments are positional (here: JSON);
 *  - the console (warnings, echo, assert) is a separate stream without structure (here: `log`, each
 *    message with its location — echo included, which the console prints without one);
 *  - the Customizer parameters need a second run with `-o out.param` (here: `params`, same evaluation).
 *
 * Node arguments keep the .csg's names and value conventions (`size`, `center`, `$fn`…), so a reader of
 * one reads the other; only the text layer differs. `-O fgjson/csg=true` also embeds the .csg text of
 * this very evaluation (full precision too), for an oracle that must render exactly the tree the
 * consumer built — a second run could differ (rands() without a seed).
 *
 * Shape:
 *   { "format": "forgent3d-openscad-tree", "version": 1,
 *     "tree": [node…], "aborted"?: true, "params": {…}, "log": [{"group", "text", "at"?}…], "csg"?: "…",
 *     "files": ["/project/model.scad", …] }
 *   node = { "node": "cube", "modifier"?: "%"|"#", "module"?: "name" | "call"?: "translate",
 *            "at"?: [file index, first line, first column, last line, last column],
 *            "defined"?: [file index, …], "scope"?: {name: value…}, "specials"?: {"$fn", "$fa", "$fs"},
 *            "args": {…}, "children"?: [node…] }
 * Non-finite numbers are the strings "inf", "-inf", "nan" (JSON has no such numbers). ListNode and the
 * root are not nodes: their children are spliced into the parent's list, as the .csg does.
 * "scope" / "specials" (`-O fgjson/scope=name,name…`, `all` for every user module): a user module's group
 * carries where the module is defined ("defined", the `at` of its definition) and what it saw — its
 * parameters after defaults, overwritten by the body's top-level
 * assignments, and `$fn`/`$fa`/`$fs` as they were at the call (core/FgjsonScope.h). Inside a scope undef is
 * null, a non-finite number {"nonfinite": "inf"}, a range {"range": [begin, step, end]}, a function or object
 * {"function": true} / {"object": true}, a list past the budget (20000 scalars a module) {"omitted": size}.
 * "aborted": evaluation stopped at an exception (a failed assert(), recursion…) — the tree is what came
 * before it, which OpenSCAD renders as if it were the model. Without it, every ERROR in the log was one
 * OpenSCAD logged and went on past (polygon(points = undef) is an empty polygon).
 *
 * `-O fgjson/preview=true` (full build): OpenSCAD's own render of the whole model, as the GUI's F5 shows it, in a
 * binary sidecar `<out>.preview` (format in `writePreview`): the root's geometry with its face colours — `color()`
 * carried through the booleans by Manifold, the colour scheme's face colour where there is none, its back-face
 * colour on faces that came from a subtracted object — plus each `%` subtree (which the render leaves out) and each
 * `#` subtree (rendered, and drawn again translucent) as its own mesh, in world coordinates. The JSON says
 * `"preview": {"meshes", "triangles"}`, or `"preview": null` when this build cannot render. Consumer:
 * packages/cloud/lib/scad-preview.ts in forgent3d-platform.
 */

#include "io/export.h"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <ostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Feature.h"
#include "core/AST.h"
#include "core/Arguments.h"
#include "core/Context.h"
#include "core/FgjsonScope.h"
#include "core/UserModule.h"
#include "core/Value.h"
#include "core/CgalAdvNode.h"
#include "core/ColorNode.h"
#include "core/CsgOpNode.h"
#include "core/CurveDiscretizer.h"
#include "core/ImportNode.h"
#include "core/LinearExtrudeNode.h"
#include "core/ModuleInstantiation.h"
#include "core/OffsetNode.h"
#include "core/ProjectionNode.h"
#include "core/RenderNode.h"
#include "core/RoofNode.h"
#include "core/RotateExtrudeNode.h"
#include "core/SourceFile.h"
#include "core/SurfaceNode.h"
#include "core/TextNode.h"
#include "core/TransformNode.h"
#include "core/Tree.h"
#include "core/node.h"
#include "core/primitives.h"
#include "utils/full_precision.h"
#include "utils/printutils.h"
#include "geometry/Geometry.h"
#include "geometry/GeometryEvaluator.h"
#include "geometry/Polygon2d.h"
#include "geometry/PolySet.h"
#include "geometry/PolySetUtils.h"
#ifdef ENABLE_MANIFOLD
#include "geometry/manifold/ManifoldGeometry.h"
#include "geometry/manifold/manifoldutils.h"
#endif

#include <map>

namespace {

/** Past this many messages the log says how many it dropped: a loop that echoes a million lines must not fill memory. */
constexpr size_t MAX_MESSAGES = 10000;

struct Logged {
  Message message;
  Location origin;
};
std::vector<Logged> logged;
size_t dropped = 0;

void tap(const Message& message)
{
  if (logged.size() >= MAX_MESSAGES) {
    ++dropped;
    return;
  }
  logged.push_back({message, message_origin ? *message_origin : Location::NONE});
}

std::string quote(const std::string& text)
{
  std::string out;
  out.reserve(text.size() + 2);
  out += '"';
  for (unsigned char c : text) {
    switch (c) {
    case '"': out += "\\\""; break;
    case '\\': out += "\\\\"; break;
    case '\n': out += "\\n"; break;
    case '\r': out += "\\r"; break;
    case '\t': out += "\\t"; break;
    default:
      if (c < 0x20) {
        static const char *hex = "0123456789abcdef";
        out += "\\u00";
        out += hex[c >> 4];
        out += hex[c & 15];
      } else {
        out += static_cast<char>(c);
      }
    }
  }
  out += '"';
  return out;
}

std::string num(double value)
{
  return std::isfinite(value) ? shortest_double(value) : quote(shortest_double(value));
}

std::string numf(float value)
{
  if (!std::isfinite(value)) return quote(shortest_double(value));
  char buf[32];
  const auto result = std::to_chars(buf, buf + sizeof(buf), value);
  return {buf, result.ptr};
}

std::string boolean(bool value) { return value ? "true" : "false"; }

std::string vec(std::initializer_list<double> values)
{
  std::string out = "[";
  bool first = true;
  for (double v : values) {
    if (!first) out += ",";
    first = false;
    out += num(v);
  }
  return out + "]";
}

/**
 * text()'s outline as JSON: `[[start, segment…], …]`, one array per closed contour over all glyphs (OpenSCAD fills
 * them together, nonzero winding, orientation as the font has it). A segment is `[x, y]` (a line), `[cx, cy, x, y]`
 * (a quadratic Bézier) or `[c1x, c1y, c2x, c2y, x, y]` (a cubic) — each from where the previous one ended.
 */
class ContourSink : public FreetypeRenderer::OutlineSink
{
public:
  void move_to(const Vector2d& to) override
  {
    close();
    contour = "[" + vec({to[0], to[1]});
  }
  void line_to(const Vector2d& to) override { add({to[0], to[1]}); }
  void conic_to(const Vector2d& c, const Vector2d& to) override { add({c[0], c[1], to[0], to[1]}); }
  void cubic_to(const Vector2d& c1, const Vector2d& c2, const Vector2d& to) override { add({c1[0], c1[1], c2[0], c2[1], to[0], to[1]}); }
  std::string finish()
  {
    close();
    return out + "]";
  }

private:
  std::string out = "[";
  std::string contour;
  size_t segments = 0;
  void add(std::initializer_list<double> values)
  {
    contour += "," + vec(values);
    ++segments;
  }
  void close()
  {
    if (segments > 0) {
      if (out.size() > 1) out += ",";
      out += contour + "]";
    }
    contour.clear();
    segments = 0;
  }
};

/** `-O fgjson/scope=…`: the modules whose scope is exported; `all` = every user module. Empty = none (the default). */
std::unordered_set<std::string> scopeModules;
bool scopeAll = false;

/** Past this many numbers/strings in one module's scope the rest is left out: a VNF handed to a module is no knob. */
constexpr size_t SCOPE_BUDGET = 20000;

/**
 * A value as JSON, within `budget` scalars: undef → null; a non-finite number → {"nonfinite": "inf"} (a scope
 * holds real strings, so the bare-string convention of node arguments would be ambiguous here); a range →
 * {"range": [begin, step, end]}; a function or an object → {"function": true} / {"object": true}; a list past the
 * budget → {"omitted": size}.
 */
void scopeValue(std::string& out, const Value& value, size_t& budget)
{
  switch (value.type()) {
  case Value::Type::UNDEFINED: out += "null"; break;
  case Value::Type::BOOL: out += value.toBool() ? "true" : "false"; break;
  case Value::Type::NUMBER: {
    const double v = value.toDouble();
    out += std::isfinite(v) ? shortest_double(v) : "{\"nonfinite\":" + quote(shortest_double(v)) + "}";
    if (budget) --budget;
    break;
  }
  case Value::Type::STRING: {
    const auto& text = value.toStrUtf8Wrapper().toString();
    out += quote(text.size() > 4096 ? text.substr(0, 4096) : text);
    if (budget) --budget;
    break;
  }
  case Value::Type::VECTOR:
  case Value::Type::EMBEDDED_VECTOR: {
    const auto& v = value.toVector();
    if (v.size() > budget) {
      out += "{\"omitted\":" + std::to_string(v.size()) + "}";
      break;
    }
    out += "[";
    bool first = true;
    for (const auto& item : v) {
      if (!first) out += ",";
      first = false;
      scopeValue(out, item, budget);
    }
    out += "]";
    break;
  }
  case Value::Type::RANGE: {
    const auto& r = value.toRange();
    out += "{\"range\":" + vec({r.begin_value(), r.step_value(), r.end_value()}) + "}";
    break;
  }
  case Value::Type::FUNCTION: out += "{\"function\":true}"; break;
  case Value::Type::OBJECT: out += "{\"object\":true}"; break;
  }
}

}  // namespace

void fgjson_scope_modules(const std::string& list)
{
  scopeModules.clear();
  scopeAll = false;
  std::string name;
  for (const char c : list + ",") {
    if (c != ',') {
      name += c;
      continue;
    }
    if (name == "all") scopeAll = true;
    else if (!name.empty()) scopeModules.insert(name);
    name.clear();
  }
}

bool fgjson_scope_wanted(const std::string& module)
{
  return scopeAll || (!scopeModules.empty() && scopeModules.count(module) > 0);
}

std::string fgjson_call_specials(const Arguments& call, const std::shared_ptr<const Context>& caller)
{
  std::string out = "\"specials\":{";
  bool first = true;
  size_t budget = 3;
  for (const char *name : {"$fn", "$fa", "$fs"}) {
    const Value *found = nullptr;
    for (const auto& argument : call) {
      if (argument.name && *argument.name == name) found = &argument.value;
    }
    boost::optional<const Value&> inherited;
    if (!found) inherited = caller->try_lookup_variable(name);
    if (!found && !inherited) continue;
    if (!first) out += ",";
    first = false;
    out += quote(name) + ":";
    scopeValue(out, found ? *found : *inherited, budget);
  }
  return out + "}";
}

std::string fgjson_module_scope(const UserModule& module, const Context& context, const std::string& specials)
{
  // parameters in declaration order, then the body's top-level assignments; a name assigned in the body is the
  // body's value (BOSL2 normalises `edges = _edges(edges, …)` there), listed once
  std::vector<std::string> names;
  std::unordered_set<std::string> seen;
  for (const auto& parameter : module.parameters) {
    if (seen.insert(parameter->getName()).second) names.push_back(parameter->getName());
  }
  for (const auto& assignment : module.body->assignments) {
    if (seen.insert(assignment->getName()).second) names.push_back(assignment->getName());
  }
  std::string out = "\"scope\":{";
  bool first = true;
  size_t budget = SCOPE_BUDGET;
  for (const auto& name : names) {
    if (name.empty() || name[0] == '$') continue;
    const auto value = context.lookup_local_variable(name);
    if (!value) continue;
    if (!first) out += ",";
    first = false;
    out += quote(name) + ":";
    scopeValue(out, *value, budget);
  }
  return out + "}," + specials;
}

/** Not in the anonymous namespace: FreetypeRenderer::Params befriends it by name to read text()'s parameters. */
class FgjsonWriter
{
public:
  explicit FgjsonWriter(std::ostream& out, const Tree *tree = nullptr, bool mesh = false, bool preview = false)
    : out(out), tree(tree), mesh(mesh), preview(preview) {}

  /** A `%` or `#` subtree the preview draws on its own: the outermost node that carries the modifier, and where it sits. */
  struct Extra {
    const AbstractNode *node;
    Transform3d world;
    bool background;
  };
  std::vector<Extra> extras;

  /** A node list: `nodes` spliced through ListNode/RootNode, each written as one JSON object. */
  void list(const AbstractNode& node, bool background, bool highlight, bool& first, const Transform3d& world = Transform3d::Identity())
  {
    // the preview wants the outermost modified node, so this is read before the flags inherit
    if (preview && !background && (node.modinst->isBackground() || (!highlight && node.modinst->isHighlight()))) {
      extras.push_back({&node, world, node.modinst->isBackground()});
    }
    background = background || node.modinst->isBackground();
    highlight = highlight || node.modinst->isHighlight();
    if (dynamic_cast<const ListNode *>(&node) || dynamic_cast<const RootNode *>(&node)) {
      for (const auto& child : node.getChildren()) list(*child, background, highlight, first, world);
      return;
    }
    if (!first) out << ",";
    first = false;
    write(node, background, highlight, world);
  }

  std::string at(const Location& loc)
  {
    if (loc.isNone()) return "";
    const auto file = loc.fileName();
    auto found = fileIndex.find(file);
    size_t index;
    if (found == fileIndex.end()) {
      index = files.size();
      fileIndex.emplace(file, index);
      files.push_back(file);
    } else {
      index = found->second;
    }
    std::ostringstream s;
    s << "[" << index << "," << loc.firstLine() << "," << loc.firstColumn() << "," << loc.lastLine() << "," << loc.lastColumn() << "]";
    return s.str();
  }

  std::vector<std::string> files;

private:
  std::ostream& out;
  const Tree *tree;
  /** -O fgjson/mesh=true: inline OpenSCAD's render of the nodes a consumer has no exact counterpart for. */
  bool mesh;
  /** -O fgjson/preview=true: collect the `%` / `#` subtrees (`extras`) for the preview sidecar. */
  bool preview;
  std::unordered_map<std::string, size_t> fileIndex;
  std::vector<std::pair<const char *, std::string>> args;

  void arg(const char *name, std::string value) { args.emplace_back(name, std::move(value)); }

  void write(const AbstractNode& node, bool background, bool highlight, const Transform3d& world)
  {
    // the .csg's keyword: TransformNode::name() is "transform" but it prints itself as multmatrix(…)
    out << "{\"node\":" << quote(dynamic_cast<const TransformNode *>(&node) ? std::string("multmatrix") : node.name());
    if (background) out << ",\"modifier\":\"%\"";
    else if (highlight) out << ",\"modifier\":\"#\"";
    const auto verbose = node.verbose_name();
    if (verbose.rfind("module ", 0) == 0) {
      out << ",\"module\":" << quote(verbose.substr(7));
    } else if (node.modinst->name() != node.name() && !(dynamic_cast<const TransformNode *>(&node) && node.modinst->name() == "multmatrix")) {
      out << ",\"call\":" << quote(node.modinst->name());
    }
    const auto where = at(node.modinst->location());
    if (!where.empty()) out << ",\"at\":" << where;
    if (const auto *scoped = dynamic_cast<const ScopedGroupNode *>(&node)) {
      const auto defined = at(scoped->defined);
      if (!defined.empty()) out << ",\"defined\":" << defined;
      out << "," << scoped->scope;
    }

    args.clear();
    collectArgs(node);
    out << ",\"args\":{";
    for (size_t i = 0; i < args.size(); ++i) {
      if (i) out << ",";
      out << "\"" << args[i].first << "\":" << args[i].second;
    }
    out << "}";

    if (mesh && tree && wantsRender(node)) {
      // What OpenSCAD says while rendering a fallback (an unclosed polyhedron's "Input mesh is not closed!")
      // is what it says in its own render, which carries on: a warning here, not an error that fails the export.
      const auto from = logged.size();
      rendered(node);
      for (auto k = from; k < logged.size(); ++k) {
        if (logged[k].message.group == message_group::Error) logged[k].message.group = message_group::Warning;
      }
    }

    if (!node.getChildren().empty()) {
      const auto *transform = dynamic_cast<const TransformNode *>(&node);
      const Transform3d below = transform ? Transform3d(world * transform->matrix) : world;
      out << ",\"children\":[";
      bool first = true;
      for (const auto& child : node.getChildren()) list(*child, false, false, first, below);
      out << "]";
    }
    out << "}";
  }

  /**
   * The nodes that only a render can answer: files read as meshes or drawings (import, surface), and the
   * operations whose result is not a simple function of their children's exact shapes (projection without cut,
   * roof). Every offset, too: the consumer's exact offset (OCCT) gives up on outlines Clipper takes, and keeps
   * this as its fallback. And a polyhedron that is not a closed surface as written: OpenSCAD repairs it or drops
   * it when it meets a boolean, and the consumer, which sews the faces as written, takes that answer. The consumer
   * decides whether it uses the render (Write.scad's DXF fonts it builds exactly); only this option asks for it.
   */
  static bool wantsRender(const AbstractNode& node)
  {
    const auto name = node.name();
    if (name == "import" || name == "surface" || name == "roof" || name == "offset") return true;
    if (const auto *n = dynamic_cast<const ProjectionNode *>(&node)) return !n->cut_mode;
    if (const auto *n = dynamic_cast<const PolyhedronNode *>(&node)) return !closedAsWritten(*n);
    return false;
  }

  /**
   * Every face has three distinct corners and every edge is used once each way: a closed, consistently wound
   * surface, which the consumer sews as written. The same test as transpile.ts `closedAsWritten` — it decides
   * whether to ask for renders at all.
   */
  static bool closedAsWritten(const PolyhedronNode& n)
  {
    std::map<std::pair<int, int>, int> used;
    for (const auto& face : n.faces) {
      std::vector<int> f;
      for (const int i : face) {
        if (i < 0 || i >= static_cast<int>(n.points.size())) return false;
        if (f.empty() || f.back() != i) f.push_back(i);
      }
      if (f.size() > 1 && f.front() == f.back()) f.pop_back();
      if (f.size() < 3) return false;
      for (size_t k = 0; k < f.size(); ++k) {
        if (++used[{f[k], f[(k + 1) % f.size()]}] > 1) return false;
      }
    }
    for (const auto& [edge, count] : used) {
      if (!used.count({edge.second, edge.first})) return false;
    }
    return true;
  }

  /** `"rendered": {"dim": 3, "points", "faces"}` / `{"dim": 2, "points", "paths"}` — OpenSCAD's own render of `node`. */
  void rendered(const AbstractNode& node)
  {
#if defined(ENABLE_CGAL) || defined(ENABLE_MANIFOLD)
    GeometryEvaluator evaluator(*tree);
    auto geom = evaluator.evaluateGeometry(node, false);
    if (!geom || geom->isEmpty()) {
      out << ",\"rendered\":null";
      return;
    }
#ifdef ENABLE_MANIFOLD
    // A polyhedron as it enters a boolean: converted to a manifold, repaired if it can be, dropped if not —
    // null is OpenSCAD dropping it ("Input mesh is not closed!").
    if (dynamic_cast<const PolyhedronNode *>(&node)) {
      const auto ps = PolySetUtils::getGeometryAsPolySet(geom);
      const auto manifold = ps ? ManifoldUtils::createManifoldFromPolySet(*ps) : nullptr;
      if (!manifold || manifold->isEmpty()) {
        out << ",\"rendered\":null";
        return;
      }
      geom = manifold;
    }
#endif
    if (const auto poly = std::dynamic_pointer_cast<const Polygon2d>(geom)) {
      std::string points = "[", paths = "[";
      size_t base = 0;
      for (const auto& outline : poly->outlines()) {
        if (paths.size() > 1) paths += ",";
        paths += "[";
        for (size_t k = 0; k < outline.vertices.size(); ++k) {
          if (base + k) points += ",";
          points += vec({outline.vertices[k][0], outline.vertices[k][1]});
          if (k) paths += ",";
          paths += std::to_string(base + k);
        }
        paths += "]";
        base += outline.vertices.size();
      }
      out << ",\"rendered\":{\"dim\":2,\"points\":" << points << "],\"paths\":" << paths << "]}";
      return;
    }
    const auto ps = PolySetUtils::getGeometryAsPolySet(geom);
    if (!ps) {
      out << ",\"rendered\":null";
      return;
    }
    out << ",\"rendered\":{\"dim\":3,\"points\":[";
    for (size_t k = 0; k < ps->vertices.size(); ++k) {
      if (k) out << ",";
      out << vec({ps->vertices[k][0], ps->vertices[k][1], ps->vertices[k][2]});
    }
    out << "],\"faces\":[";
    for (size_t k = 0; k < ps->indices.size(); ++k) {
      if (k) out << ",";
      out << "[";
      for (size_t i = 0; i < ps->indices[k].size(); ++i) out << (i ? "," : "") << ps->indices[k][i];
      out << "]";
    }
    out << "]}";
#else
    LOG(message_group::Warning, node.modinst->location(), "", "This OpenSCAD build has no geometry backend: %1$s() is not rendered", node.name());
    out << ",\"rendered\":null";
#endif
  }

  /** `$fn`, `$fa`, `$fs` as the .csg prints them — and `$fe` between them when its experimental feature is on. */
  void segments(const CurveDiscretizer& d)
  {
    arg("$fn", num(d.fn));
    if (Feature::ExperimentalDiscretizationByError.is_enabled()) arg("$fe", num(d.fe));
    arg("$fa", num(d.fa));
    arg("$fs", num(d.fs));
  }

  /** The .csg's arguments for `node` (each node's toString()), as JSON values. */
  void collectArgs(const AbstractNode& node)
  {
    if (const auto *n = dynamic_cast<const CubeNode *>(&node)) {
      arg("size", vec({n->x, n->y, n->z}));
      arg("center", boolean(n->center));
    } else if (const auto *n = dynamic_cast<const SphereNode *>(&node)) {
      segments(n->discretizer);
      arg("r", num(n->r));
      arg("style", quote(n->style));
    } else if (const auto *n = dynamic_cast<const CylinderNode *>(&node)) {
      segments(n->discretizer);
      arg("h", num(n->h));
      arg("r1", num(n->r1));
      arg("r2", num(n->r2));
      arg("center", boolean(n->center));
    } else if (const auto *n = dynamic_cast<const SquareNode *>(&node)) {
      arg("size", vec({n->x, n->y}));
      arg("center", boolean(n->center));
    } else if (const auto *n = dynamic_cast<const CircleNode *>(&node)) {
      segments(n->discretizer);
      arg("r", num(n->r));
    } else if (const auto *n = dynamic_cast<const PolygonNode *>(&node)) {
      std::string points = "[";
      for (size_t i = 0; i < n->points.size(); ++i) {
        if (i) points += ",";
        points += vec({n->points[i][0], n->points[i][1]});
      }
      arg("points", points + "]");
      if (n->paths.empty()) {
        arg("paths", "null");
      } else {
        std::string paths = "[";
        for (size_t i = 0; i < n->paths.size(); ++i) {
          if (i) paths += ",";
          paths += "[";
          for (size_t k = 0; k < n->paths[i].size(); ++k) {
            if (k) paths += ",";
            paths += std::to_string(n->paths[i][k]);
          }
          paths += "]";
        }
        arg("paths", paths + "]");
      }
      arg("convexity", std::to_string(n->convexity));
    } else if (const auto *n = dynamic_cast<const PolyhedronNode *>(&node)) {
      std::string points = "[";
      for (size_t i = 0; i < n->points.size(); ++i) {
        if (i) points += ",";
        points += vec({n->points[i][0], n->points[i][1], n->points[i][2]});
      }
      arg("points", points + "]");
      std::string faces = "[";
      for (size_t i = 0; i < n->faces.size(); ++i) {
        if (i) faces += ",";
        faces += "[";
        for (size_t k = 0; k < n->faces[i].size(); ++k) {
          if (k) faces += ",";
          faces += std::to_string(n->faces[i][k]);
        }
        faces += "]";
      }
      arg("faces", faces + "]");
      arg("convexity", std::to_string(n->convexity));
    } else if (const auto *n = dynamic_cast<const TransformNode *>(&node)) {
      std::string m = "[";
      for (int j = 0; j < 4; ++j) {
        if (j) m += ",";
        m += vec({n->matrix(j, 0), n->matrix(j, 1), n->matrix(j, 2), n->matrix(j, 3)});
      }
      arg("m", m + "]");
    } else if (const auto *n = dynamic_cast<const ColorNode *>(&node)) {
      arg("c", "[" + numf(n->color.r()) + "," + numf(n->color.g()) + "," + numf(n->color.b()) + "," + numf(n->color.a()) + "]");
    } else if (const auto *n = dynamic_cast<const RenderNode *>(&node)) {
      arg("convexity", std::to_string(n->convexity));
    } else if (const auto *n = dynamic_cast<const CgalAdvNode *>(&node)) {
      if (n->type == CgalAdvType::MINKOWSKI) {
        arg("convexity", std::to_string(n->convexity));
      } else if (n->type == CgalAdvType::RESIZE) {
        arg("newsize", vec({n->newsize[0], n->newsize[1], n->newsize[2]}));
        arg("auto", "[" + boolean(n->autosize[0]) + "," + boolean(n->autosize[1]) + "," + boolean(n->autosize[2]) + "]");
        arg("convexity", std::to_string(n->convexity));
      }
    } else if (const auto *n = dynamic_cast<const LinearExtrudeNode *>(&node)) {
      const double height = n->height.norm();
      arg("height", num(height));
      if (height > 0) {
        const Vector3d v = n->height / height;
        if (v[2] < 1) arg("v", vec({v[0], v[1], v[2]}));
      }
      if (n->center) arg("center", "true");
      if (n->has_twist) arg("twist", num(n->twist));
      if (n->has_slices) arg("slices", std::to_string(n->slices));
      if (n->has_segments) arg("segments", std::to_string(n->segments));
      if (n->scale_x != n->scale_y) arg("scale", vec({n->scale_x, n->scale_y}));
      else if (n->scale_x != 1.0) arg("scale", num(n->scale_x));
      if (!(n->has_slices && n->has_segments)) segments(n->discretizer);
      if (n->convexity > 1) arg("convexity", std::to_string(n->convexity));
    } else if (const auto *n = dynamic_cast<const RotateExtrudeNode *>(&node)) {
      arg("angle", num(n->angle));
      arg("start", num(n->start));
      arg("convexity", std::to_string(n->convexity));
      segments(n->discretizer);
    } else if (const auto *n = dynamic_cast<const OffsetNode *>(&node)) {
      if (n->join_type == Clipper2Lib::JoinType::Round) {
        arg("r", num(n->delta));
      } else {
        arg("delta", num(n->delta));
        arg("chamfer", boolean(n->chamfer));
      }
      segments(n->discretizer);
    } else if (const auto *n = dynamic_cast<const ProjectionNode *>(&node)) {
      arg("cut", boolean(n->cut_mode));
      arg("convexity", std::to_string(n->convexity));
    } else if (const auto *n = dynamic_cast<const TextNode *>(&node)) {
      const auto& p = n->params;
      arg("text", quote(p.text));
      arg("size", num(p.size));
      arg("spacing", num(p.spacing));
      arg("font", quote(p.font));
      arg("direction", quote(p.direction));
      arg("language", quote(p.language));
      if (!p.script.empty()) arg("script", quote(p.script));
      arg("halign", quote(p.halign));
      arg("valign", quote(p.valign));
      if (p.discretizer) segments(*p.discretizer);
      // the glyphs themselves, exact (FreetypeRenderer::outlines); absent when there is no font to shape with
      ContourSink sink;
      if (FreetypeRenderer().outlines(n->params, sink)) arg("contours", sink.finish());
    } else if (const auto *n = dynamic_cast<const ImportNode *>(&node)) {
      arg("file", quote(static_cast<const std::string&>(n->filename)));
      if (n->id) arg("id", quote(n->id.get()));
      if (n->layer) arg("layer", quote(n->layer.get()));
      arg("origin", vec({n->origin_x, n->origin_y}));
      if (n->type == ImportType::SVG) arg("dpi", num(n->dpi));
      arg("scale", num(n->scale));
      arg("center", boolean(n->center));
      arg("convexity", std::to_string(n->convexity));
      segments(n->discretizer);
    } else if (const auto *n = dynamic_cast<const SurfaceNode *>(&node)) {
      arg("file", quote(static_cast<const std::string&>(n->filename)));
      arg("center", boolean(n->center));
      arg("invert", boolean(n->invert));
      arg("convexity", std::to_string(n->convexity));
    } else if (node.name() == "roof") {
      // no dynamic_cast: RoofNode.cc is only compiled with EXPERIMENTAL and CGAL, so its typeinfo may not exist
      const auto *n = static_cast<const RoofNode *>(&node);
      arg("method", quote(n->method));
      segments(n->discretizer);
      arg("convexity", std::to_string(n->convexity));
    }
    // group, union, difference, intersection, hull, fill: no arguments
  }
};

namespace {

void writeLog(std::ostream& out, FgjsonWriter& writer)
{
  out << "\"log\":[";
  bool first = true;
  for (const auto& entry : logged) {
    const auto& m = entry.message;
    if (!first) out << ",";
    first = false;
    out << "{\"group\":" << quote(m.group == message_group::NONE ? "" : getGroupName(m.group)) << ",\"text\":" << quote(m.msg);
    const auto where = writer.at(!m.loc.isNone() ? m.loc : entry.origin);
    if (!where.empty()) out << ",\"at\":" << where;
    out << "}";
  }
  if (dropped) {
    if (!first) out << ",";
    out << "{\"group\":\"WARNING\",\"text\":" << quote(std::to_string(dropped) + " more messages were dropped") << "}";
  }
  out << "]";
}

void writeFiles(std::ostream& out, const FgjsonWriter& writer)
{
  out << "\"files\":[";
  for (size_t i = 0; i < writer.files.size(); ++i) {
    if (i) out << ",";
    out << quote(writer.files[i]);
  }
  out << "]";
}

/** Little-endian binary, appended in place: the preview sidecar is a few typed arrays, not JSON. */
struct Bytes {
  std::string buf;
  void u8(uint8_t v) { buf.push_back(static_cast<char>(v)); }
  void u16(uint16_t v) { for (int i = 0; i < 2; ++i) u8(static_cast<uint8_t>(v >> (8 * i))); }
  void u32(uint32_t v) { for (int i = 0; i < 4; ++i) u8(static_cast<uint8_t>(v >> (8 * i))); }
  void f32(float v) { uint32_t bits; std::memcpy(&bits, &v, 4); u32(bits); }
};

/** No colour on a face: the consumer draws the colour scheme's face colour. */
constexpr uint32_t NO_COLOR = 0xFFFFFFFFu;

/**
 * One mesh of the sidecar: `kind` 0 = the model, 1 = a `%` subtree, 2 = a `#` subtree; `dim` 2 or 3 (a 2D model is
 * its tessellation at z = 0, which the consumer draws double-sided). Faces are triangles; a PolySet with other
 * polygons is tessellated first. Returns the triangle count.
 */
uint32_t appendMesh(Bytes& bytes, uint8_t kind, uint8_t dim, const PolySet& input, const Transform3d& world)
{
  std::unique_ptr<PolySet> owned;
  const PolySet *mesh = &input;
  if (!input.isTriangular()) {
    owned = PolySetUtils::tessellate_faces(input);
    mesh = owned.get();
  }
  const bool identity = world.matrix().isIdentity(1e-12);
  bytes.u8(kind);
  bytes.u8(dim);
  bytes.u16(0);
  bytes.u32(static_cast<uint32_t>(mesh->vertices.size()));
  for (const auto& v : mesh->vertices) {
    const Vector3d p = identity ? v : Vector3d(world * v);
    bytes.f32(static_cast<float>(p[0]));
    bytes.f32(static_cast<float>(p[1]));
    bytes.f32(static_cast<float>(p[2]));
  }
  // a mirroring transform turns the faces inside out: flip them back, as PolySet::transform does
  const bool mirrored = !identity && world.matrix().determinant() < 0;
  uint32_t triangles = 0;
  for (const auto& face : mesh->indices) {
    if (face.size() == 3) ++triangles;
  }
  bytes.u32(triangles);
  for (const auto& face : mesh->indices) {
    if (face.size() != 3) continue;
    bytes.u32(static_cast<uint32_t>(face[0]));
    bytes.u32(static_cast<uint32_t>(mirrored ? face[2] : face[1]));
    bytes.u32(static_cast<uint32_t>(mirrored ? face[1] : face[2]));
  }
  const bool colored = !mesh->colors.empty() && mesh->color_indices.size() == mesh->indices.size();
  bytes.u32(colored ? static_cast<uint32_t>(mesh->colors.size()) : 0u);
  if (colored) {
    for (const auto& c : mesh->colors) {
      bytes.f32(c.r());
      bytes.f32(c.g());
      bytes.f32(c.b());
      bytes.f32(c.a() < 0 ? 1.0f : c.a());
    }
  }
  for (size_t k = 0; k < mesh->indices.size(); ++k) {
    if (mesh->indices[k].size() != 3) continue;
    const int32_t index = colored ? mesh->color_indices[k] : -1;
    bytes.u32(index < 0 ? NO_COLOR : static_cast<uint32_t>(index));
  }
  return triangles;
}

/** `geom` (a render's result, maybe a list) as meshes of `kind`, each in `world`; returns the triangles written. */
uint32_t appendGeometry(Bytes& bytes, uint32_t& meshes, uint8_t kind, const std::shared_ptr<const Geometry>& geom, const Transform3d& world)
{
  if (!geom || geom->isEmpty()) return 0;
  if (const auto list = std::dynamic_pointer_cast<const GeometryList>(geom)) {
    uint32_t triangles = 0;
    for (const auto& item : list->flatten()) triangles += appendGeometry(bytes, meshes, kind, item.second, world);
    return triangles;
  }
  if (const auto poly = std::dynamic_pointer_cast<const Polygon2d>(geom)) {
    const auto ps = poly->tessellate();
    if (!ps || ps->isEmpty()) return 0;
    ++meshes;
    return appendMesh(bytes, kind, 2, *ps, world);
  }
  const auto ps = PolySetUtils::getGeometryAsPolySet(geom);
  if (!ps || ps->isEmpty()) return 0;
  ++meshes;
  return appendMesh(bytes, kind, 3, *ps, world);
}

/**
 * The preview sidecar (`-O fgjson/preview=true`): `FGPV`, u32 version 1, u32 mesh count, then per mesh
 * u8 kind, u8 dim, u16 0, u32 nv, f32 xyz × nv, u32 nt, u32 abc × nt, u32 nc, f32 rgba × nc, u32 colour index × nt
 * (0xFFFFFFFF = none). The root is rendered as OpenSCAD renders it (the Manifold backend keeps the colours); the `%`
 * and `#` subtrees each on their own, moved into world coordinates by the transforms above them.
 */
void writePreview(std::ostream& out, const Tree& tree, const AbstractNode& root, const std::vector<FgjsonWriter::Extra>& extras, const std::string& file)
{
#if defined(ENABLE_CGAL) || defined(ENABLE_MANIFOLD)
  Bytes bytes;
  uint32_t meshes = 0;
  uint32_t triangles = 0;
  bytes.buf += "FGPV";
  bytes.u32(1);
  bytes.u32(0); // the mesh count, patched below
  {
    // What OpenSCAD says while rendering is what its own render says, which carries on: a warning, not an error.
    const auto from = logged.size();
    GeometryEvaluator evaluator(tree);
    triangles += appendGeometry(bytes, meshes, 0, evaluator.evaluateGeometry(root, true), Transform3d::Identity());
    for (const auto& extra : extras) {
      const uint8_t kind = extra.background ? 1 : 2;
      // a list node evaluated on its own is pruned for its modifier: its children, one by one, say the same
      if (dynamic_cast<const ListNode *>(extra.node) || dynamic_cast<const RootNode *>(extra.node)) {
        for (const auto& child : extra.node->getChildren()) {
          triangles += appendGeometry(bytes, meshes, kind, evaluator.evaluateGeometry(*child, true), extra.world);
        }
      } else {
        triangles += appendGeometry(bytes, meshes, kind, evaluator.evaluateGeometry(*extra.node, true), extra.world);
      }
    }
    for (auto k = from; k < logged.size(); ++k) {
      if (logged[k].message.group == message_group::Error) logged[k].message.group = message_group::Warning;
    }
  }
  for (int i = 0; i < 4; ++i) bytes.buf[8 + i] = static_cast<char>(meshes >> (8 * i));
  std::ofstream sidecar(file, std::ios::binary);
  sidecar.write(bytes.buf.data(), static_cast<std::streamsize>(bytes.buf.size()));
  if (!sidecar) {
    LOG(message_group::Warning, "The preview could not be written to %1$s", file);
    out << "\"preview\":null,";
    return;
  }
  out << "\"preview\":{\"meshes\":" << meshes << ",\"triangles\":" << triangles << "},";
#else
  (void)tree; (void)root; (void)extras; (void)file;
  LOG(message_group::Warning, "This OpenSCAD build has no geometry backend: no preview");
  out << "\"preview\":null,";
#endif
}

}  // namespace

void fgjson_collect_messages()
{
  logged.clear();
  dropped = 0;
  message_tap = tap;
}

void export_fgjson(const Tree& tree, const AbstractNode& root, SourceFile *root_file, const fs::path& path,
                   const std::unordered_map<std::string, std::string>& options, bool aborted, std::ostream& out)
{
  FullPrecisionScope full;
  const auto flag = [&](const char *name) {
    const auto found = options.find(name);
    return found != options.end() && (found->second == "true" || found->second == "1");
  };
  const bool preview = flag("preview");
  FgjsonWriter writer(out, &tree, flag("mesh"), preview);
  out << "{\"format\":\"forgent3d-openscad-tree\",\"version\":1,\"tree\":[";
  bool first = true;
  writer.list(root, false, false, first);
  out << "],";
  if (aborted) out << "\"aborted\":true,";
  // the render of what came before an abort is not the model: no preview of it either
  const auto output = options.find("output");
  if (preview && !aborted) writePreview(out, tree, root, writer.extras, (output != options.end() ? output->second : path.generic_string()) + ".preview");
  else if (preview) out << "\"preview\":null,";

  std::ostringstream params;
  export_param(root_file, path, params);
  out << "\"params\":" << (params.str().empty() ? "null" : params.str()) << ",";

  const auto csg = options.find("csg");
  if (csg != options.end() && (csg->second == "true" || csg->second == "1")) {
    out << "\"csg\":" << quote(tree.getString(root, "\t")) << ",";
  }

  writeLog(out, writer);
  out << ",";
  writeFiles(out, writer);
  out << "}\n";
  message_tap = nullptr;
}

void export_fgjson_failed(std::ostream& out)
{
  FgjsonWriter writer(out);
  out << "{\"format\":\"forgent3d-openscad-tree\",\"version\":1,\"tree\":null,\"params\":null,";
  writeLog(out, writer);
  out << ",";
  writeFiles(out, writer);
  out << "}\n";
  message_tap = nullptr;
}
