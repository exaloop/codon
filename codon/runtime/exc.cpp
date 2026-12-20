// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "codon/runtime/lib.h"
#include "codon/runtime/rtti.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include <algorithm>
#include <backtrace.h>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// clang-format off
#include <windows.h>
#include <dbghelp.h>
// clang-format on
#ifndef CODON_SEH_CODE
#define CODON_SEH_CODE 0xE0C0D047
#endif
static thread_local void *seq_current_exc = nullptr;
#endif

#if defined(__APPLE__) && (__arm64__ || __aarch64__)
#define APPLE_SILICON
#endif

#ifdef APPLE_SILICON
#include "llvm/BinaryFormat/MachO.h"
#include <dlfcn.h>

// https://github.com/llvm/llvm-project/issues/49036
// Define a minimal mach header for JIT'd code.
static llvm::MachO::mach_header_64 fake_mach_header = {
    .magic = llvm::MachO::MH_MAGIC_64,
    .cputype = llvm::MachO::CPU_TYPE_ARM64,
    .cpusubtype = llvm::MachO::CPU_SUBTYPE_ARM64_ALL,
    .filetype = llvm::MachO::MH_DYLIB,
    .ncmds = 0,
    .sizeofcmds = 0,
    .flags = 0,
    .reserved = 0};

// Declare libunwind SPI types and functions.
struct unw_dynamic_unwind_sections {
  uintptr_t dso_base;
  uintptr_t dwarf_section;
  size_t dwarf_section_length;
  uintptr_t compact_unwind_section;
  size_t compact_unwind_section_length;
};

int find_dynamic_unwind_sections(uintptr_t addr, unw_dynamic_unwind_sections *info) {
  info->dso_base = (uintptr_t)&fake_mach_header;
  info->dwarf_section = 0;
  info->dwarf_section_length = 0;
  info->compact_unwind_section = 0;
  info->compact_unwind_section_length = 0;
  return 1;
}

// Typedef for callback above.
typedef int (*unw_find_dynamic_unwind_sections)(
    uintptr_t addr, struct unw_dynamic_unwind_sections *info);
#endif

struct BacktraceFrame {
  char *function;
  char *filename;
  uintptr_t pc;
  int32_t lineno;
};

struct Backtrace {
  static const size_t LIMIT = 20;
  struct BacktraceFrame *frames;
  size_t count;

  void push_back(const char *function, const char *filename, uintptr_t pc,
                 int32_t lineno) {
    if (count >= LIMIT || !function || !filename) {
      return;
    } else if (count == 0) {
      frames = (BacktraceFrame *)seq_alloc(LIMIT * sizeof(*frames));
    }

    size_t functionLen = strlen(function) + 1;
    auto *functionDup = (char *)seq_alloc_atomic(functionLen);
    memcpy(functionDup, function, functionLen);

    size_t filenameLen = strlen(filename) + 1;
    auto *filenameDup = (char *)seq_alloc_atomic(filenameLen);
    memcpy(filenameDup, filename, filenameLen);

    frames[count++] = {functionDup, filenameDup, pc, lineno};
  }

  void push_back(uintptr_t pc) { push_back("<invalid>", "<invalid>", pc, 0); }

  void free() {
    for (auto i = 0; i < count; i++) {
      auto *frame = &frames[i];
      seq_free(frame->function);
      seq_free(frame->filename);
    }
    seq_free(frames);
    frames = nullptr;
    count = 0;
  }
};

void seq_backtrace_error_callback(void *data, const char *msg, int errnum) {
  // printf("seq_backtrace_error_callback: %s (errnum = %d)\n", msg, errnum);
}

int seq_backtrace_full_callback(void *data, uintptr_t pc, const char *filename,
                                int lineno, const char *function) {
  auto *bt = ((Backtrace *)data);
  bt->push_back(function, filename, pc, lineno);
  return (bt->count < Backtrace::LIMIT) ? 0 : 1;
}

int seq_backtrace_simple_callback(void *data, uintptr_t pc) {
  auto *bt = ((Backtrace *)data);
  bt->push_back(pc);
  return (bt->count < Backtrace::LIMIT) ? 0 : 1;
}

