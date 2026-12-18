// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "expr.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "codon/parser/ast.h"
#include "codon/parser/cache.h"
#include "codon/parser/match.h"
#include "codon/parser/peg/peg.h"
#include "codon/parser/visitors/visitor.h"

#define FASTFLOAT_ALLOWS_LEADING_PLUS
#define FASTFLOAT_SKIP_WHITE_SPACE
#include "fast_float/fast_float.h"

#define ACCEPT_IMPL(T, X)                                                              \
  ASTNode *T::clone(bool c) const { return cache->N<T>(*this, c); }                    \
  void T::accept(X &visitor) { visitor.visit(this); }                                  \
  const char T::NodeId = 0;

using namespace codon::error;
using namespace codon::matcher;

namespace codon::ast {

std::string pyQuote(const std::string &s) {
  std::string r = "'";
  for (char c : s) {
    if (c == '\\' || c == '\'')
      r += '\\';
    if (c == '\n')
      r += "\\n";
    else if (c == '\r')
      r += "\\r";
    else if (c == '\t')
      r += "\\t";
    else
      r += c;
  }
  return r + "'";
}

std::string pyList(const std::vector<std::string> &v, int indent, int level) {
  std::string r = "[";
  for (size_t n = 0; n < v.size(); ++n)
    r += (n ? ", " : "") + v[n];
  if (indent <= 0 || v.size() < 3)
    return r + "]";
  auto pad = std::string(level + indent, ' ');
  auto close = std::string(level, ' ');
  r = "[\n" + pad;
  for (size_t n = 0; n < v.size(); ++n)
    r += (n ? ",\n" + pad : "") + v[n];
  return r + "\n" + close + "]";
}

std::string pyArguments(const std::vector<Param> &params, bool attributes, int indent,
                        int level) {
  std::string vararg, kwarg;
  std::vector<std::string> pos, args, kwonly, kwdef, def, typ, typdef;
  std::string r = "Arguments(";
  for (auto &p : params) {
    if (startswith(p.name, "**")) {
      kwarg = pyNode("Arg",
                     {"arg=" + pyQuote(p.name.substr(2)),
                      "annotation=" + (p.type ? p.type->toPythonString(
                                                    attributes, indent, indent + level)
                                              : "None")},
                     nullptr, attributes, indent, level + indent);
    } else if (startswith(p.name, "*")) {
      vararg = pyNode("Arg",
                      {"arg=" + pyQuote(p.name.substr(1)),
                       "annotation=" + (p.type ? p.type->toPythonString(
                                                     attributes, indent, indent + level)
                                               : "None")},
                      nullptr, attributes, indent, level + indent);
    } else if (p.status != Param::Value) {
      typ.push_back(pyNode(
          "Arg",
          {"arg=" + pyQuote(p.name),
           "annotation=" +
               (p.type ? p.type->toPythonString(attributes, indent, indent + level)
                       : "None")},
          nullptr, attributes, indent, level + indent));
      if (p.defaultValue) {
        typdef.push_back(
            p.defaultValue->toPythonString(attributes, indent, indent + level));
      }
    } else {
      auto &values = p.kind == Param::PositionalOnly ? pos
                     : p.kind == Param::KeywordOnly  ? kwonly
                                                     : args;
      values.push_back(pyNode(
          "Arg",
          {"arg=" + pyQuote(p.name),
           "annotation=" +
               (p.type ? p.type->toPythonString(attributes, indent, indent + level)
                       : "None")},
          nullptr, attributes, indent, level + indent));
      if (p.kind == Param::KeywordOnly) {
        kwdef.push_back(p.defaultValue ? p.defaultValue->toPythonString(
                                             attributes, indent, indent + level)
                                       : "None");
      } else if (p.defaultValue) {
        def.push_back(
            p.defaultValue->toPythonString(attributes, indent, indent + level));
      }
    }
  }
  return pyNode("Arguments",
                {"posonlyargs=" + pyList(pos, indent, indent + level),
                 "args=" + pyList(args, indent, indent + level), "vararg=" + vararg,
                 "kwonlyargs=" + pyList(kwonly, indent, indent + level),
                 "kw_defaults=" + pyList(kwdef, indent, indent + level),
                 "kwarg=" + kwarg, "defaults=" + pyList(def, indent, indent + level),
                 "types=" + pyList(typ, indent, indent + level),
                 "type_defaults=" + pyList(typdef, indent, indent + level)},
                nullptr, attributes, indent, indent + level);
}

std::string pyOperator(const std::string &op) { return pyQuote(op); }

std::string attrName(int key) {
  switch (key) {
#define A(x)                                                                           \
  case Attr::x:                                                                        \
    return #x;
    A(Module);
    A(ParentClass);
    A(Bindings);
    A(LLVM);
    A(Python);
    A(Atomic);
    A(Property);
    A(StaticMethod);
    A(Attribute);
    A(C);
    A(Internal);
    A(HiddenFromUser);
    A(ForceRealize);
    A(AllowPassThrough);
    A(ParentCallExpr);
    A(TupleCall);
    A(Validated);
    A(AutoGenerated);
    A(CVarArg);
    A(Method);
    A(Capture);
    A(HasSelf);
    A(IsGenerator);
    A(Extend);
    A(Tuple);
    A(Dataclass);
    A(ClassDeduce);
    A(ClassNoTuple);
    A(Test);
    A(Overload);
    A(Export);
    A(Inline);
    A(NoArgReorder);
    A(FunctionAttributes);
    A(NoExtend);
    A(ClassMagic);
    // A(ExprSequenceItem);
    // A(ExprStarSequenceItem);
    // A(ExprList);
    // A(ExprSet);
    // A(ExprDict);
    // A(ExprPartial);
    A(ExprDominated);
    // A(ExprStarArgument);
    // A(ExprKwStarArgument);
    // A(ExprOrderedCall);
    A(ExprCapture);
    A(ExprExternVar);
    A(ExprNoUndefCheck);
    A(ExprDominatedUsed);
    // A(ExprTime);
    A(ExprDoNotRealize);
    A(ExprNoSpecial);
    A(TryPyVar);
    A(LocalRenames);
#undef A
  default:
    return ""; // std::to_string(key);
  }
}

std::string pyAttrs(const ASTNode *n) {
  std::vector<std::string> a;
  for (auto it = n->attributes_begin(); it != n->attributes_end(); ++it) {
    auto *v = n->getAttribute(*it);
    auto name = attrName(*it);
    if (!name.empty()) {
      std::ostringstream oss;
      if (!v) {
        a.push_back(name);
      } else {
        oss << *v;
        if (oss.str().empty())
          a.push_back(name);
        else {
          std::ostringstream os;
          os << "(" << name << ", " << oss.str() << ")";
          a.push_back(os.str());
        }
      }
    }
  }
  std::sort(a.begin(), a.end());
  return a.empty() ? "" : ", attributes=" + pyList(a, -1, 0);
}

std::string pyNode(const std::string &name, const std::vector<std::string> &fields,
                   const ASTNode *n, bool attrs, int indent, int level) {
  std::string r = name + "(";
  size_t j = 0;
  for (size_t f = 0; f < fields.size(); ++f) {
    if (!endswith(fields[f], "=") && !endswith(fields[f], "=''") &&
        !endswith(fields[f], "=None") && !endswith(fields[f], "=[]") &&
        !endswith(fields[f], "=()"))
      r += (j++ ? ", " : "") + fields[f];
  }
  if (n && attrs) {
    auto a = pyAttrs(n);
    if (!a.empty())
      r += (!j ? "" : ",") + pyAttrs(n).substr(1);
  }
  if (indent <= 0 || j < 3)
    return r + ")";
  auto pad = std::string(level + indent, ' ');
  auto close = std::string(level, ' ');
  r = name + "(\n" + pad;
  size_t k = 0;
  for (size_t f = 0; f < fields.size(); ++f) {
    if (!endswith(fields[f], "=") && !endswith(fields[f], "=''") &&
        !endswith(fields[f], "=None") && !endswith(fields[f], "=[]") &&
        !endswith(fields[f], "=()"))
      r += (k++ ? ",\n" + pad : "") + fields[f];
  }
  if (n && attrs) {
    auto attr = pyAttrs(n);
    if (!attr.empty())
      r += (k++ ? ",\n" + pad : "") + attr.substr(2);
  }
  return r + "\n" + close + ")";
}

std::string pyExpr(const Expr *e, bool attrs, int indent, int level) {
  return e ? e->toPythonString(attrs, indent, level) : "None";
}

Expr::Expr()
    : AcceptorExtend(), type(nullptr), done(false), origExpr(nullptr),
      expectedType(nullptr) {}
Expr::Expr(const Expr &expr, bool clean) : Expr(expr) {
  if (clean) {
    type = nullptr;
    done = false;
    expectedType = nullptr;
  }
}
types::ClassType *Expr::getClassType() const {
  return type ? type->getClass() : nullptr;
}
std::string Expr::wrapType(const std::string &sexpr) const {
  auto is = sexpr;
  if (done)
    is.insert(findStar(is), "*");
  return "(" + is +
         (type && !done ? fmt::format(" #:type \"{}\"", type->debugString(2)) : "") +
         ")";
}

Param::Param(std::string name, Expr *type, Expr *defaultValue, int status, Kind kind)
    : name(std::move(name)), type(type), defaultValue(defaultValue), kind(kind) {
  if (status == 0 &&
      (match(getType(), MOr(M<IdExpr>(StdlibTypes::Type), M<IdExpr>("type"),
                            M<IdExpr>(StdlibTypes::TypeTrait), M<IdExpr>("TypeTrait"),
                            M<IndexExpr>(M<IdExpr>(StdlibTypes::TypeTrait), M_),
                            M<IndexExpr>(M<IdExpr>("TypeTrait"), M_))) ||
       getStaticGeneric(getType()))) {
    this->status = Generic;
  } else {
    this->status = (status == 0 ? Value : (status == 1 ? Generic : HiddenGeneric));
  }
}
Param::Param(const SrcInfo &info, std::string name, Expr *type, Expr *defaultValue,
             int status, Kind kind)
    : Param(std::move(name), type, defaultValue, status, kind) {
  setSrcInfo(info);
}
std::string Param::toString(int indent) const {
  return fmt::format("({}{}{}{})", name,
                     type ? " #:type " + type->toString(indent) : "",
                     defaultValue ? " #:default " + defaultValue->toString(indent) : "",
                     !isValue() ? " #:generic" : "");
}
Param Param::clone(bool clean) const {
  return Param(name, ast::clone(type, clean), ast::clone(defaultValue, clean), status,
               kind);
}
std::pair<int, std::string> Param::getNameWithStars() const {
  int stars = 0;
  for (; stars < name.size() && name[stars] == '*'; stars++)
    ;
  auto n = name.substr(stars);
  return {stars, n};
}

NoneExpr::NoneExpr() : AcceptorExtend() {}
NoneExpr::NoneExpr(const NoneExpr &expr, bool clean) : AcceptorExtend(expr, clean) {}
std::string NoneExpr::toString(int) const { return wrapType("none"); }
std::string NoneExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode("NoneValue", {}, this, a, indent, level);
}

