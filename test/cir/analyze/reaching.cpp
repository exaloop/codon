#include "test.h"

#include "codon/cir/analyze/dataflow/cfg.h"
#include "codon/cir/analyze/dataflow/dominator.h"
#include "codon/cir/analyze/dataflow/reaching.h"
#include "codon/cir/transform/manager.h"

using namespace codon::ir;

namespace {
std::unordered_set<codon::ir::id_t> rdset(analyze::dataflow::RDInspector &rd, Var *var,
                                          Value *loc) {
  auto defs = rd.getReachingDefinitions(var, loc);
  std::unordered_set<codon::ir::id_t> set;
  for (auto &def : defs) {
    if (def.known())
      set.insert(def.assignee->getId());
  }
  return set;
}
} // namespace

TEST_F(CIRCoreTest, DataflowAnalysesKeepFunctionResultsIsolated) {
  using namespace analyze::dataflow;
  struct Probe : transform::Pass {
    std::vector<std::tuple<Func *, Var *, Value *, Value *>> cases;
    std::string getKey() const override { return "rd-probe"; }
    void run(Module *) override {
      auto *result = getAnalysisResult<RDResult>(RDAnalysis::KEY);
      auto *dominators = getAnalysisResult<DominatorResult>(DominatorAnalysis::KEY);
      for (auto [f, var, loc, value] : cases) {
        auto &rd = *result->results.at(f->getId());
        EXPECT_EQ(rdset(rd, var, loc),
                  std::unordered_set<codon::ir::id_t>{value->getId()});
        auto &dom = *dominators->results.at(f->getId());
        EXPECT_TRUE(dom.isDominated(loc, value));
        EXPECT_FALSE(dom.isDominated(value, loc));
      }
    }
  };
  auto probe = std::make_unique<Probe>();
  for (int i = 0; i < 96; ++i) {
    auto *f = module->Nr<BodiedFunc>("f" + std::to_string(i));
    auto *var = module->Nr<Var>(module->getIntType());
    auto *value = module->getInt(i);
    auto *loc = module->Nr<VarValue>(var);
    f->push_back(var);
    auto *body = module->Nr<SeriesFlow>();
    body->push_back(module->Nr<AssignInstr>(var, value));
    auto *branch = module->Nr<SeriesFlow>();
    branch->push_back(loc);
    body->push_back(module->Nr<IfFlow>(module->getBool(true), branch));
    f->setBody(body);
    probe->cases.emplace_back(f, var, loc, value);
  }
  cast<BodiedFunc>(module->getMainFunc())->setBody(module->Nr<SeriesFlow>());
  auto options = codon::Options::getDefault("");
  options->pmempty = true;
  transform::PassManager pm(options.get());
  pm.registerAnalysis(std::make_unique<CFAnalysis>());
  pm.registerAnalysis(std::make_unique<RDAnalysis>(CFAnalysis::KEY), {CFAnalysis::KEY});
  pm.registerAnalysis(std::make_unique<DominatorAnalysis>(CFAnalysis::KEY),
                      {CFAnalysis::KEY});
  pm.registerPass(std::move(probe), "", {RDAnalysis::KEY, DominatorAnalysis::KEY});
  pm.run(module.get());
}

TEST_F(CIRCoreTest, RDAnalysisSimple) {
  auto *f = module->Nr<BodiedFunc>("test_f");
  auto *b = module->Nr<SeriesFlow>();
  f->setBody(b);

  auto *v = module->Nr<Var>(module->getIntType());
  f->push_back(v);

  auto *first = module->getInt(1);
  auto *second = module->getInt(2);

  auto *start = module->getBool(false);
  auto *firstAssign = module->Nr<AssignInstr>(v, first);
  auto *secondAssign = module->Nr<AssignInstr>(v, second);
  auto *end = module->getBool(false);

  b->push_back(start);
  b->push_back(firstAssign);
  b->push_back(secondAssign);
  b->push_back(end);

  auto c = analyze::dataflow::buildCFGraph(f);
  analyze::dataflow::RDInspector rd(c.get());
  rd.analyze();

  auto startRd = rdset(rd, v, start);
  auto firstRd = rdset(rd, v, firstAssign);
  auto secondRd = rdset(rd, v, secondAssign);
  auto endRd = rdset(rd, v, end);
  auto firstRhsRd = rdset(rd, v, first);
  auto secondRhsRd = rdset(rd, v, second);

  ASSERT_EQ(0, startRd.size());
  ASSERT_EQ(1, firstRd.size());
  ASSERT_EQ(1, secondRd.size());
  ASSERT_EQ(1, endRd.size());
  ASSERT_EQ(0, firstRhsRd.size());
  ASSERT_EQ(1, secondRhsRd.size());

  ASSERT_EQ(first->getId(), *firstRd.begin());
  ASSERT_EQ(second->getId(), *secondRd.begin());
  ASSERT_EQ(second->getId(), *endRd.begin());
}

