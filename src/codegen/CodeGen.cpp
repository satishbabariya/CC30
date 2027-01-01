#include "codegen/CodeGen.h"
#include "codegen/Debug.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Transforms/Instrumentation/AddressSanitizer.h"
#include "llvm/Transforms/Instrumentation/ThreadSanitizer.h"
#include "llvm/TargetParser/Host.h"
#include <deque>

namespace c30 {
using namespace mir;
using llvm::Align;
using LV = llvm::Value *;
using LT = llvm::Type *;

namespace {

class CodeGen {
public:
  CodeGen(Program &p, const CodeGenOptions &o)
      : P(p), tc(p.tc), O(o), M("c30", C), ir(C), ptr_(llvm::PointerType::get(C, 0)),
        size_(llvm::Type::getIntNTy(C, 8 * p.tc.pointerSize)), pair_(llvm::StructType::get(C, {ptr_, size_})), fat_(llvm::StructType::get(C, {ptr_, ptr_})) {}

  bool run(const std::string &out) {
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86Target();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86AsmPrinter();
    LLVMInitializeAArch64TargetInfo();
    LLVMInitializeAArch64Target();
    LLVMInitializeAArch64TargetMC();
    LLVMInitializeAArch64AsmPrinter();
    LLVMInitializeARMTargetInfo();
    LLVMInitializeARMTarget();
    LLVMInitializeARMTargetMC();
    LLVMInitializeARMAsmPrinter();
    LLVMInitializeRISCVTargetInfo();
    LLVMInitializeRISCVTarget();
    LLVMInitializeRISCVTargetMC();
    LLVMInitializeRISCVAsmPrinter();
    std::string triple = O.triple.empty() ? llvm::sys::getDefaultTargetTriple() : O.triple, err;
    auto *target = llvm::TargetRegistry::lookupTarget(triple, err);
    if (!target) {
      fprintf(stderr, "error: %s\n", err.c_str());
      return false;
    }
    llvm::Triple tt(triple);
    arm_ = tt.isAArch64();
    riscv_ = tt.isRISCV64();
    arm32_ = tt.getArch() == llvm::Triple::arm;
    if (!arm_ && !riscv_ && !arm32_ && (tt.getArch() != llvm::Triple::x86_64 || tt.isOSWindows())) {
      fprintf(stderr, "error: CC30 does not know how functions are called on '%s'\n", triple.c_str());
      return false;
    }
    auto level = O.opt == '0' ? llvm::CodeGenOptLevel::None : llvm::CodeGenOptLevel::Default;
    llvm::TargetOptions options;
    if (riscv_) { // what Linux distributions are built for
      options.MCOptions.ABIName = "lp64d";
      M.addModuleFlag(llvm::Module::Error, "target-abi", llvm::MDString::get(C, "lp64d"));
    }
    std::string cpu = "generic", features;
    if (riscv_) {
      cpu = "generic-rv64";
      features = "+m,+a,+f,+d,+c";
    }
    if (arm32_) { // ARMv7 with 16 floating-point registers, or without any
      soft_ = tt.getEnvironment() == llvm::Triple::EABI;
      options.FloatABIType = soft_ ? llvm::FloatABI::Soft : llvm::FloatABI::Hard;
      features = soft_ ? "-fpregs,+soft-float" : "-d32,+vfp3d16";
    }
    std::unique_ptr<llvm::TargetMachine> tm(target->createTargetMachine(
        triple, cpu, features, options, llvm::Reloc::PIC_, {}, level));
    M.setTargetTriple(triple);
    M.setDataLayout(tm->createDataLayout());

    if (O.debug)
      dbg_ = std::make_unique<DebugInfo>(P, M, O.mainFile, O.opt != '0');
    for (auto &f : P.instances())
      if (f->usedAtRuntime && f->decl->body)
        function(f.get());
    if (separate()) // others may use them
      for (auto *m : P.order())
        for (auto &d : m->ast.decls)
          if (d->kind == Decl::Static && d->shared && !d->isExtern)
            global(d.get());
    entry();
    while (!queue_.empty()) {
      FnInst *f = queue_.front();
      queue_.pop_front();
      define(*f);
      if (queue_.empty() && onPanic_ && onPanic_->empty())
        definePanicHook();
    }
    if (dbg_)
      dbg_->finish();
    for (auto &f : M)
      if (!f.isDeclaration())
        f.setDoesNotThrow(); // or 32-bit ARM refers to functions that unwind the stack
    if (llvm::verifyModule(M, &llvm::errs())) {
      fprintf(stderr, "internal compiler error: generated invalid LLVM IR\n");
      return false;
    }
    optimize(*tm);

    std::error_code ec;
    llvm::raw_fd_ostream os(out, ec, llvm::sys::fs::OF_None);
    if (ec) {
      fprintf(stderr, "error: cannot write '%s': %s\n", out.c_str(), ec.message().c_str());
      return false;
    }
    if (O.emit == CodeGenOptions::LLVMIR) {
      M.print(os, nullptr);
      return written(os, out);
    }
    llvm::legacy::PassManager pm;
    auto ft = O.emit == CodeGenOptions::Asm ? llvm::CodeGenFileType::AssemblyFile : llvm::CodeGenFileType::ObjectFile;
    if (tm->addPassesToEmitFile(pm, os, nullptr, ft)) {
      fprintf(stderr, "error: this target cannot emit the requested file type\n");
      return false;
    }
    pm.run(M);
    return written(os, out);
  }

private:
  static bool written(llvm::raw_fd_ostream &os, const std::string &out) {
    os.flush();
    if (!os.has_error())
      return true;
    fprintf(stderr, "error: cannot write '%s': %s\n", out.c_str(), os.error().message().c_str());
    os.clear_error();
    return false;
  }

  void optimize(llvm::TargetMachine &tm) {
    llvm::PassBuilder pb(&tm);
    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cam;
    llvm::ModuleAnalysisManager mam;
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cam, mam);
    auto lv = O.opt == '1' ? llvm::OptimizationLevel::O1 : O.opt == '2' ? llvm::OptimizationLevel::O2
              : O.opt == '3' ? llvm::OptimizationLevel::O3 : llvm::OptimizationLevel::Os;
    auto mpm = O.opt == '0' ? pb.buildO0DefaultPipeline(llvm::OptimizationLevel::O0)
                            : pb.buildPerModuleDefaultPipeline(lv);
    if (O.sanitize != CodeGenOptions::None)
      for (auto &f : M)
        if (!f.isDeclaration())
          f.addFnAttr(O.sanitize == CodeGenOptions::Address ? llvm::Attribute::SanitizeAddress : llvm::Attribute::SanitizeThread);
    if (O.sanitize == CodeGenOptions::Address) {
      // Apple's runtime has the same interface, but its version check has another name.
      if (llvm::Triple(M.getTargetTriple()).isOSDarwin())
        if (auto *check = llvm::cl::getRegisteredOptions().lookup("asan-guard-against-version-mismatch"))
          static_cast<llvm::cl::opt<bool> *>(check)->setValue(false);
      mpm.addPass(llvm::AddressSanitizerPass({}));
    } else if (O.sanitize == CodeGenOptions::Thread) {
      mpm.addPass(llvm::ModuleThreadSanitizerPass());
      mpm.addPass(llvm::createModuleToFunctionPassAdaptor(llvm::ThreadSanitizerPass()));
    }
    mpm.run(M, mam);
  }

  // --- types ---

  // Aggregates live in memory and are passed by address; everything else is
  // an ordinary SSA value.
  bool isMem(Type *t) {
    t = tc.strip(t);
    return t->k == TK::Struct || t->k == TK::Union || t->k == TK::RawUnion || t->k == TK::Array || t->k == TK::Closure;
  }
  bool isVoid(Type *t) { return tc.strip(t)->k == TK::Void; }
  LT bytes(uint64_t n) { return llvm::ArrayType::get(ir.getInt8Ty(), n); }

  // Lays fields out explicitly, so that sizeof() and the generated code agree.
  llvm::StructType *sequence(const std::vector<Type *> &ts, bool packed, uint64_t total, std::vector<unsigned> *index) {
    std::vector<LT> e;
    uint64_t at = 0;
    for (auto *t : ts) {
      Layout l = tc.layout(t);
      uint64_t a = packed ? 1 : l.align, to = (at + a - 1) / a * a;
      if (to != at)
        e.push_back(bytes(to - at));
      if (index)
        index->push_back(e.size());
      e.push_back(type(t));
      at = to + l.size;
    }
    if (total > at)
      e.push_back(bytes(total - at));
    return llvm::StructType::get(C, e, true);
  }

  struct StructInfo {
    llvm::StructType *ty;
    std::vector<unsigned> index;
    bool packed;
  };
  StructInfo &structInfo(Type *t) {
    auto it = structs_.find(t);
    if (it != structs_.end())
      return it->second;
    std::vector<Type *> fs;
    for (auto &f : tc.complete(t)->fields)
      fs.push_back(f.type);
    StructInfo si;
    si.packed = t->decl->attr("packed");
    si.ty = sequence(fs, si.packed, tc.layout(t).size, &si.index);
    return structs_[t] = std::move(si);
  }
  StructInfo payloadInfo(Type *t, int variant) {
    StructInfo si;
    si.packed = false;
    si.ty = sequence(t->variants[variant].payload, false, 0, &si.index);
    return si;
  }
  uint64_t payloadOffset(Type *t) { // payload starts after the i32 tag, suitably aligned
    uint64_t a = 1;
    for (auto &v : tc.complete(t)->variants)
      for (auto *p : v.payload)
        a = std::max(a, tc.layout(p).align);
    return (4 + a - 1) / a * a;
  }

