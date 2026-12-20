// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace codon {

class CompileProfiler {
public:
  using Clock = std::chrono::steady_clock;

  struct TCEntry {
    std::string name;
    std::string tmpl;
    uint64_t calls = 0;
    bool succeeded = false;
    double inclusiveMs = 0.0;
    double selfMs = 0.0;
  };

  struct PassEntry {
    std::string name;
    std::string kind;
    uint64_t runs = 0;
    double ms = 0.0;
    double selfMs = 0.0;
  };

  struct TranslateEntry {
    std::string name;
    std::string tmpl;
    double ms = 0.0;
  };

  struct IRToLLVMFuncEntry {
    std::string name;
    std::string llvmName;
    std::string tmpl;
    double ms = 0.0;
    double diMs = 0.0;
    uint64_t diCalls = 0;
    uint64_t diNodes = 0;
    double rttiMs = 0.0;
    uint64_t rttiCalls = 0;
    uint64_t args = 0;
    uint64_t locals = 0;
    uint64_t bbs = 0;
    uint64_t insts = 0;
    uint64_t allocas = 0;
    uint64_t dbgInsts = 0;
    bool isGenerator = false;
  };

  struct LLVMOptFuncEntry {
    std::string llvmName;
    uint64_t runs = 0;
    double ms = 0.0;
    double selfMs = 0.0;
  };

  struct LLVMCodeGenFuncEntry {
    std::string llvmName;
    double ms = 0.0;
    uint64_t bbs = 0;
    uint64_t insts = 0;
  };

  struct StageScope {
    std::string name;
    Clock::time_point start;
    bool active = false;

    explicit StageScope(std::string stageName) : name(std::move(stageName)) {
      active = CompileProfiler::get().enabled();
      if (active)
        start = Clock::now();
    }

    ~StageScope() { finish(); }

    void finish() {
      if (active) {
        auto end = Clock::now();
        double ms = std::chrono::duration<double, std::milli>(end - start).count();
        CompileProfiler::get().addStageMs(name, ms);
        active = false;
      }
    }
  };

  struct TCFuncScope {
    std::string name;
    std::string tmpl;
    bool active = false;
    bool succeeded = false;

    TCFuncScope(std::string realizedName, std::string templateName)
        : name(std::move(realizedName)), tmpl(std::move(templateName)) {
      active = CompileProfiler::get().enabled();
      if (active)
        CompileProfiler::get().pushTCFrame();
    }

    void markSucceeded() { succeeded = true; }

    ~TCFuncScope() {
      if (active)
        CompileProfiler::get().popTCFunc(name, tmpl, succeeded);
    }
  };

  struct TCTypeScope {
    std::string name;
    std::string tmpl;
    bool active = false;

    TCTypeScope(std::string realizedName, std::string templateName)
        : name(std::move(realizedName)), tmpl(std::move(templateName)) {
      active = CompileProfiler::get().enabled();
      if (active)
        CompileProfiler::get().pushTCFrame();
    }

    ~TCTypeScope() {
      if (active)
        CompileProfiler::get().popTCType(name, tmpl);
    }
  };

  struct DIScope {
    Clock::time_point start;
    bool active = false;

    DIScope() {
      active = CompileProfiler::get().enabled();
      if (active)
        start = Clock::now();
    }

    ~DIScope() {
      if (active) {
        auto end = Clock::now();
        double ms = std::chrono::duration<double, std::milli>(end - start).count();
        CompileProfiler::get().recordDICall(ms);
      }
    }
  };

  struct RTTIScope {
    Clock::time_point start;
    bool active = false;

    RTTIScope() {
      active = CompileProfiler::get().enabled();
      if (active)
        start = Clock::now();
    }

    ~RTTIScope() {
      if (active) {
        auto end = Clock::now();
        double ms = std::chrono::duration<double, std::milli>(end - start).count();
        CompileProfiler::get().recordRTTICall(ms);
      }
    }
  };

  static CompileProfiler &get();

  bool enabled() const { return isEnabled; }
  void start(const std::string &outputPath, const std::string &inputFile,
             const std::string &modeName, const std::string &logFlags);
  void finishAndWrite();

  void addStageMs(const std::string &stage, double ms);
  void setStageMs(const std::string &stage, double ms);
  void setCounter(const std::string &key, uint64_t val);
  void addCounter(const std::string &key, uint64_t delta = 1);

  void pushTCFrame();
  void popTCFunc(const std::string &name, const std::string &tmpl, bool succeeded);
  void popTCType(const std::string &name, const std::string &tmpl);

  void recordCIRPass(const std::string &name, const std::string &kind, double ms);
  void recordTranslateFunc(const std::string &name, const std::string &tmpl, double ms);

  void recordDICall(double ms);
  void recordDINodeCreated(const char *kind);
  void recordRTTICall(double ms);

  struct IRToLLVMFuncSnapshot {
    double diMs = 0.0;
    uint64_t diCalls = 0;
    uint64_t diNodes = 0;
    double rttiMs = 0.0;
    uint64_t rttiCalls = 0;
  };
  IRToLLVMFuncSnapshot snapshotIRToLLVM() const;
  void recordIRToLLVMFunc(const IRToLLVMFuncEntry &entry);

  void recordLLVMOptPass(const std::string &name, double ms, double selfMs);
  void recordLLVMOptFunc(const std::string &llvmName, double ms, double selfMs);
  void recordLLVMCodeGenFunc(const std::string &llvmName, double ms, uint64_t bbs,
                             uint64_t insts);
  void setLLVMCodeGenPassesReport(std::string report);

private:
  CompileProfiler() = default;

  struct StackFrame {
    Clock::time_point start;
    double childMs = 0.0;
  };

  bool isEnabled = false;
  std::string outPath;
  std::string input;
  std::string mode;
  std::string logs;
  Clock::time_point totalStart;

  std::mutex mu;
  std::unordered_map<std::string, double> stages;
  std::unordered_map<std::string, uint64_t> counters;

  std::vector<StackFrame> tcStack;
  std::unordered_map<std::string, TCEntry> tcFuncs;
  std::unordered_map<std::string, TCEntry> tcTypes;

  std::unordered_map<std::string, PassEntry> cirPasses;
  std::vector<TranslateEntry> translateFuncs;
  std::vector<IRToLLVMFuncEntry> irToLLVMFuncs;

  double curDIMs = 0.0;
  uint64_t curDICalls = 0;
  uint64_t curDINodes = 0;
  double curRTTIMs = 0.0;
  uint64_t curRTTICalls = 0;

  std::unordered_map<std::string, PassEntry> llvmOptPasses;
  std::unordered_map<std::string, LLVMOptFuncEntry> llvmOptFuncs;
  std::unordered_map<std::string, LLVMCodeGenFuncEntry> llvmCodeGenFuncs;
  std::string llvmCodeGenPassesReport;
};

} // namespace codon