/*
 * This is largely based on
 * llvm/examples/ExceptionDemo/ExceptionDemo.cpp
 */

namespace {
template <typename Type_> static uintptr_t ReadType(const uint8_t *&p) {
  Type_ value;
  memcpy(&value, p, sizeof(Type_));
  p += sizeof(Type_);
  return static_cast<uintptr_t>(value);
}
} // namespace

struct CodonBaseExceptionType {
  int type;
};

struct CodonBaseException {
  void *obj;
  Backtrace bt;
  _Unwind_Exception unwindException;
};

struct CodonExceptionHeader {
  seq_str_t msg;
  seq_str_t func;
  seq_str_t file;
  seq_int_t line;
  seq_int_t col;
  void *python_type;
  void *cause;
};

struct CodonSystemExitData {
  seq_int_t status;
  bool messageExit;
};

void seq_exc_init(int flags) {
#ifdef APPLE_SILICON
  if (!(flags & SEQ_FLAG_STANDALONE)) {
    if (auto *unw_add_find_dynamic_unwind_sections =
            (int (*)(unw_find_dynamic_unwind_sections find_dynamic_unwind_sections))
                dlsym(RTLD_DEFAULT, "__unw_add_find_dynamic_unwind_sections")) {
      unw_add_find_dynamic_unwind_sections(find_dynamic_unwind_sections);
    }
  }
#endif
}

static void seq_delete_exc(_Unwind_Exception *expToDelete) {
  if (!expToDelete || expToDelete->exception_class != SEQ_EXCEPTION_CLASS)
    return;
  auto *exc = (CodonBaseException *)((char *)expToDelete + seq_exc_offset());
  if (seq_flags & SEQ_FLAG_DEBUG) {
    exc->bt.free();
  }
  seq_free(exc);
}

static void seq_delete_unwind_exc(_Unwind_Reason_Code reason,
                                  _Unwind_Exception *expToDelete) {
  seq_delete_exc(expToDelete);
}

#ifdef _WIN32
// Native Windows backtrace via dbghelp, exposing libbacktrace's API contract so
// the rest of the runtime is unchanged. dbghelp reads CodeView/PDB info, matching
// MSVC/clang-link output (vs libbacktrace's DWARF-on-ELF assumptions).
static std::mutex dbghelpLock;
static bool dbghelpInited = false;