  LT type(Type *t) {
    t = tc.strip(t);
    switch (t->k) {
    case TK::Bool: return ir.getInt8Ty();
    case TK::Int: return ir.getIntNTy(t->bits);
    case TK::Float: return t->bits == 32 ? ir.getFloatTy() : ir.getDoubleTy();
    case TK::String: case TK::Slice: return pair_;
    case TK::Ptr: return tc.isFat(t) ? (LT)fat_ : ptr_;
    case TK::Fn: return ptr_;
    case TK::Array: return llvm::ArrayType::get(type(t->elem), t->count);
    case TK::Enum: return type(tc.complete(t)->base);
    case TK::Struct: return structInfo(t).ty;
    case TK::Union: case TK::RawUnion: case TK::Closure: return bytes(tc.layout(t).size);
    default: return llvm::StructType::get(C); // void as a value
    }
  }
  Align align(Type *t) { return Align(std::max<uint64_t>(1, tc.layout(t).align)); }

  struct Addr {
    LV p;
    Type *ty;
    Align a;
  };

  // --- calling convention (RFC-0012 §4.1): that of C on the target ---

  // A value in registers, as one or more pieces of it.
  struct Piece {
    LT ty;
    uint64_t offset;
  };
  struct Pass {
    enum Kind {
      Direct,  // an SSA value
      Nothing, // an empty struct
      Pieces,
      Stack,   // a copy on the stack (x86-64, 32-bit ARM)
      Copy,    // the address of a copy that belongs to the callee (AArch64, RISC-V)
      Address, // the address of a value that the callee copies; C has no such types
    } k = Direct;
    std::vector<Piece> pieces;
  };
  struct Abi {
    Pass ret;
    std::vector<Pass> args;
    llvm::FunctionType *ty;
    bool sret() const { return ret.k > Pass::Pieces; }
  };

  // x86-64: how the eightbytes of a struct are passed. False if in memory.
  enum Class : uint8_t { NoClass, Sse, SseDouble, Integer };
  bool classify(Type *t, uint64_t at, Class (&c)[2]) {
    t = tc.strip(t);
    Layout l = tc.layout(t);
    auto add = [&](Class k) { c[at / 8] = std::max(c[at / 8], k); };
    if (l.size == 0)
      return true;
    if (at % l.align)
      return false; // misaligned field of a packed struct
    switch (t->k) {
    case TK::Float:
      add(t->bits == 32 ? Sse : SseDouble);
      return true;
    case TK::String: case TK::Slice:
      c[0] = c[1] = Integer;
      return true;
    case TK::Ptr:
      add(Integer);
      if (l.size > 8)
        c[1] = Integer;
      return true;
    case TK::Array:
      for (uint64_t i = 0, n = tc.layout(t->elem).size; i < t->count; i++)
        if (!classify(t->elem, at + i * n, c))
          return false;
      return true;
    case TK::Struct: {
      bool packed = t->decl->attr("packed");
      for (auto &f : tc.complete(t)->fields) {
        Layout x = tc.layout(f.type);
        at = packed ? at : (at + x.align - 1) / x.align * x.align;
        if (!classify(f.type, at, c))
          return false;
        at += x.size;
      }
      return true;
    }
    case TK::RawUnion:
      for (auto &f : tc.complete(t)->fields)
        if (!classify(f.type, at, c))
          return false;
      return true;
    case TK::Union: {
      add(Integer);
      at += payloadOffset(t);
      for (auto &v : t->variants) {
        uint64_t to = at;
        for (auto *p : v.payload) {
          Layout x = tc.layout(p);
          to = (to + x.align - 1) / x.align * x.align;
          if (!classify(p, to, c))
            return false;
          to += x.size;
        }
      }
      return true;
    }
    default:
      add(Integer);
      return true;
    }
  }
  // AArch64: the number of members if t consists of floats of one type only.
  int floats(Type *t, Type *&base) {
    t = tc.strip(t);
    switch (t->k) {
    case TK::Float:
      if (base && base != t)
        return -1;
      base = t;
      return 1;
    case TK::Array: {
      int n = t->count ? floats(t->elem, base) : 0;
      return n < 0 || n * t->count > 4 ? -1 : n * (int)t->count;
    }
    case TK::Struct: case TK::RawUnion: {
      int n = 0;
      for (auto &f : tc.complete(t)->fields) {
        int k = floats(f.type, base);
        if (k < 0)
          return -1;
        n = t->k == TK::Struct ? n + k : std::max(n, k);
      }
      return n > 4 || (n && tc.layout(t).size != n * tc.layout(base).size) ? -1 : n;
    }
    default:
      return -1;
    }
  }
  // For arguments, AArch64 ignores alignment asked for by the struct itself.
  bool wideMember(Type *t) {
    return t->k != TK::Union && std::any_of(t->fields.begin(), t->fields.end(), [&](FieldT &f) { return tc.layout(f.type).align == 16; });
  }
  // RISC-V: the members of a struct that may use floating-point registers. That
  // is one float, two, or one and an integer. False if it has any others.
  bool members(Type *t, uint64_t at, std::vector<Piece> &out) {
    t = tc.strip(t);
    Layout l = tc.layout(t);
    if (!l.size)
      return true;
    switch (t->k) {
    case TK::RawUnion: case TK::Union: case TK::String: case TK::Slice: case TK::Closure:
      return false;
    case TK::Array:
      for (uint64_t i = 0, n = tc.layout(t->elem).size; i < t->count; i++)
        if (!members(t->elem, at + i * n, out))
          return false;
      return true;
    case TK::Struct: {
      bool packed = t->decl->attr("packed");
      for (auto &f : tc.complete(t)->fields) {
        Layout x = tc.layout(f.type);
        at = packed ? at : (at + x.align - 1) / x.align * x.align;
        if (!members(f.type, at, out))
          return false;
        at += x.size;
      }
      return true;
    }
    default:
      if (l.size > 8 || t->k == TK::Ptr || t->k == TK::Fn) // C compilers do not count pointers as integers
        return false;
      out.push_back({t->k == TK::Float ? type(t) : ir.getIntNTy(l.size * 8), at});
      return out.size() <= 2;
    }
  }
  Pass passRiscv(Type *t, bool isRet, int &ints, int &floats) {
    Pass p;
    uint64_t size = tc.layout(t).size;
    p.k = Pass::Pieces;
    if (members(t, 0, p.pieces)) { // whatever the size: '@aligned' may pad it
      int f = 0, n = p.pieces.size();
      for (auto &x : p.pieces)
        f += x.ty->isFloatingPointTy();
      if (f && (isRet || (f <= floats && n - f <= std::max(ints, 0)))) {
        floats -= f;
        ints -= n - f;
        return p;
      }
    }
    if (size > 16) {
      p.k = Pass::Copy;
      p.pieces.clear();
      ints -= !isRet;
      return p;
    }
    if (size <= 8)
      p.pieces = {{ir.getInt64Ty(), 0}};
    else if (tc.layout(t).align == 16)
      p.pieces = {{ir.getInt128Ty(), 0}};
    else
      p.pieces = {{llvm::ArrayType::get(ir.getInt64Ty(), 2), 0}};
    ints -= size <= 8 ? 1 : 2;
    return p;
  }
  // 32-bit ARM. Structs of floats have their own registers, but not with the
  // soft-float convention or in functions with '...'.
  Pass passArm32(Type *t, bool isRet, bool variadic) {
    Pass p;
    uint64_t size = tc.layout(t).size;
    Type *base = nullptr;
    p.k = Pass::Pieces;
    if (int n = variadic || soft_ ? 0 : floats(t, base); n > 0)
      p.pieces = {{llvm::ArrayType::get(type(base), n), 0}};
    else if (size > (isRet ? 4 : 64))
      p.k = Pass::Stack;
    else if (isRet)
      p.pieces = {{ir.getIntNTy(size > 2 ? 32 : size * 8), 0}};
    else if (onStack(t) == 8)
      p.pieces = {{llvm::ArrayType::get(ir.getInt64Ty(), (size + 7) / 8), 0}};
    else
      p.pieces = {{llvm::ArrayType::get(ir.getInt32Ty(), (size + 3) / 4), 0}};
    return p;
  }
  // `ints` and `sses` count the registers left on x86-64 and RISC-V.
  Pass pass(Type *t, bool isRet, int &ints, int &sses, bool variadic) {
    Pass p;
    t = tc.strip(t);
    if (t->k == TK::Void)
      return p;
    if (!isMem(t)) {
      (t->k == TK::Float && (!riscv_ || sses > 0) ? sses : ints) -= tc.layout(t).size > 8 ? 2 : 1;
      return p;
    }
    uint64_t size = tc.layout(t).size;
    if (t->k == TK::Array || t->k == TK::Closure) {
      p.k = Pass::Address;
      ints -= !isRet;
      return p;
    }
    if (!size) {
      p.k = Pass::Nothing;
      return p;
    }
    if (arm32_)
      return passArm32(t, isRet, variadic);
    if (riscv_)
      return passRiscv(t, isRet, ints, sses);
    p.k = Pass::Pieces;
    if (arm_) {
      Type *base = nullptr;
      if (int n = floats(t, base); n > 0)
        p.pieces = {{llvm::ArrayType::get(type(base), n), 0}};
      else if (size > 16)
        p.k = Pass::Copy;
      else if (isRet && size < 8)
        p.pieces = {{ir.getIntNTy(size * 8), 0}};
      else if (size <= 8)
        p.pieces = {{ir.getInt64Ty(), 0}};
      else if (isRet ? tc.layout(t).align == 16 : wideMember(t))
        p.pieces = {{ir.getInt128Ty(), 0}};
      else
        p.pieces = {{llvm::ArrayType::get(ir.getInt64Ty(), 2), 0}};
      return p;
    }
    Class c[2] = {NoClass, NoClass};
    if (size > 16 || !classify(t, 0, c)) {
      p.k = Pass::Stack;
      return p;
    }
    int i = 0, s = 0;
    for (int n = 0; n < 2; n++) {
      uint64_t rest = std::min<uint64_t>(8, size - std::min<uint64_t>(size, 8 * n));
      if (c[n] == NoClass)
        continue;
      (c[n] == Integer ? i : s)++;
      p.pieces.push_back({c[n] == Integer     ? (LT)ir.getIntNTy(rest * 8)
                          : c[n] == SseDouble ? ir.getDoubleTy()
                          : rest == 4         ? ir.getFloatTy()
                                              : (LT)llvm::FixedVectorType::get(ir.getFloatTy(), 2),
                          8ull * n});
    }
    if (!isRet && (i > std::max(ints, 0) || s > std::max(sses, 0))) { // never partly in registers
      p.k = Pass::Stack;
      p.pieces.clear();
      return p;
    }
    if (p.pieces.empty())
      p.k = Pass::Nothing; // only padding
    ints -= i;
    sses -= s;
    return p;
  }
  // `extra` are the types of arguments in place of '...'.
  Abi abi(const std::vector<Type *> &params, Type *ret, bool variadic, Type *captures = nullptr, const std::vector<Type *> &extra = {}) {
    Abi a;
    int ints = riscv_ ? 8 : 6, sses = 8, none = 0;
    a.ret = pass(ret, true, none, none, variadic);
    std::vector<LT> ps;
    if (a.sret()) {
      ps.push_back(ptr_);
      ints--;
    }
    auto add = [&](Type *t) {
      if (t == captures) // passed by code that does not know their type
        return Pass{Pass::Address, {}};
      return pass(t, false, ints, sses, variadic);
    };
    for (auto *t : params) {
      a.args.push_back(add(t));
      Pass &p = a.args.back();
      if (p.k == Pass::Pieces)
        for (auto &x : p.pieces)
          ps.push_back(x.ty);
      else if (p.k != Pass::Nothing)
        ps.push_back(p.k == Pass::Direct ? type(t) : ptr_);
    }
    for (auto *t : extra)
      a.args.push_back(add(t));
    LT r = a.ret.k == Pass::Direct && !isVoid(ret) ? type(ret) : ir.getVoidTy();
    if (a.ret.k == Pass::Pieces)
      r = a.ret.pieces.size() == 1 ? a.ret.pieces[0].ty : llvm::StructType::get(C, {a.ret.pieces[0].ty, a.ret.pieces[1].ty});
    a.ty = llvm::FunctionType::get(r, ps, variadic);
    return a;
  }
  // Marks what the types alone do not say. `F` is a function or a call.
  template <class F> void attributes(F *f, const Abi &a, const std::vector<Type *> &args, Type *ret) {
    unsigned at = 0;
    if (a.sret())
      f->addParamAttr(at++, llvm::Attribute::getWithStructRetType(C, type(ret)));
    else if (auto k = extension(ret); k != llvm::Attribute::None)
      f->addRetAttr(k);
    for (size_t i = 0; i < args.size(); i++) {
      const Pass &p = a.args[i];
      if (p.k == Pass::Stack) {
        f->addParamAttr(at, llvm::Attribute::getWithByValType(C, type(args[i])));
        f->addParamAttr(at, llvm::Attribute::getWithAlignment(C, onStack(args[i])));
      } else if (p.k == Pass::Direct) {
        if (auto k = extension(args[i]); k != llvm::Attribute::None)
          f->addParamAttr(at, k);
      }
      at += p.k == Pass::Pieces ? p.pieces.size() : p.k != Pass::Nothing;
    }
  }
  // The alignment of an argument in memory. 32-bit ARM looks at the members of
  // a struct, not at its own '@aligned', and never uses more than 8.
  Align onStack(Type *t) {
    if (!arm32_)
      return std::max(Align(8), align(t));
    t = tc.strip(t);
    uint64_t a = align(t).value();
    if (t->k == TK::Struct && t->decl->attr("aligned")) {
      a = 1;
      if (!t->decl->attr("packed"))
        for (auto &f : tc.complete(t)->fields)
          a = std::max(a, align(f.type).value());
    }
    return Align(std::clamp<uint64_t>(a, 4, 8));
  }
  // The C ABI widens small integers in registers, except on AArch64, where the
  // upper bits may be anything. Apple's variant widens them too.
  llvm::Attribute::AttrKind extension(Type *t) {
    t = tc.strip(t);
    if (arm_ && !llvm::Triple(M.getTargetTriple()).isOSDarwin())
      return llvm::Attribute::None;
    if (t->k == TK::Enum)
      t = tc.strip(tc.complete(t)->base);
    if (riscv_ && t->k == TK::Int && t->bits == 32)
      return llvm::Attribute::SExt; // unsigned or not
    if (t->k != TK::Bool && (t->k != TK::Int || t->bits >= 32))
      return llvm::Attribute::None;
    return t->k == TK::Int && t->isSigned ? llvm::Attribute::SExt : llvm::Attribute::ZExt;
  }