BoolExpr::BoolExpr(bool value) : AcceptorExtend(), value(value) {}
BoolExpr::BoolExpr(const BoolExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), value(expr.value) {}
bool BoolExpr::getValue() const { return value; }
std::string BoolExpr::toString(int) const {
  return wrapType(fmt::format("bool {}", static_cast<int>(value)));
}
std::string BoolExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode("Bool", {"value=" + std::string(value ? "True" : "False")}, this, a,
                indent, level);
}

IntExpr::IntExpr(int64_t intValue)
    : AcceptorExtend(), value(std::to_string(intValue)), intValue(intValue) {}
IntExpr::IntExpr(const std::string &value, std::string suffix)
    : AcceptorExtend(), value(), suffix(std::move(suffix)) {
  for (auto c : value)
    if (c != '_')
      this->value += c;
  try {
    if (startswith(this->value, "0b") || startswith(this->value, "0B"))
      intValue = std::stoull(this->value.substr(2), nullptr, 2);
    else if (startswith(this->value, "0o") || startswith(this->value, "0O"))
      intValue = std::stoull(this->value.substr(2), nullptr, 8);
    else if (startswith(this->value, "0x") || startswith(this->value, "0X"))
      intValue = std::stoull(this->value.substr(2), nullptr, 16);
    else
      intValue = std::stoull(this->value, nullptr, 0);
  } catch (std::out_of_range &) {
  }
}
IntExpr::IntExpr(const IntExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), value(expr.value), suffix(expr.suffix),
      intValue(expr.intValue) {}
