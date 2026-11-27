// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "codon/parser/ast.h"
#include "codon/parser/cache.h"
#include "codon/parser/common.h"
#include "codon/parser/peg/peg.h"
#include "codon/parser/visitors/typecheck/typecheck.h"

using namespace codon::error;

namespace codon::ast {

using namespace types;

void TypecheckVisitor::visit(NoneExpr *expr) {
  unify(expr->getType(), instantiateType(getStdLibType(StdlibTypes::Optional)));
  if (realize(expr->getType())) {
    // Keep the None provisional until inference resolves or defaults it to NoneType.
    auto name = expr->getType()->is(StdlibTypes::Optional) ? StdlibTypes::Optional
                                                           : StdlibTypes::NoneType;
    auto f = ctx->forceFind(getMangledMethod("", name, "__new__"))->getType();
    auto t = realize(instantiateType(f, extractClassType(expr)));
    expr->setDone();
  }
}

/// Set type to `bool`
void TypecheckVisitor::visit(BoolExpr *expr) {
  unify(expr->getType(), instantiateStatic(expr->getValue()));
  expr->setDone();
}

/// Set type to `int`
void TypecheckVisitor::visit(IntExpr *expr) { resultExpr = transformInt(expr); }

/// Set type to `float`
void TypecheckVisitor::visit(FloatExpr *expr) { resultExpr = transformFloat(expr); }

/// Set type to `str`. Concatinate strings in list and apply appropriate transformations
///   (e.g., `str` wrap).
void TypecheckVisitor::visit(StringExpr *expr) {
  if (expr->isSimple()) {
    unify(expr->getType(), expr->begin()->prefix == "b"
                               ? getStdLibType(StdlibTypes::Bytes)->shared_from_this()
                               : instantiateStatic(expr->getValue()));
    expr->setDone();
  } else {
    std::vector<Expr *> items;
    for (auto &p : *expr) {
      if (p.expr) {
        std::string format = "{";
        if (!p.format.conversion.empty())
          format += "!" + p.format.conversion;
        if (!p.format.spec.empty())
          format += ":" + p.format.spec;
        format += "}";
        p.expr = N<CallExpr>(N<DotExpr>(N<StringExpr>(format), "format"), p.expr);
        p.expr = N<CallExpr>(N<IdExpr>(StdlibTypes::String), p.expr);
        if (!p.value.empty()) {
          p.expr = N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::String), "cat"),
                               N<StringExpr>(p.value), p.expr);
        }
        items.emplace_back(p.expr);
      } else if (tolower(p.prefix) == "b") {
        items.emplace_back(N<StringExpr>(p.value, "b"));
      } else if (!p.prefix.empty()) {
        /// Custom prefix strings:
        /// call `str.__prefsix_[prefix]__(str, [static length of str])`
        items.emplace_back(
            N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::String),
                                   fmt::format("__prefix_{}__", p.prefix)),
                        N<StringExpr>(p.value), N<IntExpr>(p.value.size())));
      } else {
        items.emplace_back(N<StringExpr>(p.value));
      }
    }
    if (items.size() == 1)
      resultExpr = transform(items.front());
    else
      resultExpr = transform(
          N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::String), "cat"), items));
  }
}

/// Parse various integer representations depending on the integer suffix.
/// @example
///   `123u`   -> `UInt[64](123)`
///   `123i56` -> `Int[56](123)`
///   `123pf`  -> `int.__suffix_pf__(123)`
Expr *TypecheckVisitor::transformInt(IntExpr *expr) {
  auto [value, suffix] = expr->getRawData();
  Expr *holder = nullptr;
  if (!expr->hasStoredValue()) {
    holder = N<StringExpr>(value);
    if (suffix.empty())
      E(Error::INT_RANGE, expr, value);
  } else {
    holder = N<IntExpr>(expr->getValue());
  }

  /// Handle fixed-width integers: suffixValue is a pointer to NN if the suffix
  /// is `uNNN` or `iNNN`.
  std::unique_ptr<int16_t> suffixValue = nullptr;
  if (suffix.size() > 1 && (suffix[0] == 'u' || suffix[0] == 'i') &&
      isdigit(suffix.substr(1))) {
    try {
      suffixValue = std::make_unique<int16_t>(std::stoi(suffix.substr(1)));
    } catch (...) {
    }
    if (suffixValue && *suffixValue > MAX_INT_WIDTH)
      suffixValue = nullptr;
  }

  if (suffix.empty()) {
    // A normal integer (int64_t)
    unify(expr->getType(), instantiateStatic(expr->getValue()));
    expr->setDone();
    return nullptr;
  } else if (suffix == "u") {
    // Unsigned integer: call `UInt[64](value)`
    return transform(N<CallExpr>(
        N<IndexExpr>(N<IdExpr>(StdlibTypes::UInt), N<IntExpr>(64)), holder));
  } else if (suffixValue) {
    // Fixed-width numbers (with `uNNN` and `iNNN` suffixes):
    // call `UInt[NNN](value)` or `Int[NNN](value)`
    return transform(N<CallExpr>(
        N<IndexExpr>(N<IdExpr>(suffix[0] == 'u' ? StdlibTypes::UInt : StdlibTypes::Int),
                     N<IntExpr>(*suffixValue)),
        holder));
  } else {
    // Custom suffix: call `int.__suffix_[suffix]__(value)`
    return transform(N<CallExpr>(
        N<DotExpr>(N<IdExpr>(StdlibTypes::Int), fmt::format("__suffix_{}__", suffix)),
        holder));
  }
}

/// Parse various float representations depending on the suffix.
/// @example
///   `123.4pf` -> `float.__suffix_pf__(123.4)`
Expr *TypecheckVisitor::transformFloat(FloatExpr *expr) {
  auto [value, suffix] = expr->getRawData();

  Expr *holder = nullptr;
  if (!expr->hasStoredValue()) {
    holder = N<StringExpr>(value);
  } else {
    holder = N<FloatExpr>(expr->getValue());
  }

  if (suffix.empty() && expr->hasStoredValue()) {
    // A normal float (double)
    unify(expr->getType(), getStdLibType(StdlibTypes::Float));
    expr->setDone();
    return nullptr;
  } else if (suffix.empty()) {
    return transform(
        N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Float), "__new__"), holder));
  } else {
    // Custom suffix: call `float.__suffix_[suffix]__(value)`
    return transform(N<CallExpr>(
        N<DotExpr>(N<IdExpr>(StdlibTypes::Float), fmt::format("__suffix_{}__", suffix)),
        holder));
  }
}

} // namespace codon::ast
