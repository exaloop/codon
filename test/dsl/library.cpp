#include <cstdint>

#ifdef _WIN32
#define TEST_PLUGIN_EXPORT __declspec(dllexport)
#else
#define TEST_PLUGIN_EXPORT
#endif

#ifdef CODON_TEST_COMPILER_PLUGIN
#include "codon/dsl/dsl.h"

namespace {
int64_t registrations = 0;
class TestDSL : public codon::DSL {
  void addIRPasses(codon::ir::transform::PassManager *, bool) override {
    ++registrations;
  }
};
} // namespace

extern "C" TEST_PLUGIN_EXPORT std::unique_ptr<codon::DSL> load() {
  return std::make_unique<TestDSL>();
}

extern "C" TEST_PLUGIN_EXPORT int64_t codon_test_compiler_value() { return 17; }
extern "C" TEST_PLUGIN_EXPORT int64_t codon_test_registrations() {
  return registrations;
}
#else
extern "C" TEST_PLUGIN_EXPORT int64_t codon_test_runtime_value() { return 42; }
#endif