std::pair<std::string, std::string> IntExpr::getRawData() const {
  return {value, suffix};
}
bool IntExpr::hasStoredValue() const { return intValue.has_value(); }
int64_t IntExpr::getValue() const {
  seqassertn(hasStoredValue(), "value not set");
  return intValue.value();
}
std::string IntExpr::toString(int) const {
  return wrapType(
      fmt::format("int {}{}", value,
                  suffix.empty() ? "" : fmt::format(" #:suffix \"{}\"", suffix)));
}
std::string IntExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode("Num", {"value=" + value, "suffix=" + suffix}, this, a, indent, level);
}

FloatExpr::FloatExpr(double floatValue)
    : AcceptorExtend(), value(fmt::format("{:g}", floatValue)), floatValue(floatValue) {
}
FloatExpr::FloatExpr(const std::string &value, std::string suffix)
    : AcceptorExtend(), value(), suffix(std::move(suffix)) {
  this->value.reserve(value.size());
  std::ranges::copy_if(value.begin(), value.end(), std::back_inserter(this->value),
                       [](char c) { return c != '_'; });

  double result;
  auto r = fast_float::from_chars(this->value.data(),
                                  this->value.data() + this->value.size(), result);
  if (r.ec == std::errc() || r.ec == std::errc::result_out_of_range)
    floatValue = result;
}
FloatExpr::FloatExpr(const FloatExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), value(expr.value), suffix(expr.suffix),
      floatValue(expr.floatValue) {}
std::pair<std::string, std::string> FloatExpr::getRawData() const {
  return {value, suffix};
}
bool FloatExpr::hasStoredValue() const { return floatValue.has_value(); }
double FloatExpr::getValue() const {
  seqassertn(hasStoredValue(), "value not set");
  return floatValue.value();
}
std::string FloatExpr::toString(int) const {
  return wrapType(
      fmt::format("float {}{}", value,
                  suffix.empty() ? "" : fmt::format(" #:suffix \"{}\"", suffix)));
}
std::string FloatExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode("Num", {"value=" + value, "suffix=" + suffix}, this, a, indent, level);
}

StringExpr::StringExpr(std::vector<StringExpr::String> strings)
    : AcceptorExtend(), strings(std::move(strings)) {}
StringExpr::StringExpr(std::string value, std::string prefix)
    : StringExpr(std::vector<StringExpr::String>{
          StringExpr::String{std::move(value), std::move(prefix)}}) {}
StringExpr::StringExpr(const StringExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), strings(expr.strings) {
  for (auto &s : strings)
    s.expr = ast::clone(s.expr, clean);
}
std::string StringExpr::toString(int) const {
  std::vector<std::string> s;
  for (auto &vp : strings)
    s.push_back(fmt::format(
        "\"{}\"{}", escape(vp.value),
        vp.prefix.empty() ? "" : fmt::format(" #:prefix \"{}\"", vp.prefix)));
  return wrapType(fmt::format("string ({})", join(s)));
}
std::string StringExpr::toPythonString(bool a, int indent, int level) const {
  std::vector<std::string> vals;
  for (auto &s : strings) {
    auto st =
        pyNode("Str", {"value=" + pyQuote(s.value), "prefix=" + pyQuote(s.prefix)},
               this, a, indent, level);
    if (s.format.conversion.empty() && s.format.spec.empty()) {
      vals.push_back(st);
    } else {
      vals.push_back(
          pyNode("FormattedValue",
                 {"value=" + st, "conversion=" + pyQuote(s.format.conversion),
                  "format_spec=" + pyQuote(s.format.spec)},
                 this, a, indent, level));
    }
  }
  if (strings.size() == 1) {
    return vals[0];
  } else {
    return pyNode("JoinedStr", {"values=" + pyList(vals, indent, level + indent)}, this,
                  a, indent, level);
  }
}
std::string StringExpr::getValue() const {
  seqassert(isSimple(), "invalid StringExpr");
  return strings[0].value;
}
bool StringExpr::isSimple() const {
  return strings.size() == 1 && (strings[0].prefix.empty() || strings[0].prefix == "b");
}

IdExpr::IdExpr(std::string value) : AcceptorExtend(), value(std::move(value)) {}
IdExpr::IdExpr(const IdExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), value(expr.value) {}
std::string IdExpr::toString(int) const {
  return !getType() ? fmt::format("'{}", value) : wrapType(fmt::format("'{}", value));
}
std::string IdExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode("Name", {"id=" + pyQuote(value)}, this, a, indent, level);
}

StarExpr::StarExpr(Expr *expr) : AcceptorExtend(), expr(expr) {}
StarExpr::StarExpr(const StarExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), expr(ast::clone(expr.expr, clean)) {}
std::string StarExpr::toString(int indent) const {
  return wrapType(fmt::format("star {}", expr->toString(indent)));
}
std::string StarExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode(
      "Starred",
      {"value=" + (expr ? expr->toPythonString(a, indent, level + indent) : "None")},
      this, a, indent, level);
}

KeywordStarExpr::KeywordStarExpr(Expr *expr) : AcceptorExtend(), expr(expr) {}
KeywordStarExpr::KeywordStarExpr(const KeywordStarExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), expr(ast::clone(expr.expr, clean)) {}
std::string KeywordStarExpr::toString(int indent) const {
  return wrapType(fmt::format("kwstar {}", expr->toString(indent)));
}
std::string KeywordStarExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode(
      "keyword",
      {"arg=None",
       "value=" + (expr ? expr->toPythonString(a, indent, level + indent) : "None")},
      this, a, indent, level);
}

TupleExpr::TupleExpr(std::vector<Expr *> items)
    : AcceptorExtend(), Items(std::move(items)) {}