extern "C" {
struct backtrace_state *backtrace_create_state(const char *, int,
                                               backtrace_error_callback, void *) {
  std::lock_guard<std::mutex> lock(dbghelpLock);
  if (!dbghelpInited) {
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    dbghelpInited = true;
  }
  return reinterpret_cast<struct backtrace_state *>(1); // non-null sentinel
}

int backtrace_simple(struct backtrace_state *, int skip,
                     backtrace_simple_callback callback, backtrace_error_callback,
                     void *data) {
  void *frames[128];
  USHORT n = CaptureStackBackTrace((DWORD)(skip + 1), 128, frames, nullptr);
  for (USHORT i = 0; i < n; i++)
    if (callback(data, (uintptr_t)frames[i]) != 0)
      break;
  return 0;
}

int backtrace_full(struct backtrace_state *, int skip, backtrace_full_callback callback,
                   backtrace_error_callback, void *data) {
  void *frames[128];
  USHORT n = CaptureStackBackTrace((DWORD)(skip + 1), 128, frames, nullptr);
  HANDLE proc = GetCurrentProcess();
  std::lock_guard<std::mutex> lock(dbghelpLock); // dbghelp Sym* are not thread-safe
  alignas(SYMBOL_INFO) char symBuf[sizeof(SYMBOL_INFO) + 512];
  for (USHORT i = 0; i < n; i++) {
    auto addr = (DWORD64)frames[i];
    const char *function = nullptr, *filename = nullptr;
    int lineno = 0;
    auto *sym = reinterpret_cast<SYMBOL_INFO *>(symBuf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 511;
    if (SymFromAddr(proc, addr, nullptr, sym))
      function = sym->Name;
    IMAGEHLP_LINE64 li;
    li.SizeOfStruct = sizeof(IMAGEHLP_LINE64);
    DWORD disp = 0;
    if (SymGetLineFromAddr64(proc, addr, &disp, &li)) {
      filename = li.FileName;
      lineno = (int)li.LineNumber;
    }
    if (callback(data, (uintptr_t)frames[i], filename, lineno, function) != 0)
      break;
  }
  return 0;
}
}
#endif

static struct backtrace_state *state = nullptr;
static std::once_flag stateOnce;

SEQ_FUNC void *seq_alloc_exc(void *obj) {
  const size_t size = sizeof(CodonBaseException);
  auto *e = (CodonBaseException *)memset(seq_alloc(size), 0, size);
  assert(e);
  e->obj = obj;
  e->unwindException.exception_class = SEQ_EXCEPTION_CLASS;
  e->unwindException.exception_cleanup = seq_delete_unwind_exc;
  if (seq_flags & SEQ_FLAG_DEBUG) {
    e->bt.frames = nullptr;
    e->bt.count = 0;

    if (seq_flags & SEQ_FLAG_STANDALONE) {
      std::call_once(stateOnce, [] {
        state = backtrace_create_state(/*filename=*/nullptr, /*threaded=*/1,
                                       seq_backtrace_error_callback,
                                       /*data=*/nullptr);
      });
      backtrace_full(state, /*skip=*/1, seq_backtrace_full_callback,
                     seq_backtrace_error_callback, &e->bt);
    } else {
      backtrace_simple(/*state=*/nullptr, /*skip=*/1, seq_backtrace_simple_callback,
                       seq_backtrace_error_callback, &e->bt);
    }
  }
  return &(e->unwindException);
}

static void print_from_last_dot(const std::string &name, std::ostringstream &buf) {
  auto dot = name.rfind('.');
  buf << name.substr(dot == std::string::npos ? 0 : dot + 1);
}

static std::function<void(const codon::runtime::JITError &)> jitErrorCallback;

SEQ_FUNC void seq_terminate(void *exc) {
  auto *base = (CodonBaseException *)((char *)exc + seq_exc_offset());
  void *obj = base->obj;
  auto *info = *static_cast<codon::runtime::TypeInfo **>(obj);
  assert(info->exception_offset >= 0);
  auto *hdr = reinterpret_cast<CodonExceptionHeader *>(static_cast<char *>(obj) +
                                                       info->exception_offset);
  auto tname = info->nice_name;

  if (info->system_exit_offset >= 0) {
    auto *data = reinterpret_cast<CodonSystemExitData *>(static_cast<char *>(obj) +
                                                         info->system_exit_offset);
    if (data->messageExit) {
      auto message = hdr->msg.encode();
      fwrite(message.data(), 1, message.size(), stderr);
      fputc('\n', stderr);
    }
    exit((int)data->status);
  }

  auto type = tname.encode();
  auto msg = hdr->msg.encode();
  auto func = hdr->func.encode();
  auto file = hdr->file.encode();

  std::ostringstream buf;
  if (seq_flags & SEQ_FLAG_CAPTURE_OUTPUT)
    buf << codon::runtime::getCapturedOutput();

  buf << "\033[1m";
  print_from_last_dot(type, buf);
  if (!msg.empty()) {
    buf << ": \033[0m";
    buf << msg;
  } else {
    buf << "\033[0m";
  }

  buf << "\n\n\033[1mRaised from:\033[0m \033[32m";
  buf << func;
  buf << "\033[0m\n";
  buf << file;
  if (hdr->line > 0) {
    buf << ":" << hdr->line;
    if (hdr->col > 0)
      buf << ":" << hdr->col;
  }
  buf << "\n";

  if ((seq_flags & SEQ_FLAG_DEBUG) && (seq_flags & SEQ_FLAG_STANDALONE)) {
    auto *bt = &base->bt;
    if (bt->count > 0) {
      buf << "\n\033[1mBacktrace:\033[0m\n";
      for (unsigned i = 0; i < bt->count; i++) {
        auto *frame = &bt->frames[i];
        buf << "  "
            << codon::runtime::makeBacktraceFrameString(
                   frame->pc, std::string(frame->function),
                   std::string(frame->filename), frame->lineno)
            << "\n";
      }
    }
  }

  auto output = buf.str();
  if (seq_flags & SEQ_FLAG_STANDALONE) {
    fwrite(output.data(), 1, output.size(), stderr);
    abort();
  } else {
    auto *bt = &base->bt;

    std::vector<uintptr_t> backtrace;
    if (seq_flags & SEQ_FLAG_DEBUG) {
      for (unsigned i = 0; i < bt->count; i++) {
        backtrace.push_back(bt->frames[i].pc);
      }
    }
    codon::runtime::JITError e(output, msg, type, file, (int)hdr->line, (int)hdr->col,
                               backtrace);
    if (jitErrorCallback)
      jitErrorCallback(e);
    else
      throw e;
  }
}

SEQ_FUNC void seq_throw(void *exc) {
#ifdef _WIN32
  seq_current_exc = exc;
  RaiseException(CODON_SEH_CODE, EXCEPTION_NONCONTINUABLE, 0, nullptr);
  seq_terminate(exc);
#else
  _Unwind_Reason_Code code = _Unwind_RaiseException((_Unwind_Exception *)exc);
  (void)code;
  seq_terminate(exc);
#endif
}

static bool isinstance(void *obj, seq_int_t type) {
  auto *info = *static_cast<codon::runtime::TypeInfo **>(obj);
  if (info->id == type)
    return true;
  if (info->n_mro > codon::runtime::MAX_LINEAR_MRO)
    return std::binary_search(info->sorted_mro, info->sorted_mro + info->n_mro, type);
  for (seq_int_t index = 1; index < info->n_mro; ++index)
    if (info->mro[index] == type)
      return true;
  return false;
}

#ifndef _WIN32
static uintptr_t readULEB128(const uint8_t **data) {
  uintptr_t result = 0;
  uintptr_t shift = 0;
  unsigned char byte;
  const uint8_t *p = *data;

  do {
    byte = *p++;
    result |= (byte & 0x7f) << shift;
    shift += 7;
  } while (byte & 0x80);

  *data = p;

  return result;
}

static uintptr_t readSLEB128(const uint8_t **data) {
  uintptr_t result = 0;
  uintptr_t shift = 0;
  unsigned char byte;
  const uint8_t *p = *data;

  do {
    byte = *p++;
    result |= (byte & 0x7f) << shift;
    shift += 7;
  } while (byte & 0x80);

  *data = p;

  if ((byte & 0x40) && (shift < (sizeof(result) << 3))) {
    result |= (~0 << shift);
  }

  return result;
}

static unsigned getEncodingSize(uint8_t encoding) {
  if (encoding == llvm::dwarf::DW_EH_PE_omit)
    return 0;

  switch (encoding & 0x0F) {
  case llvm::dwarf::DW_EH_PE_absptr:
    return sizeof(uintptr_t);
  case llvm::dwarf::DW_EH_PE_udata2:
    return sizeof(uint16_t);
  case llvm::dwarf::DW_EH_PE_udata4:
    return sizeof(uint32_t);
  case llvm::dwarf::DW_EH_PE_udata8:
    return sizeof(uint64_t);
  case llvm::dwarf::DW_EH_PE_sdata2:
    return sizeof(int16_t);
  case llvm::dwarf::DW_EH_PE_sdata4:
    return sizeof(int32_t);
  case llvm::dwarf::DW_EH_PE_sdata8:
    return sizeof(int64_t);
  default:
    // not supported
    abort();
  }
}

static uintptr_t readEncodedPointer(const uint8_t **data, uint8_t encoding) {
  uintptr_t result = 0;
  const uint8_t *p = *data;

  if (encoding == llvm::dwarf::DW_EH_PE_omit)
    return result;

  // first get value
  switch (encoding & 0x0F) {
  case llvm::dwarf::DW_EH_PE_absptr:
    result = ReadType<uintptr_t>(p);
    break;
  case llvm::dwarf::DW_EH_PE_uleb128:
    result = readULEB128(&p);
    break;
    // Note: This case has not been tested
  case llvm::dwarf::DW_EH_PE_sleb128:
    result = readSLEB128(&p);
    break;
  case llvm::dwarf::DW_EH_PE_udata2:
    result = ReadType<uint16_t>(p);
    break;
  case llvm::dwarf::DW_EH_PE_udata4:
    result = ReadType<uint32_t>(p);
    break;
  case llvm::dwarf::DW_EH_PE_udata8:
    result = ReadType<uint64_t>(p);
    break;
  case llvm::dwarf::DW_EH_PE_sdata2:
    result = ReadType<int16_t>(p);
    break;
  case llvm::dwarf::DW_EH_PE_sdata4:
    result = ReadType<int32_t>(p);
    break;
  case llvm::dwarf::DW_EH_PE_sdata8:
    result = ReadType<int64_t>(p);
    break;
  default:
    // not supported
    abort();
  }

  // then add relative offset
  switch (encoding & 0x70) {
  case llvm::dwarf::DW_EH_PE_absptr:
    // do nothing
    break;
  case llvm::dwarf::DW_EH_PE_pcrel:
    result += (uintptr_t)(*data);
    break;
  case llvm::dwarf::DW_EH_PE_textrel:
  case llvm::dwarf::DW_EH_PE_datarel:
  case llvm::dwarf::DW_EH_PE_funcrel:
  case llvm::dwarf::DW_EH_PE_aligned:
  default:
    // not supported
    abort();
  }

  // then apply indirection
  if (encoding & llvm::dwarf::DW_EH_PE_indirect) {
    result = *((uintptr_t *)result);
  }

  *data = p;

  return result;
}

static bool handleActionValue(int64_t *resultAction, uint8_t TTypeEncoding,
                              const uint8_t *ClassInfo, uintptr_t actionEntry,
                              uint64_t exceptionClass,
                              _Unwind_Exception *exceptionObject) {
  bool ret = false;

  if (!resultAction || !exceptionObject || (exceptionClass != SEQ_EXCEPTION_CLASS))
    return ret;

  auto *excp =
      (struct CodonBaseException *)(((char *)exceptionObject) + seq_exc_offset());
  const uint8_t *actionPos = (uint8_t *)actionEntry, *tempActionPos;
  int64_t typeOffset = 0, actionOffset;

  for (int i = 0;; i++) {
    // Each emitted dwarf action corresponds to a 2 tuple of
    // type info address offset, and action offset to the next
    // emitted action.
    typeOffset = (int64_t)readSLEB128(&actionPos);
    tempActionPos = actionPos;
    actionOffset = (int64_t)readSLEB128(&tempActionPos);

    assert(typeOffset >= 0);

    // Note: A typeOffset == 0 implies that a cleanup llvm.eh.selector
    //       argument has been matched.
    if (typeOffset > 0) {
      unsigned EncSize = getEncodingSize(TTypeEncoding);
      const uint8_t *EntryP = ClassInfo - typeOffset * EncSize;
      uintptr_t P = readEncodedPointer(&EntryP, TTypeEncoding);
      auto *ThisClassInfo = reinterpret_cast<CodonBaseExceptionType *>(P);
      auto ThisClassType = ThisClassInfo->type;
      if (ThisClassType == codon::runtime::CATCH_ALL_SELECTOR ||
          ThisClassType == codon::runtime::BASE_EXCEPTION_SELECTOR ||
          isinstance(excp->obj, ThisClassType)) {
        *resultAction = ThisClassType;
        ret = true;
        break;
      }
    }

    if (!actionOffset)
      break;

    actionPos += actionOffset;
  }

  return ret;
}

static _Unwind_Reason_Code handleLsda(int version, const uint8_t *lsda,
                                      _Unwind_Action actions, uint64_t exceptionClass,
                                      _Unwind_Exception *exceptionObject,
                                      _Unwind_Context *context) {
  _Unwind_Reason_Code ret = _URC_CONTINUE_UNWIND;

  if (!lsda)
    return ret;

  // Get the current instruction pointer and offset it before next
  // instruction in the current frame which threw the exception.
  uintptr_t pc = _Unwind_GetIP(context) - 1;

  // Get beginning current frame's code (as defined by the
  // emitted dwarf code)
  uintptr_t funcStart = _Unwind_GetRegionStart(context);
  uintptr_t pcOffset = pc - funcStart;
  const uint8_t *ClassInfo = nullptr;

  // Note: See JITDwarfEmitter::EmitExceptionTable(...) for corresponding
  //       dwarf emission

  // Parse LSDA header.
  uint8_t lpStartEncoding = *lsda++;

  if (lpStartEncoding != llvm::dwarf::DW_EH_PE_omit) {
    readEncodedPointer(&lsda, lpStartEncoding);
  }

  uint8_t ttypeEncoding = *lsda++;
  uintptr_t classInfoOffset;

  if (ttypeEncoding != llvm::dwarf::DW_EH_PE_omit) {
    // Calculate type info locations in emitted dwarf code which
    // were flagged by type info arguments to llvm.eh.selector
    // intrinsic
    classInfoOffset = readULEB128(&lsda);
    ClassInfo = lsda + classInfoOffset;
  }

  // Walk call-site table looking for range that
  // includes current PC.

  uint8_t callSiteEncoding = *lsda++;
  auto callSiteTableLength = (uint32_t)readULEB128(&lsda);
  const uint8_t *callSiteTableStart = lsda;
  const uint8_t *callSiteTableEnd = callSiteTableStart + callSiteTableLength;
  const uint8_t *actionTableStart = callSiteTableEnd;
  const uint8_t *callSitePtr = callSiteTableStart;

  while (callSitePtr < callSiteTableEnd) {
    uintptr_t start = readEncodedPointer(&callSitePtr, callSiteEncoding);
    uintptr_t length = readEncodedPointer(&callSitePtr, callSiteEncoding);
    uintptr_t landingPad = readEncodedPointer(&callSitePtr, callSiteEncoding);

    // Note: Action value
    uintptr_t actionEntry = readULEB128(&callSitePtr);

    if (exceptionClass != SEQ_EXCEPTION_CLASS) {
      // We have been notified of a foreign exception being thrown,
      // and we therefore need to execute cleanup landing pads
      actionEntry = 0;
    }

    if (landingPad == 0) {
      continue; // no landing pad for this entry
    }

    if (actionEntry) {
      actionEntry += (uintptr_t)actionTableStart - 1;
    }

    bool exceptionMatched = false;

    if ((start <= pcOffset) && (pcOffset < (start + length))) {
      int64_t actionValue = 0;

      if (actionEntry) {
        exceptionMatched =
            handleActionValue(&actionValue, ttypeEncoding, ClassInfo, actionEntry,
                              exceptionClass, exceptionObject);
      }

      if (!(actions & _UA_SEARCH_PHASE)) {
        // Found landing pad for the PC.
        // Set Instruction Pointer to so we re-enter function
        // at landing pad. The landing pad is created by the
        // compiler to take two parameters in registers.
        _Unwind_SetGR(context, __builtin_eh_return_data_regno(0),
                      (uintptr_t)exceptionObject);

        // Note: this virtual register directly corresponds
        //       to the return of the llvm.eh.selector intrinsic
        if (!actionEntry || !exceptionMatched) {
          // We indicate cleanup only
          _Unwind_SetGR(context, __builtin_eh_return_data_regno(1), 0);
        } else {
          // Matched type info index of llvm.eh.selector intrinsic
          // passed here.
          _Unwind_SetGR(context, __builtin_eh_return_data_regno(1),
                        (uintptr_t)actionValue);
        }

        // To execute landing pad set here
        _Unwind_SetIP(context, funcStart + landingPad);
        ret = _URC_INSTALL_CONTEXT;
      } else if (exceptionMatched) {
        ret = _URC_HANDLER_FOUND;
      }

      break;
    }
  }

  return ret;
}

SEQ_FUNC _Unwind_Reason_Code seq_personality(int version, _Unwind_Action actions,
                                             uint64_t exceptionClass,
                                             _Unwind_Exception *exceptionObject,
                                             _Unwind_Context *context) {
  const auto *lsda = (uint8_t *)_Unwind_GetLanguageSpecificData(context);
  // The real work of the personality function is captured here
  return handleLsda(version, lsda, actions, exceptionClass, exceptionObject, context);
}
#else  // _WIN32
// Windows SEH path: the funclet catch pulls the stashed Codon exception from TLS,
// and the SEH filter matches our private exception code.
SEQ_FUNC void *seq_exc_current() { return seq_current_exc; }

SEQ_FUNC int32_t seq_exc_filter(void *info, void *frame) {
  auto *ep = (EXCEPTION_POINTERS *)info;
  (void)frame;
  if (ep && ep->ExceptionRecord && ep->ExceptionRecord->ExceptionCode == CODON_SEH_CODE)
    return 1; // EXCEPTION_EXECUTE_HANDLER
  return 0;   // EXCEPTION_CONTINUE_SEARCH
}

// Reproduce the Itanium personality's type selection for the WinEH funclet path:
// given the unwind-exception pointer and the catch clauses' type-ids (in clause
// order), return the first clause whose type the thrown object is an instance of
// (0 = no match). The catch funclet stores this as the pad's type-index field so
// Codon's existing type-id dispatch switch matches the right `except` clause.
SEQ_FUNC int32_t seq_exc_match(void *unwindExc, int32_t *ids, int32_t n) {
  if (!unwindExc)
    return 0;
  auto *base = (CodonBaseException *)((char *)unwindExc + seq_exc_offset());
  for (int32_t i = 0; i < n; i++) {
    seq_int_t t = (seq_int_t)ids[i];
    if (t == codon::runtime::CATCH_ALL_SELECTOR ||
        t == codon::runtime::BASE_EXCEPTION_SELECTOR || isinstance(base->obj, t))
      return ids[i];
  }
  return 0;
}
#endif // _WIN32

SEQ_FUNC int64_t seq_exc_offset() {
  static CodonBaseException dummy = {};
  return (int64_t)((uintptr_t)&dummy - (uintptr_t)&(dummy.unwindException));
}

std::string codon::runtime::makeBacktraceFrameString(uintptr_t pc,
                                                     const std::string &func,
                                                     const std::string &file, int line,
                                                     int col) {
  std::ostringstream buf;
  buf << "[\033[33m0x" << std::hex << pc << std::dec << "\033[0m]";
  if (!func.empty()) {
    buf << " \033[32m" << func << "\033[0m";
    if (!file.empty()) {
      buf << " at \033[36m" << file << "\033[0m";
      if (line != 0) {
        buf << ":\033[33m" << line << "\033[0m";
        if (col != 0) {
          buf << ":\033[33m" << col << "\033[0m";
        }
      }
    }
  }
  return buf.str();
}

void codon::runtime::setJITErrorCallback(
    std::function<void(const codon::runtime::JITError &)> callback) {
  jitErrorCallback = callback;
}

SEQ_FUNC void seq_set_jit_error_callback(void (*callback)(const char *, size_t,
                                                          const uintptr_t *, size_t)) {
  if (!callback) {
    codon::runtime::setJITErrorCallback({});
    return;
  }
  auto owner = std::this_thread::get_id();
  codon::runtime::setJITErrorCallback(
      [callback, owner](const codon::runtime::JITError &error) {
        auto output = error.getOutput();
        if (std::this_thread::get_id() == owner) {
          auto frames = error.getBacktrace();
          callback(output.data(), output.size(), frames.data(), frames.size());
        } else {
          fwrite(output.data(), 1, output.size(), stderr);
        }
        std::abort();
      });
}

SEQ_FUNC void seq_jit_terminate(void *exc,
                                void (*callback)(const char *, size_t,
                                                 const uintptr_t *, size_t)) {
  // Do not propagate JITError through the caller's foreign-function boundary.
  try {
    seq_terminate(exc);
  } catch (const codon::runtime::JITError &error) {
    auto output = error.getOutput();
    auto frames = error.getBacktrace();
    callback(output.data(), output.size(), frames.data(), frames.size());
  }
}