  // Memory for the time of one call.
  LV scratch(uint64_t size, Align a) {
    auto &entry = fn_->getEntryBlock();
    llvm::IRBuilder<> at(&entry, entry.begin());
    auto *s = at.CreateAlloca(bytes(size), nullptr);
    s->setAlignment(a);
    return s;
  }
  // The pieces may reach past the end of the value, where nothing may be read
  // or written. Then they go through a larger copy.
  uint64_t reach(const Pass &p) {
    auto &x = p.pieces.back();
    return x.offset + M.getDataLayout().getTypeStoreSize(x.ty);
  }
  void split(const Pass &p, Addr v, std::vector<LV> &out) {
    if (uint64_t n = reach(p); n > tc.layout(v.ty).size) {
      Addr wide{scratch(n, Align(16)), v.ty, Align(16)};
      copy(wide, v);
      v = wide;
    }
    for (auto &x : p.pieces)
      out.push_back(ir.CreateAlignedLoad(x.ty, part(v.p, x.offset), llvm::commonAlignment(v.a, x.offset)));
  }
  void join(const Pass &p, Addr d, llvm::function_ref<LV(unsigned)> piece) {
    Addr to = d;
    if (uint64_t n = reach(p); n > tc.layout(d.ty).size)
      to = {scratch(n, Align(16)), d.ty, Align(16)};
    for (unsigned i = 0; i < p.pieces.size(); i++)
      ir.CreateAlignedStore(piece(i), part(to.p, p.pieces[i].offset), llvm::commonAlignment(to.a, p.pieces[i].offset));
    if (to.p != d.p)
      copy(d, to);
  }

  // Calls `code`. The result goes to `d`.
  // An argument is an address if it is an aggregate, otherwise the value itself.
  void invoke(const Abi &a, LV code, const std::vector<Type *> &types, const std::vector<Addr> &values, Type *ret, Addr d, bool foreign) {
    std::vector<LV> args;
    Addr result = d;
    if (a.sret()) {
      if (foreign) // C assumes that nothing else points there
        result = {scratch(tc.layout(ret).size, align(ret)), ret, align(ret)};
      args.push_back(result.p);
    }
    for (size_t i = 0; i < types.size(); i++) {
      const Pass &p = a.args[i];
      const Addr &v = values[i];
      if (p.k == Pass::Pieces) {
        split(p, v, args);
      } else if (p.k == Pass::Copy || (p.k == Pass::Stack && v.a < onStack(types[i]))) {
        Addr own{scratch(tc.layout(types[i]).size, onStack(types[i])), types[i], onStack(types[i])};
        copy(own, v);
        args.push_back(own.p);
      } else if (p.k != Pass::Nothing) {
        args.push_back(v.p);
      }
    }
    auto *ci = ir.CreateCall(a.ty, code, args);
    attributes(ci, a, types, ret);
    if (a.sret()) {
      if (result.p != d.p)
        copy(d, result);
    } else if (a.ret.k == Pass::Pieces) {
      join(a.ret, d, [&](unsigned i) { return a.ret.pieces.size() == 1 ? (LV)ci : ir.CreateExtractValue(ci, i); });
    } else if (a.ret.k == Pass::Direct && !isVoid(ret)) {
      ir.CreateAlignedStore(ci, d.p, d.a);
    }
  }

  llvm::Function *function(FnInst *f) {
    auto &slot = fns_[f];
    if (slot)
      return slot;
    if (f->decl->isExtern)
      if (auto *old = M.getFunction(f->linkName))
        return slot = old;
    bool ext = f->decl->isExtern || (f->decl->exported && !f->mod->isPrelude);
    if (separate() && !f->decl->isExtern) // other objects may have the same generic instance
      ext = P.isShared(*f);
    Abi a = abi(f->params, f->ret, f->decl->variadic, f->captures);
    auto *fn = llvm::Function::Create(a.ty,
                                      ext ? llvm::Function::ExternalLinkage : llvm::Function::InternalLinkage, f->linkName, M);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    if (f->decl->attr("noinline"))
      fn->addFnAttr(llvm::Attribute::NoInline);
    if (f->decl->attr("inline"))
      fn->addFnAttr(llvm::Attribute::InlineHint);
    attributes(fn, a, f->params, f->ret);
    slot = fn;
    if (f->decl->body)
      queue_.push_back(f);
    return fn;
  }

  llvm::FunctionCallee libc(const char *name, LT ret, std::vector<LT> ps, bool va = false) {
    return M.getOrInsertFunction(name, llvm::FunctionType::get(ret, ps, va));
  }

  // --- constants ---