TupleExpr::TupleExpr(const TupleExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), Items(ast::clone(expr.items, clean)) {}
std::string TupleExpr::toString(int) const {
  return wrapType(fmt::format("tuple {}", combine(items)));
}
std::string TupleExpr::toPythonString(bool a, int indent, int level) const {
  std::vector<std::string> v;
  for (auto x : *this)
    v.push_back(x ? x->toPythonString(a, indent, level + indent) : "None");
  return pyNode("TupleEx", {"elts=" + pyList(v, indent, level + indent)}, this, a,
                indent, level);
}

ListExpr::ListExpr(std::vector<Expr *> items)
    : AcceptorExtend(), Items(std::move(items)) {}
ListExpr::ListExpr(const ListExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), Items(ast::clone(expr.items, clean)) {}
std::string ListExpr::toString(int) const {
  return wrapType(!items.empty() ? fmt::format("list {}", combine(items)) : "list");
}
std::string ListExpr::toPythonString(bool a, int indent, int level) const {
  std::vector<std::string> v;
  for (auto x : *this)
    v.push_back(x ? x->toPythonString(a, indent, level + indent) : "None");
  return pyNode("ListEx", {"elts=" + pyList(v, indent, level + indent)}, this, a,
                indent, level);
}

SetExpr::SetExpr(std::vector<Expr *> items)
    : AcceptorExtend(), Items(std::move(items)) {}
SetExpr::SetExpr(const SetExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), Items(ast::clone(expr.items, clean)) {}
std::string SetExpr::toString(int) const {
  return wrapType(!items.empty() ? fmt::format("set {}", combine(items)) : "set");
}
std::string SetExpr::toPythonString(bool a, int indent, int level) const {
  std::vector<std::string> v;
  for (auto x : *this)
    v.push_back(x ? x->toPythonString(a, indent, level + indent) : "None");
  return pyNode("SetEx", {"elts=" + pyList(v, indent, level + indent)}, this, a, indent,
                level);
}

DictExpr::DictExpr(std::vector<Expr *> items)
    : AcceptorExtend(), Items(std::move(items)) {
  for (auto *i : *this) {
    auto t = cast<TupleExpr>(i);
    // Dictionary entries include **mapping as well as key/value pairs.
    seqassertn((t && t->size() == 2) || cast<KeywordStarExpr>(i),
               "dictionary items are invalid");
  }
}
DictExpr::DictExpr(const DictExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), Items(ast::clone(expr.items, clean)) {}
std::string DictExpr::toString(int) const {
  return wrapType(!items.empty() ? fmt::format("dict {}", combine(items)) : "set");
}
std::string DictExpr::toPythonString(bool a, int indent, int level) const {
  std::vector<std::string> k, v;
  for (auto x : *this)
    if (auto t = cast<TupleExpr>(x)) {
      k.push_back((*t)[0] ? (*t)[0]->toPythonString(a, indent, level + indent)
                          : "None");
      v.push_back((*t)[1] ? (*t)[1]->toPythonString(a, indent, level + indent)
                          : "None");
    } else if (auto star = cast<KeywordStarExpr>(x)) {
      k.push_back("None");
      v.push_back(star->getExpr()->toPythonString(a, indent, level + indent));
    }
  return pyNode("DictEx",
                {"keys=" + pyList(k, indent, level + indent),
                 "values=" + pyList(v, indent, level + indent)},
                this, a, indent, level);
}

GeneratorExpr::GeneratorExpr(Cache *cache, GeneratorExpr::GeneratorKind kind,
                             Expr *expr, std::vector<Stmt *> loops)
    : AcceptorExtend(), kind(kind), loops() {
  this->cache = cache;
  seqassert(!loops.empty() && cast<ForStmt>(loops[0]), "bad generator constructor");
  loops.push_back(cache->N<SuiteStmt>(cache->N<ExprStmt>(expr)));
  formCompleteStmt(loops);
}
GeneratorExpr::GeneratorExpr(Cache *cache, Expr *key, Expr *expr,
                             std::vector<Stmt *> loops)
    : AcceptorExtend(), kind(GeneratorExpr::DictGenerator), loops() {
  this->cache = cache;
  seqassert(!loops.empty() && cast<ForStmt>(loops[0]), "bad generator constructor");
  Expr *t = cache->N<TupleExpr>(std::vector<Expr *>{key, expr});
  loops.push_back(cache->N<SuiteStmt>(cache->N<ExprStmt>(t)));
  formCompleteStmt(loops);
}
GeneratorExpr::GeneratorExpr(const GeneratorExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), kind(expr.kind),
      loops(ast::clone(expr.loops, clean)) {}
