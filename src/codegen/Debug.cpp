#include "codegen/Debug.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include <algorithm>
#include <filesystem>

namespace c30 {
namespace dw = llvm::dwarf;

DebugInfo::DebugInfo(Program &p, llvm::Module &m, const std::string &mainFile, bool optimized) : P(p), tc(p.tc), M(m), D(m) {
  m.addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
  m.addModuleFlag(llvm::Module::Max, "Dwarf Version", 4);
  std::error_code ec;
  // There is no code for CC30. Debuggers know how to show values of C.
  unit_ = D.createCompileUnit(dw::DW_LANG_C11, D.createFile(mainFile, std::filesystem::current_path(ec).string()), "c30c",
                              optimized, "", 0);
}

llvm::DIFile *DebugInfo::file(uint32_t n) {
  auto &slot = files_[n];
  if (!slot)
    slot = D.createFile(P.diag.file(n).origin.empty() ? P.diag.file(n).path : P.diag.file(n).origin, unit_->getDirectory());
  return slot;
}

unsigned DebugInfo::line(Loc l) const {
  unsigned line, col;
  P.diag.origin(l, line, col);
  return line;
}

llvm::DIType *DebugInfo::type(Type *t) {
  t = tc.shallow(t);
  auto it = types_.find(t);
  if (it != types_.end())
    return it->second;
  llvm::DIType *made = make(t);
  return types_[t] = made; // records add themselves first
}

llvm::DIType *DebugInfo::record(const std::string &name, Type *t, const std::vector<std::pair<std::string, llvm::DIType *>> &fields,
                                const std::vector<uint64_t> &offsets) {
  Layout l = tc.layout(t);
  auto *r = D.createStructType(unit_, name, nullptr, 0, l.size * 8, l.align * 8, llvm::DINode::FlagZero, nullptr, {});
  std::vector<llvm::Metadata *> ms;
  for (size_t i = 0; i < fields.size(); i++)
    ms.push_back(D.createMemberType(r, fields[i].first, nullptr, 0, fields[i].second ? fields[i].second->getSizeInBits() : 0, 0,
                                    offsets[i] * 8, llvm::DINode::FlagZero, fields[i].second));
  D.replaceArrays(r, D.getOrCreateArray(ms));
  return r;
}

llvm::DIType *DebugInfo::make(Type *t) {
  auto none = llvm::DINode::FlagZero;
  const unsigned bits = 8 * tc.pointerSize;
  std::string name = tc.str(t);
  Layout l = tc.layout(t);
  auto *bytes = D.createPointerType(D.createBasicType("char", 8, dw::DW_ATE_unsigned_char), bits);
  auto *address = D.createPointerType(nullptr, bits);
  switch (t->k) {
  case TK::Bool: return D.createBasicType(name, 8, dw::DW_ATE_boolean);
  case TK::Int: return D.createBasicType(name, t->bits, t->isSigned ? dw::DW_ATE_signed : dw::DW_ATE_unsigned);
  case TK::Float: return D.createBasicType(name, t->bits, dw::DW_ATE_float);
  case TK::String: return record(name, t, {{"data", bytes}, {"length", type(tc.usize)}}, {0, tc.pointerSize});
  case TK::Slice: return record(name, t, {{"data", D.createPointerType(type(t->elem), bits)}, {"length", type(tc.usize)}}, {0, tc.pointerSize});
  case TK::Ptr:
    return tc.isFat(t) ? record(name, t, {{"data", address}, {"functions", address}}, {0, tc.pointerSize})
                       : D.createPointerType(tc.strip(t->elem)->k == TK::Void ? nullptr : type(t->elem), bits);
  case TK::Fn: {
    std::vector<llvm::Metadata *> ts = {tc.strip(t->elem)->k == TK::Void ? nullptr : type(t->elem)};
    for (auto *a : t->args)
      ts.push_back(type(a));
    return D.createPointerType(D.createSubroutineType(D.getOrCreateTypeArray(ts)), bits);
  }
  case TK::Closure: return record(name, t, {{"code", address}, {"release", address}}, {0, 8});
  case TK::Array:
    return D.createArrayType(l.size * 8, l.align * 8, type(t->elem), D.getOrCreateArray({D.getOrCreateSubrange(0, (int64_t)t->count)}));
  case TK::Struct: case TK::Union: case TK::RawUnion: case TK::Enum: case TK::Alias: break;
  default: return D.createUnspecifiedType(name); // such as void as a value
  }

  tc.complete(t);
  auto *in = file(t->decl->loc.file);
  unsigned at = line(t->decl->loc);
  if (t->k == TK::Alias)
    return D.createTypedef(type(t->base), name, in, at, unit_);
  auto enumeration = [&](const std::string &n, Type *base, unsigned bits) {
    std::vector<llvm::Metadata *> vs;
    for (size_t i = 0; i < t->variants.size(); i++)
      vs.push_back(D.createEnumerator(t->variants[i].name, t->k == TK::Enum ? (int64_t)t->variants[i].value : (int64_t)i,
                                      !base->isSigned));
    return D.createEnumerationType(unit_, n, in, at, bits, bits, D.getOrCreateArray(vs), type(base));
  };
  if (t->k == TK::Enum)
    return enumeration(name, tc.strip(t->base), l.size * 8);

  // The identifier keeps structs apart that look the same until they have members.
  std::string id = "c30." + std::to_string(types_.size()) + "." + name;
  llvm::DICompositeType *r =
      t->k == TK::RawUnion ? D.createUnionType(unit_, name, in, at, l.size * 8, l.align * 8, none, {}, 0, id)
                           : D.createStructType(unit_, name, in, at, l.size * 8, l.align * 8, none, nullptr, {}, 0, nullptr, id);
  types_[t] = r;
  std::vector<llvm::Metadata *> ms;
  // Appends members laid out one after the other, and returns their alignment.
  auto sequence = [&](llvm::DIScope *scope, auto &items, auto field, bool packed, std::vector<llvm::Metadata *> &out) {
    uint64_t at = 0;
    for (size_t i = 0; i < items.size(); i++) {
      auto [n, ft] = field(i);
      Layout x = tc.layout(ft);
      if (!packed)
        at = (at + x.align - 1) / x.align * x.align;
      unsigned where = t->k == TK::Union ? 0 : line(t->decl->fields[i].loc);
      out.push_back(D.createMemberType(scope, n, in, where, x.size * 8, 0, at * 8, none, type(ft)));
      at += x.size;
    }
  };
  if (t->k == TK::Struct) {
    sequence(r, t->fields, [&](size_t i) { return std::pair(t->fields[i].name, t->fields[i].type); }, t->decl->attr("packed"), ms);
  } else if (t->k == TK::RawUnion) {
    for (size_t i = 0; i < t->fields.size(); i++)
      ms.push_back(D.createMemberType(r, t->fields[i].name, in, line(t->decl->fields[i].loc), tc.layout(t->fields[i].type).size * 8, 0, 0,
                                      none, type(t->fields[i].type)));
  } else { // { tag, { one struct per variant that has a payload } }
    ms.push_back(D.createMemberType(r, "tag", in, at, 32, 0, 0, none, enumeration(name + "::tag", tc.i32, 32)));
    uint64_t align = 1;
    for (auto &v : t->variants)
      for (auto *p : v.payload)
        align = std::max(align, tc.layout(p).align);
    uint64_t start = (4 + align - 1) / align * align, size = (l.size - start) * 8;
    auto *all = D.createUnionType(r, name + "::payload", in, at, size, align * 8, none, {}, 0, id + ".payload");
    std::vector<llvm::Metadata *> vs;
    for (auto &v : t->variants) {
      if (v.payload.empty())
        continue;
      auto *s = D.createStructType(all, name + "::" + v.name, in, at, size, align * 8, none, nullptr, {}, 0, nullptr, id + "." + v.name);
      std::vector<llvm::Metadata *> parts;
      sequence(s, v.payload, [&](size_t i) { return std::pair("_" + std::to_string(i), v.payload[i]); }, false, parts);
      D.replaceArrays(s, D.getOrCreateArray(parts));
      vs.push_back(D.createMemberType(all, v.name, in, at, size, 0, 0, none, s));
    }
    D.replaceArrays(all, D.getOrCreateArray(vs));
    if (!vs.empty())
      ms.push_back(D.createMemberType(r, "payload", in, at, size, 0, start * 8, none, all));
  }
  D.replaceArrays(r, D.getOrCreateArray(ms));
  return r;
}

bool DebugInfo::begin(const FnInst &f, llvm::Function *fn) {
  fn_ = nullptr;
  scopes_.clear();
  last_ = {};
  if (f.mod->isPrelude || !f.decl->body || !f.decl->loc.end)
    return false;
  std::vector<llvm::Metadata *> ts = {tc.strip(f.ret)->k == TK::Void ? nullptr : type(f.ret)};
  for (auto *p : f.params)
    if (!f.captures || (p != f.captures && !(p->k == TK::Ptr && p->elem == f.captures))) // not written in the source
      ts.push_back(type(p));
  auto flags = llvm::DISubprogram::SPFlagDefinition;
  if (fn->hasLocalLinkage())
    flags |= llvm::DISubprogram::SPFlagLocalToUnit;
  if (unit_->isOptimized())
    flags |= llvm::DISubprogram::SPFlagOptimized;
  unsigned at = line(f.decl->loc);
  // A method goes by 'Type::name', as in the source.
  std::string name = f.captures ? f.name : (f.env.self ? tc.str(f.env.self) + "::" : "") + f.decl->name;
  fn_ = D.createFunction(file(f.decl->loc.file), name, "", file(f.decl->loc.file), at,
                         D.createSubroutineType(D.getOrCreateTypeArray(ts)), at, llvm::DINode::FlagPrototyped, flags);
  fn->setSubprogram(fn_);
  body_ = f.decl->loc.to(f.decl->body->loc);

  // Every variable opens a scope that ends with its block, so that one which
  // shadows another is found in the right places.
  for (auto &v : f.body.locals)
    if (!v.name.empty() && v.to > v.from)
      scopes_.push_back({v.from, v.to, nullptr, -1});
  std::stable_sort(scopes_.begin(), scopes_.end(), [](auto &a, auto &b) { return a.from != b.from ? a.from < b.from : a.to > b.to; });
  scopes_.erase(std::unique(scopes_.begin(), scopes_.end(), [](auto &a, auto &b) { return a.from == b.from && a.to == b.to; }), scopes_.end());
  for (size_t i = 0; i < scopes_.size(); i++) {
    Scope &s = scopes_[i];
    s.parent = (int)i - 1;
    while (s.parent >= 0 && scopes_[s.parent].to < s.to)
      s.parent = scopes_[s.parent].parent;
    unsigned l, c;
    P.diag.origin({body_.file, s.from, s.from}, l, c);
    s.scope = D.createLexicalBlock(s.parent < 0 ? (llvm::DIScope *)fn_ : scopes_[s.parent].scope, fn_->getFile(), l, c);
  }
  last_ = llvm::DILocation::get(M.getContext(), at, 0, fn_);
  return true;
}

llvm::DIScope *DebugInfo::scopeAt(uint32_t pos) {
  auto it = std::upper_bound(scopes_.begin(), scopes_.end(), pos, [](uint32_t p, const Scope &s) { return p < s.from; });
  int i = (int)(it - scopes_.begin()) - 1;
  while (i >= 0 && scopes_[i].to <= pos)
    i = scopes_[i].parent;
  return i < 0 ? (llvm::DIScope *)fn_ : scopes_[i].scope;
}

llvm::DebugLoc DebugInfo::at(Loc l) {
  if (!fn_)
    return {};
  if (l.file == body_.file && l.begin >= body_.begin && l.begin < body_.end) {
    unsigned line, col;
    P.diag.origin(l, line, col);
    last_ = llvm::DILocation::get(M.getContext(), line, col, scopeAt(l.begin));
  }
  return last_;
}

void DebugInfo::variables(const FnInst &f, const std::vector<llvm::Value *> &slots, llvm::BasicBlock *at) {
  auto &b = f.body;
  for (size_t i = 1; i < b.locals.size(); i++) {
    auto &v = b.locals[i];
    if (v.name.empty() || !slots[i] || tc.shallow(v.ty)->k == TK::Error)
      continue;
    if ((int)i == b.captures) { // show each captured variable under its own name
      bool byAddress = tc.strip(v.ty)->k == TK::Ptr;
      uint64_t offset = 0;
      for (size_t n = 0; n < f.captures->fields.size(); n++) {
        auto &c = f.captures->fields[n];
        Layout l = tc.layout(c.type);
        offset = (offset + l.align - 1) / l.align * l.align;
        bool byRef = n < b.capturedByRef.size() && b.capturedByRef[n];
        std::vector<uint64_t> where;
        if (byAddress)
          where.push_back(dw::DW_OP_deref);
        where.insert(where.end(), {dw::DW_OP_plus_uconst, offset});
        if (byRef)
          where.push_back(dw::DW_OP_deref);
        Type *t = byRef ? tc.strip(c.type)->elem : c.type;
        auto *d = D.createAutoVariable(fn_, c.name, fn_->getFile(), fn_->getLine(), type(t), true);
        D.insertDeclare(slots[i], d, D.createExpression(where), llvm::DILocation::get(M.getContext(), fn_->getLine(), 0, fn_), at);
        offset += l.size;
      }
      continue;
    }
    unsigned l = line(v.loc);
    llvm::DIScope *scope = v.isParam ? (llvm::DIScope *)fn_ : scopeAt(v.from);
    auto *d = v.isParam ? D.createParameterVariable(scope, v.name, i, fn_->getFile(), l, type(v.ty), true)
                        : D.createAutoVariable(scope, v.name, fn_->getFile(), l, type(v.ty), true);
    D.insertDeclare(slots[i], d, D.createExpression(), llvm::DILocation::get(M.getContext(), l, 0, scope), at);
  }
}

void DebugInfo::global(Decl *d, Type *t, llvm::GlobalVariable *g) {
  Module *m = P.ownerOf(d);
  if (m->isPrelude || m->isLegacy)
    return;
  g->addDebugInfo(D.createGlobalVariableExpression(unit_, d->name, "", file(d->nameLoc.file), line(d->nameLoc), type(t),
                                                   g->hasLocalLinkage()));
}

} // namespace c30