  llvm::GlobalVariable *constGlobal(llvm::Constant *c, Align a) {
    auto *g = new llvm::GlobalVariable(M, c->getType(), true, llvm::GlobalValue::PrivateLinkage, c);
    g->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    g->setAlignment(a);
    return g;
  }
  llvm::Constant *text(const std::string &s) {
    auto &slot = strings_[s];
    if (!slot)
      slot = constGlobal(llvm::ConstantDataArray::getString(C, s, true), Align(1));
    return slot;
  }

  // A constant whose LLVM type may differ from type(t) but whose bytes match.
  llvm::Constant *constant(const Value &v, Type *t) {
    t = tc.strip(t);
    auto pad = [&](uint64_t n) { return llvm::ConstantAggregateZero::get(bytes(n)); };
    auto seq = [&](const std::vector<Value> &vs, const std::vector<Type *> &ts, bool packed, uint64_t start, uint64_t total,
                   std::vector<llvm::Constant *> e) {
      uint64_t at = start;
      for (size_t i = 0; i < ts.size(); i++) {
        Layout l = tc.layout(ts[i]);
        uint64_t a = packed ? 1 : l.align, to = (at + a - 1) / a * a;
        if (to != at)
          e.push_back(pad(to - at));
        e.push_back(constant(i < vs.size() ? vs[i] : Value(), ts[i]));
        at = to + l.size;
      }
      if (total > at)
        e.push_back(pad(total - at));
      return llvm::ConstantStruct::getAnon(C, e, true);
    };
    if (v.k == Value::Undef)
      return llvm::Constant::getNullValue(type(t));
    switch (t->k) {
    case TK::Bool: case TK::Int: case TK::Enum:
      return llvm::ConstantInt::get(C, llvm::APInt(type(t)->getIntegerBitWidth(), (uint64_t)v.i));
    case TK::Float:
      return llvm::ConstantFP::get(type(t), v.f);
    case TK::String:
      return llvm::ConstantStruct::get(pair_, {text(v.s), sizeOf(v.s.size())});
    case TK::Ptr:
      if (tc.isFat(t))
        return v.k == Value::Global ? llvm::ConstantStruct::get(fat_, {global(v.global), vtable(v.type, t)}) : llvm::Constant::getNullValue(fat_);
      return v.k == Value::Global ? (llvm::Constant *)global(v.global) : llvm::ConstantPointerNull::get(ptr_);
    case TK::Fn: // null only for C
      return v.k == Value::Null ? (llvm::Constant *)llvm::ConstantPointerNull::get(ptr_) : function(v.fn);
    case TK::Array: {
      std::vector<llvm::Constant *> e;
      bool same = true;
      for (uint64_t i = 0; i < t->count; i++) {
        e.push_back(constant(i < v.elems.size() ? v.elems[i] : Value(), t->elem));
        same &= e.back()->getType() == e[0]->getType();
      }
      if (e.empty() || !same)
        return llvm::ConstantStruct::getAnon(C, e, true);
      return llvm::ConstantArray::get(llvm::ArrayType::get(e[0]->getType(), e.size()), e);
    }
    case TK::Struct: {
      std::vector<Type *> ts;
      for (auto &f : tc.complete(t)->fields)
        ts.push_back(f.type);
      return seq(v.elems, ts, t->decl->attr("packed"), 0, tc.layout(t).size, {});
    }
    case TK::Union: {
      std::vector<llvm::Constant *> head = {ir.getInt32(v.variant)};
      uint64_t start = payloadOffset(t);
      if (start > 4)
        head.push_back(pad(start - 4));
      return seq(v.elems, t->variants[v.variant].payload, false, start, tc.layout(t).size, head);
    }
    case TK::RawUnion:
      return seq(v.elems, {tc.complete(t)->fields[v.variant].type}, false, 0, tc.layout(t).size, {});
    default:
      return llvm::Constant::getNullValue(type(t));
    }
  }

  // The functions of type t for a pointer of type `fat`.
  llvm::Constant *vtable(Type *t, Type *fat) {
    Decl *protocol = tc.shallow(tc.strip(fat)->elem)->decl;
    auto &slot = vtables_[{t, protocol}];
    if (slot)
      return slot;
    std::vector<llvm::Constant *> fs;
    for (auto *f : P.vtable(t, protocol))
      fs.push_back(f ? (llvm::Constant *)function(f) : llvm::ConstantPointerNull::get(ptr_));
    auto *init = llvm::ConstantArray::get(llvm::ArrayType::get(ptr_, fs.size()), fs);
    slot = new llvm::GlobalVariable(M, init->getType(), true, llvm::GlobalValue::PrivateLinkage, init,
                                    "vtable." + tc.mangle(t) + "." + protocol->name);
    slot->setAlignment(Align(8));
    slot->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return slot;
  }

  bool separate() const { return !P.opts.interfaces.empty(); }

  llvm::GlobalVariable *global(Decl *d) {
    auto &slot = globals_[d];
    if (slot)
      return slot;
    Module *m = P.ownerOf(d);
    if (d->isExtern) {
      auto *t = P.resolveType(*d->type, {m, nullptr, PtrDefault::Required, false});
      std::string n = d->name;
      if (auto *a = d->attr("link_name"); a && !a->args.empty() && a->args[0].value->kind == Expr::Str)
        n = a->args[0].value->str;
      slot = M.getGlobalVariable(n);
      if (!slot)
        slot = new llvm::GlobalVariable(M, type(t), false, llvm::GlobalValue::ExternalLinkage, nullptr, n);
      slot->setThreadLocal(d->threadLocal);
      return slot;
    }
    auto c = P.constant(d, m);
    bool isStatic = d->kind == Decl::Static, elsewhere = isStatic && m->isInterface;
    auto *init = elsewhere ? nullptr : constant(c.first, c.second);
    std::string n = m->isPrelude ? "core" : m->name;
    bool ext = d->exported && !m->isPrelude;
    std::replace(n.begin(), n.end(), '.', '_');
    auto linkage = ext || elsewhere ? llvm::GlobalValue::ExternalLinkage : llvm::GlobalValue::InternalLinkage;
    if (separate())
      linkage = !isStatic ? llvm::GlobalValue::InternalLinkage // each object has a copy of what it uses
                : m->isPrelude ? llvm::GlobalValue::LinkOnceODRLinkage
                : elsewhere || d->shared ? llvm::GlobalValue::ExternalLinkage : llvm::GlobalValue::InternalLinkage;
    slot = new llvm::GlobalVariable(M, init ? init->getType() : type(c.second), !isStatic, linkage, init,
                                    n + (n.empty() ? "" : ext ? "_" : ".") + d->name);
    slot->setAlignment(align(c.second));
    if (dbg_ && !elsewhere)
      dbg_->global(d, c.second, slot);
    slot->setThreadLocal(d->threadLocal);
    return slot;
  }

  // --- failure paths ---

  llvm::Function *trapFn() {
    if (trap_)
      return trap_;
    auto *ft = llvm::FunctionType::get(ir.getVoidTy(), {ptr_, size_}, false);
    trap_ = llvm::Function::Create(ft, llvm::Function::InternalLinkage, "c30.trap", M);
    trap_->addFnAttr(llvm::Attribute::NoReturn);
    trap_->addFnAttr(llvm::Attribute::Cold);
    trap_->addFnAttr(llvm::Attribute::NoInline);
    llvm::IRBuilder<>::InsertPointGuard g(ir);
    ir.SetInsertPoint(llvm::BasicBlock::Create(C, "", trap_));
    ir.SetCurrentDebugLocation({});
    if (!P.opts.freestanding) {
      ir.CreateCall(libc("fflush", ir.getInt32Ty(), {ptr_}), {llvm::ConstantPointerNull::get(ptr_)});
      ir.CreateCall(libc("write", size_, {ir.getInt32Ty(), ptr_, size_}),
                    {ir.getInt32(2), trap_->getArg(0), trap_->getArg(1)});
    }
    die();
    return trap_;
  }
  // Ends the process, or only the current thread if it is not the main one.
  void stop() {
    if (P.panicHook()) {
      if (!onPanic_)
        onPanic_ = llvm::Function::Create(llvm::FunctionType::get(ir.getVoidTy(), false), llvm::Function::InternalLinkage, "c30.on_panic", M);
      ir.CreateCall(onPanic_);
    }
    if (P.opts.freestanding)
      ir.CreateIntrinsic(llvm::Intrinsic::trap, {}, {});
    else
      ir.CreateCall(libc("abort", ir.getVoidTy(), {}));
  }
  // It only has work to do if the program can start threads, which is known
  // once everything else is generated.
  void definePanicHook() {
    llvm::IRBuilder<>::InsertPointGuard g(ir);
    ir.SetInsertPoint(llvm::BasicBlock::Create(C, "", onPanic_));
    ir.SetCurrentDebugLocation({});
    if (separate() || std::any_of(fns_.begin(), fns_.end(), [](auto &x) { return x.first->mod->isPrelude && x.first->decl->name == "start"; }))
      ir.CreateCall(function(P.panicHook()));
    ir.CreateRetVoid();
  }
  void die() {
    stop();
    ir.CreateUnreachable();
  }
  // Continues only if `ok` holds.
  void check(LV ok, const std::string &msg, Loc l) {
    if (auto *c = llvm::dyn_cast<llvm::ConstantInt>(ok))
      if (c->isOne())
        return;
    auto *bad = llvm::BasicBlock::Create(C, "trap", fn_), *next = llvm::BasicBlock::Create(C, "", fn_);
    ir.CreateCondBr(ok, next, bad);
    ir.SetInsertPoint(bad);
    std::string m = "trap: " + msg + "\n  at " + P.diag.str(l) + "\n";
    ir.CreateCall(trapFn(), {text(m), sizeOf(m.size())})->setDoesNotReturn();
    ir.CreateUnreachable();
    ir.SetInsertPoint(next);
  }

  // --- function bodies ---