std::string GeneratorExpr::toString(int indent) const {
  auto pad = indent >= 0 ? ("\n" + std::string(indent + 2 * INDENT_SIZE, ' ')) : " ";
  std::string prefix;
  if (kind == GeneratorKind::ListGenerator)
    prefix = "list-";
  if (kind == GeneratorKind::SetGenerator)
    prefix = "set-";
  if (kind == GeneratorKind::DictGenerator)
    prefix = "dict-";
  auto l = loops->toString(indent >= 0 ? indent + 2 * INDENT_SIZE : -1);
  return wrapType(fmt::format("{}gen {}", prefix, l));
}
std::string GeneratorExpr::toPythonString(bool a, int indent, int level) const {
  auto name = "GeneratorExp";
  if (kind == GeneratorKind::ListGenerator)
    name = "ListComp";
  if (kind == GeneratorKind::SetGenerator)
    name = "SetComp";
  if (kind == GeneratorKind::DictGenerator)
    name = "DictComp";
  std::vector<std::string> gens;
  Expr *target = nullptr, *iter = nullptr, *expr = nullptr;
  std::vector<std::string> ifs;
  for (Stmt *i = loops;;) {
    if (auto sf = cast<ForStmt>(i)) {
      if (iter) {
        gens.push_back(
            pyNode("Comprehension",
                   {"target=" + target->toPythonString(a, indent, 2 * indent + level),
                    "iter=" + iter->toPythonString(a, indent, 2 * indent + level),
                    "ifs=" + pyList(ifs, indent, 2 * indent + level)},
                   iter, a, indent, indent + level));
        ifs.clear();
      }
      target = sf->var;
      iter = sf->iter;
      i = sf->suite;
    } else if (auto si = cast<IfStmt>(i)) {
      ifs.push_back(si->cond->toPythonString(a, indent, indent + level));
      i = si->ifSuite;
    } else if (auto ss = cast<SuiteStmt>(i)) {
      i = ss->back();
    } else if (auto se = cast<ExprStmt>(i)) {
      gens.push_back(
          pyNode("Comprehension",
                 {"target=" + target->toPythonString(a, indent, 2 * indent + level),
                  "iter=" + iter->toPythonString(a, indent, 2 * indent + level),
                  "ifs=" + pyList(ifs, indent, 2 * indent + level)},
                 iter, a, indent, indent + level));
      ifs.clear();
      expr = se->getExpr();
      break;
    } else {
      break;
    }
  }
  seqassertn(expr, "bad generator");
  return pyNode(name,
                {"elt=" + expr->toPythonString(a, indent, indent + level),
                 "generators=" + pyList(gens, indent, indent + level)},
                this, a, indent, level);
}
Expr *GeneratorExpr::getFinalExpr() {
  auto s = *(getFinalStmt());
  if (cast<ExprStmt>(s))
    return cast<ExprStmt>(s)->getExpr();
  return nullptr;
}
int GeneratorExpr::loopCount() const {
  int cnt = 0;
  for (Stmt *i = loops;;) {
    if (auto sf = cast<ForStmt>(i)) {
      i = sf->getSuite();
      cnt++;
    } else if (auto si = cast<IfStmt>(i)) {
      i = si->getIf();
      cnt++;
    } else if (auto ss = cast<SuiteStmt>(i)) {
      if (ss->empty())
        break;
      i = ss->back();
    } else
      break;
  }
  return cnt;
}
void GeneratorExpr::setFinalExpr(Expr *expr) {
  *(getFinalStmt()) = cache->N<ExprStmt>(expr);
}
void GeneratorExpr::setFinalStmt(Stmt *stmt) { *(getFinalStmt()) = stmt; }
Stmt *GeneratorExpr::getFinalSuite() const { return loops; }
Stmt **GeneratorExpr::getFinalStmt() {
  for (Stmt **i = &loops;;) {
    if (auto sf = cast<ForStmt>(*i))
      i = reinterpret_cast<Stmt **>(&sf->suite);
    else if (auto si = cast<IfStmt>(*i))
      i = reinterpret_cast<Stmt **>(&si->ifSuite);
    else if (auto ss = cast<SuiteStmt>(*i)) {
      if (ss->empty())
        return i;
      i = &(ss->back());
    } else
      return i;
  }
  seqassert(false, "bad generator");
  return nullptr;
}
void GeneratorExpr::formCompleteStmt(const std::vector<Stmt *> &loops) {
  Stmt *final = nullptr;
  for (size_t i = loops.size(); i-- > 0;) {
    if (auto si = cast<IfStmt>(loops[i]))
      si->ifSuite = SuiteStmt::wrap(final);
    else if (auto sf = cast<ForStmt>(loops[i]))
      sf->suite = SuiteStmt::wrap(final);
    final = loops[i];
  }
  this->loops = loops[0];
}

IfExpr::IfExpr(Expr *cond, Expr *ifexpr, Expr *elsexpr)
    : AcceptorExtend(), cond(cond), ifexpr(ifexpr), elsexpr(elsexpr) {}
IfExpr::IfExpr(const IfExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), cond(ast::clone(expr.cond, clean)),
      ifexpr(ast::clone(expr.ifexpr, clean)), elsexpr(ast::clone(expr.elsexpr, clean)) {
}
std::string IfExpr::toString(int indent) const {
  return wrapType(fmt::format("if-expr {} {} {}", cond->toString(indent),
                              ifexpr->toString(indent), elsexpr->toString(indent)));
}
std::string IfExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode(
      "IfExp",
      {"test=" + (cond ? cond->toPythonString(a, indent, level + indent) : "None"),
       "body=" + (ifexpr ? ifexpr->toPythonString(a, indent, level + indent) : "None"),
       "orelse=" +
           (elsexpr ? elsexpr->toPythonString(a, indent, level + indent) : "None")},
      this, a, indent, level);
}

UnaryExpr::UnaryExpr(std::string op, Expr *expr)
    : AcceptorExtend(), op(std::move(op)), expr(expr) {}
UnaryExpr::UnaryExpr(const UnaryExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), op(expr.op), expr(ast::clone(expr.expr, clean)) {}
std::string UnaryExpr::toString(int indent) const {
  return wrapType(fmt::format("unary \"{}\" {}", op, expr->toString(indent)));
}
std::string UnaryExpr::toPythonString(bool a, int indent, int level) const {
  auto p = pyOperator(op);
  return pyNode(
      "UnaryOp",
      {"op=" + std::string(p),
       "operand=" + (expr ? expr->toPythonString(a, indent, level + indent) : "None")},
      this, a, indent, level);
}

BinaryExpr::BinaryExpr(Expr *lexpr, std::string op, Expr *rexpr, bool inPlace)
    : AcceptorExtend(), op(std::move(op)), lexpr(lexpr), rexpr(rexpr),
      inPlace(inPlace) {}
BinaryExpr::BinaryExpr(const BinaryExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), op(expr.op), lexpr(ast::clone(expr.lexpr, clean)),
      rexpr(ast::clone(expr.rexpr, clean)), inPlace(expr.inPlace) {}
std::string BinaryExpr::toString(int indent) const {
  return wrapType(fmt::format("binary \"{}\" {} {}{}", op, lexpr->toString(indent),
                              rexpr->toString(indent), inPlace ? " #:in-place" : ""));
}
std::string BinaryExpr::toPythonString(bool a, int indent, int level) const {
  std::vector<std::string> vals;
  if (lexpr)
    vals.push_back(lexpr->toPythonString(a, indent, level + indent));
  if (rexpr)
    vals.push_back(rexpr->toPythonString(a, indent, level + indent));
  return pyNode(
      "BinOp",
      {"op=" + pyOperator(op), "values=" + pyList(vals, indent, level + indent)}, this,
      a, indent, level);
}