TEST_F(CIRCoreTest, RDAnalysisIndexedLocations) {
  auto *function = module->Nr<BodiedFunc>("indexed");
  auto *body = module->Nr<SeriesFlow>();
  function->setBody(body);
  auto *variable = module->Nr<Var>(module->getIntType());
  function->push_back(variable);
  auto *first = module->getInt(1);
  auto *second = module->getInt(2);
  auto *shared = module->getBool(false);
  auto *firstAssign = module->Nr<AssignInstr>(variable, first);
  auto *secondAssign = module->Nr<AssignInstr>(variable, second);
  body->push_back(shared);
  body->push_back(firstAssign);
  body->push_back(shared);
  body->push_back(secondAssign);
  auto graph = analyze::dataflow::buildCFGraph(function);
  analyze::dataflow::RDInspector inspector(graph.get());
  inspector.analyze();

  EXPECT_TRUE(rdset(inspector, variable, shared).empty());
  EXPECT_EQ(rdset(inspector, variable, firstAssign),
            std::unordered_set<codon::ir::id_t>{first->getId()});
  EXPECT_EQ(rdset(inspector, variable, secondAssign),
            std::unordered_set<codon::ir::id_t>{second->getId()});
  auto *missing = module->getBool(true);
  EXPECT_TRUE(rdset(inspector, variable, missing).empty());
  graph->remapValue(missing, firstAssign);
  EXPECT_EQ(rdset(inspector, variable, missing),
            std::unordered_set<codon::ir::id_t>{second->getId()});
  auto *replacement = module->getInt(3);
  secondAssign->setRhs(replacement);
  EXPECT_EQ(rdset(inspector, variable, secondAssign),
            std::unordered_set<codon::ir::id_t>{replacement->getId()});
}

TEST_F(CIRCoreTest, RDAnalysisIfConditional) {
  auto *f = module->Nr<BodiedFunc>("test_f");

  auto *trueBranch = module->Nr<SeriesFlow>();
  auto *falseBranch = module->Nr<SeriesFlow>();
  auto *ifFlow = module->Nr<IfFlow>(module->getBool(false), trueBranch, falseBranch);
  auto *b = module->Nr<SeriesFlow>();
  f->setBody(b);

  auto *v = module->Nr<Var>(module->getIntType());
  f->push_back(v);

  auto *first = module->getInt(1);
  auto *second = module->getInt(2);

  auto *start = module->getBool(false);
  auto *firstAssign = module->Nr<AssignInstr>(v, first);
  auto *secondAssign = module->Nr<AssignInstr>(v, second);
  auto *end = module->getBool(false);

  b->push_back(start);
  b->push_back(ifFlow);
  trueBranch->push_back(firstAssign);
  falseBranch->push_back(secondAssign);
  b->push_back(end);

  auto c = analyze::dataflow::buildCFGraph(f);
  analyze::dataflow::RDInspector rd(c.get());
  rd.analyze();

  auto startRd = rdset(rd, v, start);
  auto endRd = rdset(rd, v, end);

  ASSERT_EQ(0, startRd.size());
  ASSERT_EQ(2, endRd.size());
  ASSERT_TRUE(endRd.find(first->getId()) != endRd.end());
  ASSERT_TRUE(endRd.find(second->getId()) != endRd.end());
}