  void define(FnInst &f) {
    inst_ = &f;
    B = &f.body;
    fn_ = function(&f);
    ir.SetInsertPoint(llvm::BasicBlock::Create(C, "entry", fn_));
    ir.SetCurrentDebugLocation({});
    visible_ = dbg_ && dbg_->begin(f, fn_);
    slots_.clear();
    unsigned arg = 0;
    Abi how = abi(f.params, f.ret, false, f.captures);
    LV sret = how.sret() ? fn_->getArg(arg++) : nullptr;
    for (size_t i = 0; i < B->locals.size(); i++) {
      Type *t = B->locals[i].ty;
      if (i == 0 && sret) {
        slots_.push_back(sret);
        continue;
      }
      if (i && i <= (size_t)B->params && how.args[i - 1].k >= Pass::Stack && how.args[i - 1].k <= Pass::Copy &&
          (how.args[i - 1].k != Pass::Stack || onStack(t) >= align(t))) {
        slots_.push_back(nullptr); // the caller made a copy already, and it is aligned
        continue;
      }
      auto *a = ir.CreateAlloca(type(t), nullptr, B->locals[i].name);
      a->setAlignment(isMem(t) && tc.layout(t).size > 16 ? std::max(onStack(t), align(t)) : align(t));
      slots_.push_back(a);
    }
    for (unsigned i = 1; i <= B->params; i++) {
      Type *t = B->locals[i].ty;
      const Pass &p = how.args[i - 1];
      if (p.k == Pass::Nothing)
        continue;
      if (p.k == Pass::Pieces) {
        join(p, {slots_[i], t, align(t)}, [&](unsigned n) { return fn_->getArg(arg + n); });
        arg += p.pieces.size();
        continue;
      }
      LV v = fn_->getArg(arg++);
      if (!slots_[i])
        slots_[i] = v;
      else if (isMem(t))
        copy({slots_[i], t, align(t)}, {v, t, Align(1)}); // may come from a packed struct
      else
        ir.CreateAlignedStore(v, slots_[i], align(t));
    }
    if (visible_)
      dbg_->variables(f, slots_, ir.GetInsertBlock());
    // Only blocks that can run; the rest may hold half-finished code.
    std::vector<bool> live(B->blocks.size());
    std::vector<int> stack = {0};
    while (!stack.empty()) {
      int b = stack.back();
      stack.pop_back();
      if (live[b])
        continue;
      live[b] = true;
      Term &t = B->blocks[b].term;
      if (t.k == Term::Goto || t.k == Term::Br)
        stack.push_back(t.t);
      if (t.k == Term::Br || t.k == Term::Switch)
        stack.push_back(t.f);
      for (auto &c : t.cases)
        stack.push_back(c.second);
    }
    blocks_.assign(B->blocks.size(), nullptr);
    for (size_t b = 0; b < live.size(); b++)
      if (live[b])
        blocks_[b] = llvm::BasicBlock::Create(C, "bb" + std::to_string(b), fn_);
    ir.CreateBr(blocks_[0]);
    for (size_t b = 0; b < live.size(); b++) {
      if (!live[b])
        continue;
      ir.SetInsertPoint(blocks_[b]);
      for (auto &s : B->blocks[b].stmts) {
        if (visible_)
          ir.SetCurrentDebugLocation(dbg_->at(s.loc));
        inst(s);
      }
      if (visible_)
        ir.SetCurrentDebugLocation(dbg_->at(B->blocks[b].term.loc));
      term(B->blocks[b].term);
    }
  }

  void copy(Addr d, Addr s) {
    uint64_t n = tc.layout(d.ty).size;
    if (n)
      ir.CreateMemCpy(d.p, d.a, s.p, s.a, n);
  }

  // Address of a place. A slice's contents are addressed by its data pointer.
  Addr addr(const Place &p, size_t len) {
    Addr a{slots_[p.local], B->locals[p.local].ty, align(B->locals[p.local].ty)};
    if (auto *s = llvm::dyn_cast<llvm::AllocaInst>(a.p))
      a.a = s->getAlign();
    for (size_t i = 0; i < len; i++) {
      Type *t = tc.strip(a.ty);
      const Proj &x = p.proj[i];
      switch (x.k) {
      case Proj::Downcast: {
        tc.complete(t);
        StructInfo si = payloadInfo(t, x.i);
        uint64_t off = payloadOffset(t);
        Proj f = p.proj[++i]; // always followed by a field
        LV base = ir.CreateConstInBoundsGEP1_64(ir.getInt8Ty(), a.p, off);
        a.p = ir.CreateStructGEP(si.ty, base, si.index[f.i]);
        a.ty = t->variants[x.i].payload[f.i];
        a.a = std::min(a.a, align(a.ty));
        break;
      }
      case Proj::Field:
        if (t->k == TK::Slice || t->k == TK::String) {
          a.p = ir.CreateStructGEP(pair_, a.p, x.i);
          a.ty = x.i ? tc.usize : tc.ptr(t->k == TK::String ? tc.u8 : t->elem, Own::Raw, false, true);
          a.a = std::min(a.a, Align(tc.pointerSize));
        } else if (t->k == TK::RawUnion) {
          a.ty = tc.complete(t)->fields[x.i].type;
          a.a = std::min(a.a, align(a.ty));
        } else {
          StructInfo &si = structInfo(t);
          a.p = ir.CreateStructGEP(si.ty, a.p, si.index[x.i]);
          a.ty = t->fields[x.i].type;
          a.a = si.packed ? Align(1) : std::min(a.a, align(a.ty));
        }
        break;
      case Proj::Deref: {
        Type *e = t->elem;
        a.p = ir.CreateAlignedLoad(ptr_, a.p, a.a); // for slices, field 0 is the data pointer
        a.ty = t->k == TK::Slice ? tc.unsized(e) : e;
        a.a = align(e);
        break;
      }
      case Proj::Index: {
        LV idx = ir.CreateLoad(size_, slots_[x.i]);
        LV base = a.p;
        Type *e = t->k == TK::String ? tc.u8 : t->elem;
        if (t->k == TK::String || t->k == TK::Ptr)
          base = ir.CreateAlignedLoad(ptr_, a.p, a.a);
        a.p = ir.CreateInBoundsGEP(type(e), base, {idx});
        a.ty = e;
        a.a = t->k == TK::Array ? std::min(a.a, align(e)) : align(e);
        break;
      }
      }
    }
    return a;
  }
  Addr addr(const Place &p) { return addr(p, p.proj.size()); }

  // Value of a non-aggregate operand.
  LV value(const Operand &o) {
    if (o.k == Operand::Const)
      return constant(o.cv, o.ty);
    Addr a = addr(o.place);
    return ir.CreateAlignedLoad(type(a.ty), a.p, a.a);
  }
  Addr memory(const Operand &o) {
    if (o.k != Operand::Const)
      return addr(o.place);
    return {constGlobal(constant(o.cv, o.ty), align(o.ty)), o.ty, align(o.ty)};
  }
  void store(Addr d, const Operand &o) {
    if (isVoid(d.ty))
      return;
    if (isMem(d.ty))
      copy(d, memory(o));
    else
      ir.CreateAlignedStore(value(o), d.p, d.a);
  }

  llvm::ConstantInt *sizeOf(uint64_t n) { return llvm::ConstantInt::get(llvm::cast<llvm::IntegerType>(size_), n); }
  LV flag(LV i1) { return ir.CreateZExt(i1, ir.getInt8Ty()); }