ChainBinaryExpr::ChainBinaryExpr(std::vector<std::pair<std::string, Expr *>> exprs)
    : AcceptorExtend(), exprs(std::move(exprs)) {}
ChainBinaryExpr::ChainBinaryExpr(const ChainBinaryExpr &expr, bool clean)
    : AcceptorExtend(expr, clean) {
  for (auto &e : expr.exprs)
    exprs.emplace_back(e.first, ast::clone(e.second, clean));
}
std::string ChainBinaryExpr::toString(int indent) const {
  std::vector<std::string> s;
  for (auto &i : exprs)
    s.push_back(fmt::format("({} \"{}\")", i.first, i.second->toString(indent)));
  return wrapType(fmt::format("chain {}", join(s, " ")));
}
std::string ChainBinaryExpr::toPythonString(bool a, int indent, int level) const {
  std::string prev;
  for (size_t i = exprs.size() - 1; i-- > 0;) {
    std::vector<std::string> vals;
    vals.push_back(exprs[i].second->toPythonString(a, indent, level + indent));
    vals.push_back(prev.empty()
                       ? exprs[i + 1].second->toPythonString(a, indent, level + indent)
                       : prev);
    prev = pyNode("BinOp",
                  {"op=" + pyOperator(exprs[i].first),
                   "values=" + pyList(vals, indent, level + indent)},
                  this, a, indent, level);
  }
  return prev;
}

Pipe Pipe::clone(bool clean) const { return {op, ast::clone(expr, clean)}; }

PipeExpr::PipeExpr(std::vector<Pipe> items)
    : AcceptorExtend(), Items(std::move(items)) {
  for (auto &i : *this) {
    if (auto call = cast<CallExpr>(i.expr)) {
      for (auto &a : *call)
        if (auto el = cast<EllipsisExpr>(a.value))
          el->mode = EllipsisExpr::PIPE;
    }
  }
}
PipeExpr::PipeExpr(const PipeExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), Items(ast::clone(expr.items, clean)),
      inTypes(expr.inTypes) {}
std::string PipeExpr::toString(int indent) const {
  std::vector<std::string> s;
  for (auto &i : items)
    s.push_back(fmt::format("({} \"{}\")", i.expr->toString(indent), i.op));
  return wrapType(fmt::format("pipe {}", join(s, " ")));
}
std::string PipeExpr::toPythonString(bool a, int indent, int level) const {
  std::vector<std::string> vals;
  for (auto &v : items) {
    vals.push_back("(" + pyQuote(v.op) + ", " +
                   v.expr->toPythonString(a, indent, level + indent) + ")");
  }
  return pyNode("PipeOp",
                {"head=" + items[0].expr->toPythonString(a, indent, level + indent),
                 "values=" + pyList(vals, indent, level + indent)},
                this, a, indent, level);
}

IndexExpr::IndexExpr(Expr *expr, Expr *index)
    : AcceptorExtend(), expr(expr), index(index) {}
IndexExpr::IndexExpr(const IndexExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), expr(ast::clone(expr.expr, clean)),
      index(ast::clone(expr.index, clean)) {}
std::string IndexExpr::toString(int indent) const {
  return wrapType(
      fmt::format("index {} {}", expr->toString(indent), index->toString(indent)));
}
std::string IndexExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode(
      "Subscript",
      {"value=" + (expr ? expr->toPythonString(a, indent, level + indent) : "None"),
       "slice=" + (index ? index->toPythonString(a, indent, level + indent) : "None")},
      this, a, indent, level);
}

CallArg CallArg::clone(bool clean) const {
  return CallArg{name, ast::clone(value, clean)};
}
CallArg::CallArg(const SrcInfo &info, std::string name, Expr *value)
    : name(std::move(name)), value(value) {
  setSrcInfo(info);
}
CallArg::CallArg(std::string name, Expr *value) : name(std::move(name)), value(value) {
  if (value)
    setSrcInfo(value->getSrcInfo());
}
CallArg::CallArg(Expr *value) : CallArg("", value) {}

CallExpr::CallExpr(const CallExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), Items(ast::clone(expr.items, clean)),
      expr(ast::clone(expr.expr, clean)), ordered(expr.ordered), partial(expr.partial) {
}
CallExpr::CallExpr(Expr *expr, std::vector<CallArg> args)
    : AcceptorExtend(), Items(std::move(args)), expr(expr), ordered(false),
      partial(false) {}
CallExpr::CallExpr(Expr *expr, const std::vector<Expr *> &args)
    : AcceptorExtend(), Items({}), expr(expr), ordered(false), partial(false) {
  for (auto a : args)
    if (a)
      items.emplace_back("", a);
}
std::string CallExpr::toString(int indent) const {
  std::vector<std::string> s;
  auto pad = indent >= 0 ? ("\n" + std::string(indent + 2 * INDENT_SIZE, ' ')) : " ";
  for (auto &i : *this) {
    if (!i.name.empty())
      s.emplace_back(pad + fmt::format("#:name '{}", i.name));
    s.emplace_back(pad +
                   i.value->toString(indent >= 0 ? indent + 2 * INDENT_SIZE : -1));
  }
  return wrapType(fmt::format("call{} {}{}", partial ? "-partial" : "",
                              expr->toString(indent), join(s, "")));
}
std::string CallExpr::toPythonString(bool a, int indent, int level) const {
  std::vector<std::string> v, kv;
  for (const auto &x : *this) {
    if (x.name.empty()) {
      v.push_back(x.value->toPythonString(a, indent, level + indent));
    } else {
      kv.push_back(
          pyNode("keyword",
                 {"arg=" + pyQuote(x.name),
                  "value=" + x.value->toPythonString(a, indent, level + indent)},
                 this, a, indent, level));
    }
  }
  return pyNode(
      partial ? "PartialCall" : "Call",
      {"func=" + (expr ? expr->toPythonString(a, indent, level + indent) : "None"),
       "args=" + pyList(v, indent, level + indent),
       "keywords=" + pyList(kv, indent, level + indent)},
      this, a, indent, level);
}

