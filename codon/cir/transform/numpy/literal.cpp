// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "numpy.h"

#include "codon/cir/attribute.h"
#include "codon/cir/util/irtools.h"
#include "codon/parser/common.h"

namespace codon {
namespace ir {
namespace transform {
namespace numpy {
namespace {
struct ArrayLiteral {
  std::vector<int64_t> shape;
  std::vector<Value *> elements;

  bool match(Value *value, size_t axis, size_t rank, Type *dtype) {
    if (axis == rank) {
      if (!value->getType()->is(dtype))
        return false;
      elements.push_back(value);
      return true;
    }

    auto *list = value->getAttribute<ListLiteralAttribute>();
    if (!list || list->elements.empty())
      return false;
    auto length = static_cast<int64_t>(list->elements.size());
    if (axis == shape.size())
      shape.push_back(length);
    else if (shape[axis] != length)
      return false;

    // The literal records source expressions, before coercion to the list's item type.
    auto generics = value->getType()->getGenerics();
    if (generics.size() != 1 || !generics[0].isType())
      return false;
    auto *itemType = generics[0].getTypeValue();
    for (const auto &item : list->elements) {
      if (item.star || !item.value->getType()->is(itemType) ||
          !match(item.value, axis + 1, rank, dtype))
        return false;
    }
    return true;
  }
};
} // namespace

const std::string NumPyArrayLiteralPass::KEY = "core-numpy-array-literal";

void NumPyArrayLiteralPass::handle(CallInstr *call) {
  static const auto array = ast::getMangledFunc("std.numpy.routines", "array") + "[";
  if (call->numArgs() != 3 || !call->front()->getAttribute<ListLiteralAttribute>())
    return;
  auto *callee = util::getFunc(call->getCallee());
  if (!callee || callee->getName().rfind(array, 0) != 0)
    return;

  // dtype and ndmin are static. A rank-changing ndmin cannot match the tree.
  // copy has no effect on list inputs, but its evaluation must not be dropped.
  auto *order = cast<StringConst>(call->back());
  if (!isA<BoolConst>(*std::next(call->begin())) || !order ||
      (order->getVal() != "K" && order->getVal() != "C" && order->getVal() != "A"))
    return;
  auto *M = call->getModule();
  NumPyPrimitiveTypes types(M);
  auto result = NumPyType::get(call->getType(), types);
  if (!result.isArray() || result.ndim == 0)
    return;
  auto *dtype = result.getIRBaseType(types);
  ArrayLiteral literal;
  if (!literal.match(call->front(), 0, result.ndim, dtype))
    return;

  auto *parent = cast<BodiedFunc>(getParentFunc());
  auto *flow = M->Nr<SeriesFlow>();
  // Capture reads as well as calls: a later element may change an earlier variable.
  for (auto *&element : literal.elements)
    if (!isA<Const>(element))
      element = M->Nr<VarValue>(util::makeVar(element, flow, parent));

  auto *data = util::makeVar(util::alloc(dtype, literal.elements.size()), flow, parent);
  auto *ptrType = data->getType();
  auto *store = M->getOrRealizeMethod(ptrType, Module::SETITEM_MAGIC_NAME,
                                      {ptrType, M->getIntType(), dtype});
  seqassertn(store, "could not realize pointer setitem for array literal");
  for (size_t i = 0; i < literal.elements.size(); ++i)
    flow->push_back(
        util::call(store, {M->Nr<VarValue>(data), M->getInt(i), literal.elements[i]}));

  std::vector<Value *> dims;
  for (auto length : literal.shape)
    dims.push_back(M->getInt(length));
  auto *shape = util::makeTuple(dims);
  auto *wrap = M->getOrRealizeFunc("_array_from_data", {shape->getType(), ptrType}, {},
                                   "std.numpy.routines");
  seqassertn(wrap, "could not realize ndarray constructor for array literal");
  call->replaceAll(
      M->N<FlowInstr>(call, flow, util::call(wrap, {shape, M->Nr<VarValue>(data)})));
}
} // namespace numpy
} // namespace transform
} // namespace ir
} // namespace codon