  LV binary(const Rvalue &r, Loc l) {
    Type *t = tc.strip(r.a.ty), *tb = tc.strip(r.b.ty);
    LV a = value(r.a), b = value(r.b);
    const std::string &op = r.op;
    bool cmp = op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
    if (t->k == TK::String || t->k == TK::Slice) {
      LV la = ir.CreateExtractValue(a, 1), lb = ir.CreateExtractValue(b, 1);
      LV same = ir.CreateICmpEQ(la, lb);
      LV n = ir.CreateSelect(same, la, sizeOf(0));
      LV c = ir.CreateCall(libc("memcmp", ir.getInt32Ty(), {ptr_, ptr_, size_}),
                           {ir.CreateExtractValue(a, 0), ir.CreateExtractValue(b, 0), n});
      LV eq = ir.CreateAnd(same, ir.CreateICmpEQ(c, ir.getInt32(0)));
      return flag(op == "==" ? eq : ir.CreateNot(eq));
    }
    if (t->k == TK::Float) {
      if (cmp) {
        auto p = op == "==" ? llvm::CmpInst::FCMP_OEQ : op == "!=" ? llvm::CmpInst::FCMP_UNE
                 : op == "<" ? llvm::CmpInst::FCMP_OLT : op == "<=" ? llvm::CmpInst::FCMP_OLE
                 : op == ">" ? llvm::CmpInst::FCMP_OGT : llvm::CmpInst::FCMP_OGE;
        return flag(ir.CreateFCmp(p, a, b));
      }
      return op == "+" ? ir.CreateFAdd(a, b) : op == "-" ? ir.CreateFSub(a, b)
             : op == "*" ? ir.CreateFMul(a, b) : ir.CreateFDiv(a, b);
    }
    if (t->k == TK::Ptr && !cmp) {
      Type *e = t->elem;
      if (tb->k == TK::Ptr) {
        LV d = ir.CreateSub(ir.CreatePtrToInt(a, size_), ir.CreatePtrToInt(b, size_));
        return ir.CreateSDiv(d, sizeOf(std::max<uint64_t>(1, tc.layout(e).size)));
      }
      LV n = ir.CreateIntCast(b, size_, tb->isSigned);
      return ir.CreateGEP(isVoid(e) ? ir.getInt8Ty() : type(e), a, op == "-" ? ir.CreateNeg(n) : n);
    }
    if (tc.isFat(t)) {
      a = ir.CreateExtractValue(a, 0);
      b = ir.CreateExtractValue(b, 0);
    }
    bool sg = t->k == TK::Enum ? t->base->isSigned : t->isSigned;
    if (cmp) {
      auto p = op == "==" ? llvm::CmpInst::ICMP_EQ : op == "!=" ? llvm::CmpInst::ICMP_NE
               : op == "<" ? (sg ? llvm::CmpInst::ICMP_SLT : llvm::CmpInst::ICMP_ULT)
               : op == "<=" ? (sg ? llvm::CmpInst::ICMP_SLE : llvm::CmpInst::ICMP_ULE)
               : op == ">" ? (sg ? llvm::CmpInst::ICMP_SGT : llvm::CmpInst::ICMP_UGT)
                           : (sg ? llvm::CmpInst::ICMP_SGE : llvm::CmpInst::ICMP_UGE);
      return flag(ir.CreateICmp(p, a, b));
    }
    if (op == "&") return ir.CreateAnd(a, b);
    if (op == "|") return ir.CreateOr(a, b);
    if (op == "^") return ir.CreateXor(a, b);
    if (op == "<<" || op == ">>") {
      // A negative amount is a huge unsigned one.
      LV ok = tb->bits < 8 ? ir.getTrue() : ir.CreateICmpULT(b, llvm::ConstantInt::get(b->getType(), t->bits));
      check(ok, "shift amount out of range", l);
      b = ir.CreateIntCast(b, a->getType(), false);
      return op == "<<" ? ir.CreateShl(a, b) : sg ? ir.CreateAShr(a, b) : ir.CreateLShr(a, b);
    }
    LT ty = a->getType();
    if (op == "/" || op == "%") {
      check(ir.CreateICmpNE(b, llvm::ConstantInt::get(ty, 0)), "division by zero", l);
      if (!sg)
        return op == "/" ? ir.CreateUDiv(a, b) : ir.CreateURem(a, b);
      LV min = llvm::ConstantInt::get(C, llvm::APInt::getSignedMinValue(t->bits));
      LV over = ir.CreateAnd(ir.CreateICmpEQ(a, min), ir.CreateICmpEQ(b, llvm::ConstantInt::getSigned(ty, -1)));
      if (r.overflow == Overflow::Trap)
        check(ir.CreateNot(over), "integer overflow", l);
      LV d = ir.CreateSelect(over, llvm::ConstantInt::get(ty, 1), b);
      LV q = op == "/" ? ir.CreateSDiv(a, d) : ir.CreateSRem(a, d);
      if (r.overflow == Overflow::Saturate && op == "/")
        q = ir.CreateSelect(over, llvm::ConstantInt::get(C, llvm::APInt::getSignedMaxValue(t->bits)), q);
      return q;
    }
    using I = llvm::Intrinsic::ID;
    if (r.overflow == Overflow::Saturate) {
      if (op == "*") {
        I id = sg ? llvm::Intrinsic::smul_fix_sat : llvm::Intrinsic::umul_fix_sat;
        return ir.CreateIntrinsic(id, {ty}, {a, b, ir.getInt32(0)});
      }
      I id = op == "+" ? (sg ? llvm::Intrinsic::sadd_sat : llvm::Intrinsic::uadd_sat)
                       : (sg ? llvm::Intrinsic::ssub_sat : llvm::Intrinsic::usub_sat);
      return ir.CreateIntrinsic(id, {ty}, {a, b});
    }
    if (sg && r.overflow == Overflow::Trap) {
      I id = op == "+" ? llvm::Intrinsic::sadd_with_overflow
             : op == "-" ? llvm::Intrinsic::ssub_with_overflow : llvm::Intrinsic::smul_with_overflow;
      LV v = ir.CreateIntrinsic(id, {ty}, {a, b});
      LV res = ir.CreateExtractValue(v, 0);
      check(ir.CreateNot(ir.CreateExtractValue(v, 1)), "integer overflow", l);
      return res;
    }
    return op == "+" ? ir.CreateAdd(a, b) : op == "-" ? ir.CreateSub(a, b) : ir.CreateMul(a, b);
  }

  LV cast(const Rvalue &r, Loc l) {
    Type *f = tc.strip(r.a.ty), *t = tc.strip(r.ty);
    LV v = value(r.a);
    LT to = type(t);
    switch (r.cast) {
    case CastK::ToNullable: case CastK::ToNonNull:
      return v;
    case CastK::ArrayToSlice: {
      LV s = llvm::ConstantStruct::get(pair_, {llvm::ConstantPointerNull::get(ptr_), sizeOf(tc.strip(f->elem)->count)});
      return ir.CreateInsertValue(s, v, 0);
    }
    case CastK::Dynamic:
      return ir.CreateInsertValue(llvm::ConstantStruct::get(fat_, {llvm::ConstantPointerNull::get(ptr_), vtable(tc.shallow(f->elem), t)}), v, 0);
    case CastK::Ptr:
      if (tc.isFat(f) && !tc.isFat(t))
        v = ir.CreateExtractValue(v, 0);
      if (f->k == TK::Int)
        return ir.CreateIntToPtr(v, to);
      if (t->k == TK::Int)
        return ir.CreatePtrToInt(v, to);
      return v;
    case CastK::Bits:
      return ir.CreateBitCast(v, to);
    case CastK::ToEnum: {
      tc.complete(t);
      LV ok = ir.getFalse();
      LV wide = ir.CreateIntCast(v, ir.getIntNTy(128), f->isSigned);
      for (auto &x : t->variants) {
        llvm::APInt c(128, (uint64_t)x.value, true);
        if (x.value >= 0)
          c = llvm::APInt(128, (uint64_t)x.value, false);
        ok = ir.CreateOr(ok, ir.CreateICmpEQ(wide, llvm::ConstantInt::get(C, c)));
      }
      check(ok, "invalid value for enum " + tc.str(t), l);
      return ir.CreateIntCast(v, to, f->isSigned);
    }
    case CastK::Numeric: case CastK::Closure:
      break;
    }
    if (f->k == TK::Enum)
      f = tc.strip(f->base);
    bool ff = f->k == TK::Float, tf = t->k == TK::Float;
    if (ff && tf)
      return ir.CreateFPCast(v, to);
    if (ff)
      return ir.CreateIntrinsic(t->isSigned ? llvm::Intrinsic::fptosi_sat : llvm::Intrinsic::fptoui_sat,
                                {to, v->getType()}, {v});
    if (tf)
      return f->isSigned ? ir.CreateSIToFP(v, to) : ir.CreateUIToFP(v, to);
    return ir.CreateIntCast(v, to, f->isSigned);
  }

  LV part(LV p, uint64_t offset) { return ir.CreateConstInBoundsGEP1_64(ir.getInt8Ty(), p, offset); }

  void aggregate(Addr d, const Rvalue &r) {
    Type *t = tc.strip(r.ty);
    if (t->k == TK::Slice) {
      LV v = ir.CreateInsertValue(llvm::PoisonValue::get(pair_), value(r.ops[0]), 0);
      ir.CreateAlignedStore(ir.CreateInsertValue(v, value(r.ops[1]), 1), d.p, d.a);
      return;
    }
    if (t->k == TK::Array) {
      Type *e = t->elem;
      Align ea = std::min(d.a, align(e));
      auto at = [&](LV i) { return Addr{ir.CreateInBoundsGEP(type(e), d.p, {i}), e, ea}; };
      if (r.ops.size() == t->count) {
        for (size_t i = 0; i < r.ops.size(); i++)
          store(at(ir.getInt64(i)), r.ops[i]);
        return;
      }
      if (r.ops[0].k == Operand::Const && !isMem(e) && constant(r.ops[0].cv, e)->isNullValue()) {
        ir.CreateMemSet(d.p, ir.getInt8(0), tc.layout(t).size, d.a);
        return;
      }
      if (!t->count)
        return;
      auto *pre = ir.GetInsertBlock();
      auto *loop = llvm::BasicBlock::Create(C, "fill", fn_), *done = llvm::BasicBlock::Create(C, "", fn_);
      ir.CreateBr(loop);
      ir.SetInsertPoint(loop);
      auto *i = ir.CreatePHI(ir.getInt64Ty(), 2);
      i->addIncoming(ir.getInt64(0), pre);
      store(at(i), r.ops[0]);
      LV n = ir.CreateAdd(i, ir.getInt64(1));
      i->addIncoming(n, ir.GetInsertBlock());
      ir.CreateCondBr(ir.CreateICmpULT(n, ir.getInt64(t->count)), loop, done);
      ir.SetInsertPoint(done);
      return;
    }
    if (t->k == TK::Closure) { // { code, release, captures }
      ir.CreateAlignedStore(function(r.fn), d.p, d.a);
      LV rel = r.fn->release ? (LV)function(r.fn->release) : llvm::ConstantPointerNull::get(ptr_);
      ir.CreateAlignedStore(rel, part(d.p, 8), d.a);
      LV env = part(d.p, kCaptureOffset);
      StructInfo &si = structInfo(r.fn->captures);
      for (size_t i = 0; i < r.ops.size(); i++) {
        Type *ft = r.fn->captures->fields[i].type;
        store({ir.CreateStructGEP(si.ty, env, si.index[i]), ft, std::min(d.a, align(ft))}, r.ops[i]);
      }
      return;
    }
    if (t->k == TK::Union) {
      ir.CreateAlignedStore(ir.getInt32(r.variant), d.p, d.a);
      StructInfo si = payloadInfo(tc.complete(t), r.variant);
      LV base = ir.CreateConstInBoundsGEP1_64(ir.getInt8Ty(), d.p, payloadOffset(t));
      for (size_t i = 0; i < r.ops.size(); i++) {
        Type *pt = t->variants[r.variant].payload[i];
        store({ir.CreateStructGEP(si.ty, base, si.index[i]), pt, std::min(d.a, align(pt))}, r.ops[i]);
      }
      return;
    }
    if (t->k == TK::RawUnion) {
      Type *ft = tc.complete(t)->fields[r.variant].type;
      store({d.p, ft, std::min(d.a, align(ft))}, r.ops[0]);
      return;
    }
    StructInfo &si = structInfo(t);
    for (size_t i = 0; i < r.ops.size(); i++) {
      Type *ft = t->fields[i].type;
      store({ir.CreateStructGEP(si.ty, d.p, si.index[i]), ft, si.packed ? Align(1) : std::min(d.a, align(ft))}, r.ops[i]);
    }
  }