DotExpr::DotExpr(Expr *expr, std::string member)
    : AcceptorExtend(), expr(expr), member(std::move(member)) {}
DotExpr::DotExpr(const DotExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), expr(ast::clone(expr.expr, clean)),
      member(expr.member) {}
std::string DotExpr::toString(int indent) const {
  return wrapType(fmt::format("dot {} '{}", expr->toString(indent), member));
}
std::string DotExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode(
      "Attribute",
      {"value=" + (expr ? expr->toPythonString(a, indent, level + indent) : "None"),
       "attr=" + pyQuote(member)},
      this, a, indent, level);
}

SliceExpr::SliceExpr(Expr *start, Expr *stop, Expr *step)
    : AcceptorExtend(), start(start), stop(stop), step(step) {}
SliceExpr::SliceExpr(const SliceExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), start(ast::clone(expr.start, clean)),
      stop(ast::clone(expr.stop, clean)), step(ast::clone(expr.step, clean)) {}
std::string SliceExpr::toString(int indent) const {
  return wrapType(fmt::format(
      "slice{}{}{}", start ? fmt::format(" #:start {}", start->toString(indent)) : "",
      stop ? fmt::format(" #:end {}", stop->toString(indent)) : "",
      step ? fmt::format(" #:step {}", step->toString(indent)) : ""));
}
std::string SliceExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode(
      "Slice",
      {"lower=" + (start ? start->toPythonString(a, indent, level + indent) : "None"),
       "upper=" + (stop ? stop->toPythonString(a, indent, level + indent) : "None"),
       "step=" + (step ? step->toPythonString(a, indent, level + indent) : "None")},
      this, a, indent, level);
}

EllipsisExpr::EllipsisExpr(EllipsisType mode) : AcceptorExtend(), mode(mode) {}
EllipsisExpr::EllipsisExpr(const EllipsisExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), mode(expr.mode) {}
std::string EllipsisExpr::toString(int) const {
  return wrapType(fmt::format(
      "ellipsis{}", mode == PIPE ? " #:pipe" : (mode == PARTIAL ? " #:partial" : "")));
}
std::string EllipsisExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode("Ellipsis", {}, this, a, indent, level);
}

LambdaExpr::LambdaExpr(std::vector<Param> vars, Expr *expr)
    : AcceptorExtend(), Items(FunctionStmt::parseParams(std::move(vars))), expr(expr) {}
LambdaExpr::LambdaExpr(const LambdaExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), Items(ast::clone(expr.items, clean)),
      expr(ast::clone(expr.expr, clean)) {}
std::string LambdaExpr::toString(int indent) const {
  std::vector<std::string> as;
  for (auto &a : items)
    as.push_back(a.toString(indent));
  return wrapType(fmt::format("lambda ({}) {}", join(as, " "), expr->toString(indent)));
}
std::string LambdaExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode(
      "Lambda",
      {"args=" + pyArguments(items, a, indent, level + indent),
       "body=" + (expr ? expr->toPythonString(a, indent, level + indent) : "None")},
      this, a, indent, level);
}

YieldExpr::YieldExpr() : AcceptorExtend() {}
YieldExpr::YieldExpr(const YieldExpr &expr, bool clean) : AcceptorExtend(expr, clean) {}
std::string YieldExpr::toString(int) const { return "yield-expr"; }
std::string YieldExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode("Yield", {"value=None"}, this, a, indent, level);
}

AwaitExpr::AwaitExpr(Expr *expr) : AcceptorExtend(), expr(expr), transformed(false) {}
AwaitExpr::AwaitExpr(const AwaitExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), expr(ast::clone(expr.expr, clean)),
      transformed(expr.transformed) {}
std::string AwaitExpr::toString(int indent) const {
  return wrapType(fmt::format("await {}", expr->toString(indent)));
}
std::string AwaitExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode(
      "Await",
      {"value=" + (expr ? expr->toPythonString(a, indent, level + indent) : "None")},
      this, a, indent, level);
}

AssignExpr::AssignExpr(Expr *var, Expr *expr)
    : AcceptorExtend(), var(var), expr(expr) {}
AssignExpr::AssignExpr(const AssignExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), var(ast::clone(expr.var, clean)),
      expr(ast::clone(expr.expr, clean)) {}
std::string AssignExpr::toString(int indent) const {
  return wrapType(
      fmt::format("assign-expr '{} {}", var->toString(indent), expr->toString(indent)));
}
std::string AssignExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode(
      "NamedExpr",
      {"target=" + (var ? var->toPythonString(a, indent, level + indent) : "None"),
       "value=" + (expr ? expr->toPythonString(a, indent, level + indent) : "None")},
      this, a, indent, level);
}

RangeExpr::RangeExpr(Expr *start, Expr *stop)
    : AcceptorExtend(), start(start), stop(stop) {}
RangeExpr::RangeExpr(const RangeExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), start(ast::clone(expr.start, clean)),
      stop(ast::clone(expr.stop, clean)) {}
std::string RangeExpr::toString(int indent) const {
  return wrapType(
      fmt::format("range {} {}", start->toString(indent), stop->toString(indent)));
}
std::string RangeExpr::toPythonString(bool a, int indent, int level) const {
  return pyNode(
      "Range",
      {"start=" + (start ? start->toPythonString(a, indent, level + indent) : "None"),
       "stop=" + (stop ? stop->toPythonString(a, indent, level + indent) : "None")},
      this, a, indent, level);
}

StmtExpr::StmtExpr(std::vector<Stmt *> stmts, Expr *expr)
    : AcceptorExtend(), Items(std::move(stmts)), expr(expr) {}
StmtExpr::StmtExpr(Stmt *stmt, Expr *expr) : AcceptorExtend(), Items({}), expr(expr) {
  items.push_back(stmt);
}
StmtExpr::StmtExpr(Stmt *stmt, Stmt *stmt2, Expr *expr)
    : AcceptorExtend(), Items({}), expr(expr) {
  items.push_back(stmt);
  items.push_back(stmt2);
}
StmtExpr::StmtExpr(const StmtExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), Items(ast::clone(expr.items, clean)),
      expr(ast::clone(expr.expr, clean)) {}