TEST_F(CIRCoreTest, RDAnalysisJoinKeepsReachingRepresentatives) {
  using namespace analyze::dataflow;
  for (bool dense : {false, true}) {
    SCOPED_TRACE(dense);
    auto *f = module->Nr<BodiedFunc>("join");
    CFGraph graph(f);
    auto *entry = graph.getEntryBlock();
    auto *v = module->Nr<Var>(module->getIntType());
    // Both graphs span multiple words. Only the dense one keeps the padding live.
    for (int i = 0; i < 192; ++i) {
      auto *var = dense ? module->Nr<Var>(module->getIntType()) : v;
      entry->push_back(module->Nr<AssignInstr>(var, module->getInt(i)));
    }
    auto *first = module->getInt(200);
    auto *second = module->getInt(300);
    // Equal to an incoming RHS, but this assignment is killed on every path.
    entry->push_back(module->Nr<AssignInstr>(v, first));
    auto *join = graph.newBlock();
    auto *read = module->Nr<VarValue>(v);
    join->push_back(read);
    std::unordered_map<const Value *, const Instr *> expected;
    for (auto *rhs : {first, second, first, second}) {
      auto *arm = graph.newBlock();
      entry->successors_insert(arm);
      auto *assign = module->Nr<AssignInstr>(v, rhs);
      arm->push_back(assign);
      arm->successors_insert(join);
      expected.emplace(rhs, assign);
    }
    RDInspector rd(&graph);
    rd.analyze();
    auto check = [&] {
      auto defs = rd.getReachingDefinitions(v, read);
      ASSERT_EQ(defs.size(), expected.size());
      std::unordered_map<const Value *, const Instr *> actual;
      for (auto &def : defs)
        actual.emplace(def.assignee, def.assignment);
      EXPECT_EQ(actual, expected);
    };
    check();
    // A replacement in a consuming pass must not retroactively merge the answers.
    second->replaceAll(first);
    check();
  }
}

TEST_F(CIRCoreTest, RDAnalysisTryCatch) {
  auto *f = module->Nr<BodiedFunc>("test_f");

  auto *body = module->Nr<SeriesFlow>();
  auto *except = module->Nr<SeriesFlow>();
  auto *finally = module->Nr<SeriesFlow>();
  auto *tc = module->Nr<TryCatchFlow>(body, finally);
  tc->emplace_back(except, nullptr);
  auto *b = module->Nr<SeriesFlow>();
  f->setBody(b);

  auto *v = module->Nr<Var>(module->getIntType());
  f->push_back(v);

  auto *first = module->getInt(1);
  auto *second = module->getInt(2);
  auto *third = module->getInt(3);

  auto *initial = module->getInt(0);
  auto *zeroAssign = module->Nr<AssignInstr>(v, initial);
  auto *start = module->getBool(false);
  auto *firstAssign = module->Nr<AssignInstr>(v, first);
  auto *secondAssign = module->Nr<AssignInstr>(v, second);
  auto *middle = module->getBool(false);
  auto *thirdAssign = module->Nr<AssignInstr>(v, third);
  auto *end = module->getBool(false);

  b->push_back(start);
  b->push_back(zeroAssign);
  b->push_back(tc);
  body->push_back(firstAssign);
  except->push_back(thirdAssign);
  finally->push_back(middle);
  finally->push_back(secondAssign);
  b->push_back(end);

  auto c = analyze::dataflow::buildCFGraph(f);
  analyze::dataflow::RDInspector rd(c.get());
  rd.analyze();

  auto startRd = rdset(rd, v, start);
  auto middleRd = rdset(rd, v, middle);
  auto endRd = rdset(rd, v, end);

  ASSERT_EQ(0, startRd.size());
  ASSERT_EQ(1, endRd.size());
  ASSERT_TRUE(endRd.find(second->getId()) != endRd.end());
  ASSERT_TRUE(middleRd.find(first->getId()) != endRd.end());
  ASSERT_TRUE(middleRd.find(third->getId()) != endRd.end());
  ASSERT_TRUE(middleRd.find(initial->getId()) != endRd.end());
}

TEST_F(CIRCoreTest, RDAnalysisWhileLoop) {
  auto *f = module->Nr<BodiedFunc>("test_f");

  auto *loopBody = module->Nr<SeriesFlow>();
  auto *whileFlow = module->Nr<WhileFlow>(module->getBool(false), loopBody);
  auto *b = module->Nr<SeriesFlow>();
  f->setBody(b);

  auto *v = module->Nr<Var>(module->getIntType());
  f->push_back(v);

  auto *first = module->getInt(1);
  auto *second = module->getInt(2);

  auto *start = module->getBool(false);
  auto *firstAssign = module->Nr<AssignInstr>(v, first);
  auto *secondAssign = module->Nr<AssignInstr>(v, second);
  auto *end = module->getBool(false);

  b->push_back(start);
  b->push_back(firstAssign);
  b->push_back(whileFlow);
  loopBody->push_back(secondAssign);
  b->push_back(end);

  auto c = analyze::dataflow::buildCFGraph(f);
  analyze::dataflow::RDInspector rd(c.get());
  rd.analyze();

  auto startRd = rdset(rd, v, start);
  auto endRd = rdset(rd, v, end);

  ASSERT_EQ(0, startRd.size());
  ASSERT_EQ(2, endRd.size());
  ASSERT_TRUE(endRd.find(first->getId()) != endRd.end());
  ASSERT_TRUE(endRd.find(second->getId()) != endRd.end());
}