  void assign(const Inst &s) {
    const Rvalue &r = s.rv;
    // The aggregate may read what it overwrites (`p = P{.x = p.y, ...}`), but
    // lowering always builds it in a fresh temporary first.
    if (r.k == Rvalue::Use) {
      Addr d = addr(s.dest);
      return store(d, r.a);
    }
    if (r.k == Rvalue::Agg)
      return aggregate(addr(s.dest), r);
    if (r.k == Rvalue::Cast && r.cast == CastK::Closure)
      return store(addr(s.dest), r.a);
    if (r.k == Rvalue::Ref && r.lend)
      return copy(addr(s.dest), addr(r.place));
    LV v = nullptr;
    switch (r.k) {
    case Rvalue::Bin: v = binary(r, s.loc); break;
    case Rvalue::Un: {
      LV a = value(r.a);
      Type *t = tc.strip(r.ty);
      if (r.op == "~")
        v = ir.CreateNot(a);
      else if (t->k == TK::Float)
        v = ir.CreateFNeg(a);
      else {
        LV min = llvm::ConstantInt::get(C, llvm::APInt::getSignedMinValue(t->bits));
        if (r.overflow == Overflow::Trap)
          check(ir.CreateICmpNE(a, min), "integer overflow", s.loc);
        v = ir.CreateNeg(a);
        if (r.overflow == Overflow::Saturate)
          v = ir.CreateSelect(ir.CreateICmpEQ(a, min), llvm::ConstantInt::get(C, llvm::APInt::getSignedMaxValue(t->bits)), v);
      }
      break;
    }
    case Rvalue::Cast: v = cast(r, s.loc); break;
    case Rvalue::Ref:
      if (!r.place.proj.empty() && r.place.proj.back().k == Proj::Deref) { // &*p: the pointer or slice itself
        Addr a = addr(r.place, r.place.proj.size() - 1);
        v = ir.CreateAlignedLoad(type(a.ty), a.p, a.a);
      } else {
        v = addr(r.place).p;
      }
      break;
    case Rvalue::RefRange: {
      Addr a = addr(r.place);
      LV base = a.p, lo = value(r.a), hi = value(r.b);
      Type *t = tc.strip(a.ty), *e = t->k == TK::String ? tc.u8 : t->elem;
      if (t->k == TK::String)
        base = ir.CreateAlignedLoad(ptr_, a.p, a.a);
      v = ir.CreateInsertValue(llvm::PoisonValue::get(pair_), ir.CreateInBoundsGEP(type(e), base, {lo}), 0);
      v = ir.CreateInsertValue(v, ir.CreateSub(hi, lo), 1);
      break;
    }
    case Rvalue::Discr: {
      Addr a = addr(r.place);
      v = ir.CreateAlignedLoad(type(r.ty), a.p, std::min(a.a, align(r.ty)));
      break;
    }
    default: break;
    }
    Addr d = addr(s.dest);
    ir.CreateAlignedStore(v, d.p, d.a);
  }

  // Completes a checked format string with sizes taken from the arguments.
  LV format(const Inst &s, std::string prefix, std::string suffix, std::vector<LV> args, const char *callee) {
    std::string f = prefix;
    size_t n = 0;
    for (size_t i = 0; i < s.msg.size(); i++) {
      if (s.msg[i] != '\1') {
        f += s.msg[i];
        continue;
      }
      char c = s.msg[++i];
      if (c == '\1') { // the byte itself
        f += c;
        continue;
      }
      const Operand &o = s.args[n++];
      Type *t = tc.strip(o.ty);
      LV v = value(o);
      if (t->k == TK::Enum)
        t = tc.strip(t->base);
      if (c == 's') {
        // An explicit precision can only shorten the text.
        size_t pct = f.rfind('%'), dot = f.find('.', pct);
        uint64_t most = INT32_MAX;
        if (dot != std::string::npos) {
          most = std::min<uint64_t>(most, strtoull(f.c_str() + dot + 1, nullptr, 10));
          f.erase(dot);
        }
        auto width = [&](LV n) { return ir.CreateTrunc(ir.CreateBinaryIntrinsic(llvm::Intrinsic::umin, n, sizeOf(most)), ir.getInt32Ty()); };
        f += ".*s";
        if (t->k == TK::Bool) {
          LV on = ir.CreateICmpNE(v, ir.getInt8(0));
          args.push_back(width(ir.CreateSelect(on, sizeOf(4), sizeOf(5))));
          args.push_back(ir.CreateSelect(on, text("true"), text("false")));
        } else if (t->k == TK::Ptr) { // ends at the first zero byte
          args.push_back(ir.getInt32(most));
          args.push_back(v);
        } else {
          args.push_back(width(ir.CreateExtractValue(v, 1)));
          args.push_back(ir.CreateExtractValue(v, 0));
        }
      } else if (t->k == TK::Float) {
        f += c;
        args.push_back(ir.CreateFPExt(v, ir.getDoubleTy()));
      } else if (t->k == TK::Ptr) {
        f += c;
        args.push_back(tc.isFat(t) ? ir.CreateExtractValue(v, 0) : v);
      } else {
        bool dec = c == 'd' || c == 'i' || c == 'u';
        if (dec)
          c = t->isSigned ? 'd' : 'u';
        if (c == 'c')
          v = ir.CreateIntCast(v, ir.getInt32Ty(), false);
        else if (t->k == TK::Bool || t->bits < 32)
          v = ir.CreateIntCast(v, ir.getInt32Ty(), dec && t->isSigned);
        else if (t->bits == 64)
          f += "ll";
        f += c;
        args.push_back(v);
      }
    }
    f += suffix;
    size_t first = std::string(callee) != "printf"; // arguments in front of the format
    std::vector<LT> fixed(first + 1, ptr_);
    if (std::string(callee) == "dprintf")
      fixed[0] = ir.getInt32Ty();
    args.insert(args.begin() + first, text(f));
    return ir.CreateCall(libc(callee, ir.getInt32Ty(), fixed, true), args);
  }

  void atomic(const Inst &s) {
    static const llvm::AtomicOrdering orders[] = {llvm::AtomicOrdering::Monotonic, llvm::AtomicOrdering::Acquire,
                                                  llvm::AtomicOrdering::Release, llvm::AtomicOrdering::AcquireRelease,
                                                  llvm::AtomicOrdering::SequentiallyConsistent};
    auto order = orders[s.callee.order];
    Type *at = tc.shallow(tc.strip(s.args[0].ty)->elem), *t = at->args[0];
    Align al(tc.layout(t).size);
    LV p = value(s.args[0]), r;
    if (s.msg == "load") {
      auto *l = ir.CreateAlignedLoad(type(t), p, al);
      l->setAtomic(order);
      r = l;
    } else if (s.msg == "store") {
      ir.CreateAlignedStore(value(s.args[1]), p, al)->setAtomic(order);
      return;
    } else if (s.msg == "compare_exchange") {
      auto *x = ir.CreateAtomicCmpXchg(p, value(s.args[1]), value(s.args[2]), al, order,
                                       llvm::AtomicCmpXchgInst::getStrongestFailureOrdering(order));
      r = ir.CreateExtractValue(x, 0);
    } else {
      static const std::map<std::string, llvm::AtomicRMWInst::BinOp> ops = {
          {"exchange", llvm::AtomicRMWInst::Xchg}, {"fetch_add", llvm::AtomicRMWInst::Add}, {"fetch_sub", llvm::AtomicRMWInst::Sub},
          {"fetch_and", llvm::AtomicRMWInst::And}, {"fetch_or", llvm::AtomicRMWInst::Or},   {"fetch_xor", llvm::AtomicRMWInst::Xor}};
      r = ir.CreateAtomicRMW(ops.at(s.msg), p, value(s.args[1]), al, order);
    }
    Addr d = addr(s.dest);
    ir.CreateAlignedStore(r, d.p, d.a);
  }