std::string StmtExpr::toString(int indent) const {
  auto pad = indent >= 0 ? ("\n" + std::string(indent + 2 * INDENT_SIZE, ' ')) : " ";
  std::vector<std::string> s;
  s.reserve(items.size());
  for (auto &i : items)
    s.emplace_back(pad + i->toString(indent >= 0 ? indent + 2 * INDENT_SIZE : -1));
  return wrapType(
      fmt::format("stmt-expr {} ({})", expr->toString(indent), join(s, "")));
}
std::string StmtExpr::toPythonString(bool a, int indent, int level) const {
  std::vector<std::string> vals;
  for (auto &it : items) {
    if (it)
      vals.push_back(it->toPythonString(a, indent, level + indent));
  }
  return pyNode(
      "StmtExpr",
      {"elts=" + pyList(vals, indent, level + indent),
       "value=" + (expr ? expr->toPythonString(a, indent, level + indent) : "None")},
      this, a, indent, level);
}

InstantiateExpr::InstantiateExpr(Expr *expr, std::vector<Expr *> typeParams)
    : AcceptorExtend(), Items(std::move(typeParams)), expr(expr) {}
InstantiateExpr::InstantiateExpr(Expr *expr, Expr *typeParam)
    : AcceptorExtend(), Items({typeParam}), expr(expr) {}
InstantiateExpr::InstantiateExpr(const InstantiateExpr &expr, bool clean)
    : AcceptorExtend(expr, clean), Items(ast::clone(expr.items, clean)),
      expr(ast::clone(expr.expr, clean)) {}
std::string InstantiateExpr::toString(int indent) const {
  return wrapType(
      fmt::format("instantiate {} {}", expr->toString(indent), combine(items)));
}
std::string InstantiateExpr::toPythonString(bool a, int indent, int level) const {
  std::vector<std::string> vals;
  for (auto &it : items) {
    if (it)
      vals.push_back(it->toPythonString(a, indent, level + indent));
  }
  return pyNode(
      "Subscript",
      {"value=" + (expr ? expr->toPythonString(a, indent, level + indent) : "None"),
       "slice=" + pyList(vals, indent, level + indent)},
      this, a, indent, level);
}

bool isId(Expr *e, const std::string &s) {
  auto ie = cast<IdExpr>(e);
  return ie && ie->getValue() == s;
}

types::LiteralKind getStaticGeneric(Expr *e) {
  if (auto id = cast<IdExpr>(e)) {
    if (id->getValue() == StdlibTypes::LiteralInt)
      return types::LiteralKind::Int;
    if (id->getValue() == StdlibTypes::LiteralStr)
      return types::LiteralKind::String;
    if (id->getValue() == StdlibTypes::LiteralBool)
      return types::LiteralKind::Bool;
  }
  IdExpr *ie = nullptr;
  if (match(e, M<IndexExpr>(M<IdExpr>(MOr("Static", "Literal")), MVar<IdExpr>(ie)))) {
    auto name = ie->getValue();
    if (!name.empty() && name[0] == '.')
      name.erase(0, 1);
    return types::Type::literalFromString(name);
  }
  return types::LiteralKind::Runtime;
}

const char ASTNode::NodeId = 0;
const char Expr::NodeId = 0;
ACCEPT_IMPL(NoneExpr, ASTVisitor);
ACCEPT_IMPL(BoolExpr, ASTVisitor);
ACCEPT_IMPL(IntExpr, ASTVisitor);
ACCEPT_IMPL(FloatExpr, ASTVisitor);
ACCEPT_IMPL(StringExpr, ASTVisitor);
ACCEPT_IMPL(IdExpr, ASTVisitor);
ACCEPT_IMPL(StarExpr, ASTVisitor);
ACCEPT_IMPL(KeywordStarExpr, ASTVisitor);
ACCEPT_IMPL(TupleExpr, ASTVisitor);
ACCEPT_IMPL(ListExpr, ASTVisitor);
ACCEPT_IMPL(SetExpr, ASTVisitor);
ACCEPT_IMPL(DictExpr, ASTVisitor);
ACCEPT_IMPL(GeneratorExpr, ASTVisitor);
ACCEPT_IMPL(IfExpr, ASTVisitor);
ACCEPT_IMPL(UnaryExpr, ASTVisitor);
ACCEPT_IMPL(BinaryExpr, ASTVisitor);
ACCEPT_IMPL(ChainBinaryExpr, ASTVisitor);
ACCEPT_IMPL(PipeExpr, ASTVisitor);
ACCEPT_IMPL(IndexExpr, ASTVisitor);
ACCEPT_IMPL(CallExpr, ASTVisitor);
ACCEPT_IMPL(DotExpr, ASTVisitor);
ACCEPT_IMPL(SliceExpr, ASTVisitor);
ACCEPT_IMPL(EllipsisExpr, ASTVisitor);
ACCEPT_IMPL(LambdaExpr, ASTVisitor);
ACCEPT_IMPL(YieldExpr, ASTVisitor);
ACCEPT_IMPL(AwaitExpr, ASTVisitor);
ACCEPT_IMPL(AssignExpr, ASTVisitor);
ACCEPT_IMPL(RangeExpr, ASTVisitor);
ACCEPT_IMPL(StmtExpr, ASTVisitor);
ACCEPT_IMPL(InstantiateExpr, ASTVisitor);

} // namespace codon::ast

namespace tser {
void operator<<(codon::ast::Expr *t, BinaryArchive &a) {
  using S = codon::PolymorphicSerializer<BinaryArchive, codon::ast::Expr>;
  a.save(t != nullptr);
  if (t) {
    void *typ = const_cast<void *>(t->dynamicNodeId());
    auto key = S::_serializers[typ];
    a.save(key);
    S::save(key, t, a);
  }
}

void operator>>(codon::ast::Expr *&t, BinaryArchive &a) {
  using S = codon::PolymorphicSerializer<BinaryArchive, codon::ast::Expr>;
  bool empty = a.load<bool>();
  if (!empty) {
    const auto key = a.load<std::string>();
    S::load(key, t, a);
  } else {
    t = nullptr;
  }
}
} // namespace tser