  void call(const Inst &s) {
    auto &c = s.callee;
    if (c.k == Callee::Printf) {
      if (isVoid(B->locals[s.dest.local].ty))
        return (void)format(s, "", "", {}, "printf");
      llvm::IRBuilder<> entry(&fn_->getEntryBlock(), fn_->getEntryBlock().begin());
      LV text = entry.CreateAlloca(ptr_), none = llvm::ConstantPointerNull::get(ptr_);
      LV n = format(s, "", "", {text}, "asprintf"), ok = ir.CreateICmpSGE(n, ir.getInt32(0));
      LV r = ir.CreateInsertValue(llvm::PoisonValue::get(pair_), ir.CreateSelect(ok, ir.CreateLoad(ptr_, text), none), 0);
      Addr d = addr(s.dest);
      ir.CreateAlignedStore(ir.CreateInsertValue(r, ir.CreateSelect(ok, ir.CreateZExt(n, size_), sizeOf(0)), 1), d.p, d.a);
      return;
    }
    if (c.k == Callee::Panic) {
      if (P.opts.freestanding) {
        ir.CreateIntrinsic(llvm::Intrinsic::trap, {}, {});
      } else {
        ir.CreateCall(libc("fflush", ir.getInt32Ty(), {ptr_}), {llvm::ConstantPointerNull::get(ptr_)});
        std::string where = P.diag.str(s.loc), esc;
        for (char ch : where)
          esc += ch == '%' ? std::string("%%") : std::string(1, ch);
        format(s, "panic: ", "\n  at " + esc + "\n", {ir.getInt32(2)}, "dprintf");
        stop();
      }
      return;
    }
    if (c.k == Callee::Atomic)
      return atomic(s);
    if (c.k == Callee::StaticAssert)
      return;
    if (c.k == Callee::Release) {
      LV p = memory(c.ptr).p, rel = ir.CreateAlignedLoad(ptr_, part(p, 8), Align(8));
      auto *yes = llvm::BasicBlock::Create(C, "", fn_), *done = llvm::BasicBlock::Create(C, "", fn_);
      ir.CreateCondBr(ir.CreateIsNotNull(rel), yes, done);
      ir.SetInsertPoint(yes);
      ir.CreateCall(llvm::FunctionType::get(ir.getVoidTy(), {ptr_}, false), rel, {part(p, kCaptureOffset)});
      ir.CreateBr(done);
      ir.SetInsertPoint(done);
      return;
    }
    Type *ret = B->locals[s.dest.local].ty;
    std::vector<Type *> params;
    if (c.k == Callee::Fn)
      params = c.inst->params;
    std::vector<Addr> args;
    Addr d = addr(s.dest);
    std::vector<Type *> types, extra;
    for (size_t i = 0; i < s.args.size(); i++) {
      Type *t = s.args[i].ty;
      types.push_back(t);
      if (c.k == Callee::Fn && i >= params.size())
        extra.push_back(t);
      if (!isMem(t)) {
        LV v = value(s.args[i]);
        if (c.k == Callee::Fn && i >= params.size()) { // C's default promotions
          Type *u = tc.strip(t);
          if (u->k == TK::Float)
            v = ir.CreateFPExt(v, ir.getDoubleTy());
          else if (v->getType()->isIntegerTy() && v->getType()->getIntegerBitWidth() < 32)
            v = ir.CreateIntCast(v, ir.getInt32Ty(), u->k == TK::Int && u->isSigned);
        }
        args.push_back({v, t, align(t)});
        continue;
      }
      args.push_back(memory(s.args[i]));
    }
    if (c.k == Callee::Fn && Program::isDynamic(*c.inst)) {
      auto &all = c.impl->members;
      size_t slot = std::find_if(all.begin(), all.end(), [&](DeclP &m) { return m.get() == c.decl; }) - all.begin();
      LV fat = args[0].p;
      LV code = ir.CreateAlignedLoad(ptr_, part(ir.CreateExtractValue(fat, 1), tc.pointerSize * slot), Align(tc.pointerSize));
      types[0] = tc.ptr(tc.voidT, Own::Raw, false, true);
      args[0] = {ir.CreateExtractValue(fat, 0), types[0], Align(tc.pointerSize)};
      invoke(abi(types, ret, false), code, types, args, ret, d, false);
    } else if (c.k == Callee::Fn) {
      // By this declaration's own type: two modules may declare one C function differently.
      Abi a = abi(params, ret, c.inst->decl->variadic, c.inst->captures, extra);
      invoke(a, function(c.inst), types, args, ret, d, c.inst->decl->isExtern);
    } else if (c.k == Callee::Closure) {
      Type *ct = tc.strip(c.ptr.ty);
      LV p;
      if (ct->k == TK::Ptr) {
        p = value(c.ptr);
        ct = tc.strip(ct->elem);
      } else {
        p = memory(c.ptr).p;
      }
      std::vector<Type *> ps = ct->args;
      ps.push_back(tc.ptr(tc.voidT, Own::Raw, false, true));
      types.push_back(ps.back());
      args.push_back({part(p, kCaptureOffset), types.back(), Align(8)});
      invoke(abi(ps, ct->elem, false), ir.CreateAlignedLoad(ptr_, p, Align(8)), types, args, ret, d, false);
    } else {
      Type *ft = tc.strip(c.ptr.ty);
      invoke(abi(ft->args, ft->elem, false), value(c.ptr), types, args, ret, d, true);
    }
  }

  void inst(const Inst &s) {
    switch (s.k) {
    case Inst::Assign: return assign(s);
    case Inst::Call: return call(s);
    case Inst::Dead: case Inst::Live: return;
    case Inst::Zero: {
      Addr d = addr(s.dest);
      ir.CreateMemSet(d.p, ir.getInt8(0), tc.layout(d.ty).size, d.a);
      return;
    }
    case Inst::Assert:
      return check(ir.CreateICmpNE(value(s.args[0]), ir.getInt8(0)), s.msg, s.loc);
    }
  }

  void term(const Term &t) {
    switch (t.k) {
    case Term::Goto:
      ir.CreateBr(blocks_[t.t]);
      break;
    case Term::Br:
      ir.CreateCondBr(ir.CreateICmpNE(value(t.cond), ir.getInt8(0)), blocks_[t.t], blocks_[t.f]);
      break;
    case Term::Switch: {
      LV v = value(t.cond);
      auto *sw = ir.CreateSwitch(v, blocks_[t.f], t.cases.size());
      for (auto &c : t.cases)
        sw->addCase(llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(v->getType(), c.first, true)), blocks_[c.second]);
      break;
    }
    case Term::Return:
      if (int ints = 0, sses = 0; isMem(inst_->ret)) {
        Pass p = pass(inst_->ret, true, ints, sses, false);
        if (p.k != Pass::Pieces) {
          ir.CreateRetVoid();
          break;
        }
        std::vector<LV> v;
        split(p, {slots_[0], inst_->ret, align(inst_->ret)}, v);
        if (v.size() == 1)
          ir.CreateRet(v[0]);
        else
          ir.CreateAggregateRet(v.data(), v.size());
      } else if (isVoid(inst_->ret))
        ir.CreateRetVoid();
      else
        ir.CreateRet(ir.CreateAlignedLoad(type(inst_->ret), slots_[0], align(inst_->ret)));
      break;
    default:
      ir.CreateUnreachable();
    }
  }

  // --- program entry ---

  void entry() {
    if (!O.wantMain || P.opts.freestanding)
      return;
    auto *i32 = ir.getInt32Ty();
    auto *m = llvm::Function::Create(llvm::FunctionType::get(i32, {i32, ptr_}, false), llvm::Function::ExternalLinkage, "main", M);
    m->addFnAttr(llvm::Attribute::NoUnwind);
    ir.SetInsertPoint(llvm::BasicBlock::Create(C, "", m));
    for (auto &i : P.inits()) // already in dependency order
      ir.CreateCall(function(i.second));
    if (O.testMain) {
      LV arg = ir.CreateLoad(ptr_, ir.CreateConstGEP1_32(ptr_, m->getArg(1), 1));
      LV n = ir.CreateCall(libc("atoi", i32, {ptr_}), {arg});
      auto *none = llvm::BasicBlock::Create(C, "", m);
      auto *sw = ir.CreateSwitch(n, none);
      int k = 0;
      for (auto *t : P.tests()) {
        auto *b = llvm::BasicBlock::Create(C, "", m);
        sw->addCase(ir.getInt32(k++), b);
        ir.SetInsertPoint(b);
        ir.CreateCall(function(t));
        ir.CreateRet(ir.getInt32(0));
      }
      ir.SetInsertPoint(none);
      ir.CreateRet(ir.getInt32(2));
      return;
    }
    FnInst *u = P.mainFn();
    if (isMem(u->ret)) { // Result: the error becomes a failing exit status
      auto *a = ir.CreateAlloca(type(u->ret));
      a->setAlignment(align(u->ret));
      fn_ = m;
      invoke(abi({}, u->ret, false), function(u), {}, {}, u->ret, {a, u->ret, align(u->ret)}, false);
      LV tag = ir.CreateLoad(i32, a);
      ir.CreateRet(ir.CreateSelect(ir.CreateICmpEQ(tag, ir.getInt32(0)), ir.getInt32(0), ir.getInt32(1)));
    } else {
      LV r = ir.CreateCall(function(u));
      ir.CreateRet(isVoid(u->ret) ? ir.getInt32(0) : r);
    }
  }

  Program &P;
  TypeCtx &tc;
  const CodeGenOptions &O;
  llvm::LLVMContext C;
  llvm::Module M;
  llvm::IRBuilder<> ir;
  bool arm_ = false, riscv_ = false, arm32_ = false, soft_ = false;
  llvm::PointerType *ptr_;
  LT size_;                // usize
  llvm::StructType *pair_; // string and array<T>: { data, length }
  llvm::StructType *fat_;  // pointer to a @dynamic protocol: { address, functions }
  std::unique_ptr<DebugInfo> dbg_;
  llvm::Function *trap_ = nullptr, *onPanic_ = nullptr;
  std::map<Type *, StructInfo> structs_;
  std::map<FnInst *, llvm::Function *> fns_;
  std::map<Decl *, llvm::GlobalVariable *> globals_;
  std::map<std::pair<Type *, Decl *>, llvm::GlobalVariable *> vtables_;
  std::map<std::string, llvm::Constant *> strings_;
  std::deque<FnInst *> queue_;
  // current function
  FnInst *inst_ = nullptr;
  Body *B = nullptr;
  llvm::Function *fn_ = nullptr;
  bool visible_ = false; // to debuggers
  std::vector<LV> slots_;
  std::vector<llvm::BasicBlock *> blocks_;
};

} // namespace

bool generate(Program &p, const CodeGenOptions &o, const std::string &out) { return CodeGen(p, o).run(out); }

} // namespace c30
