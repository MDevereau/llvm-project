#ifndef LLVM_TRANSFORMS_ARRAY_REMAPPING_H
#define LLVM_TRANSFORMS_ARRAY_REMAPPING_H

#include <cstdint>
#include <functional>
#include <optional>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Value.h"

namespace llvm {

class AAResults;
class LoopInfo;
class MemorySSA;
class ScalarEvolution;
class SCEVAddRecExpr;
class StoreInst;
class LoadInst;
class Instruction;
class GlobalVariable;

enum class PointerStoreKind { Null, Allocation, AliasTransfer, Sibling };

struct PointerStoreRecord {
  const StoreInst *Store{};
  PointerStoreKind Kind{PointerStoreKind::Null};
  std::int64_t Offset{};
};

struct AllocationInfo {
  Instruction *Allocation;
  std::uint64_t Size{};
  std::uint64_t StrideGCD{};
  std::uint64_t MaxElementBytes{};

  std::optional<std::int64_t> InternalOffset{};
  const AllocationInfo *Sibling{};

  AllocationInfo(Instruction &A, std::size_t S) : Allocation{&A}, Size{S} {}
};

struct AccessInfo {
  // Direct calls that need to be exposed before checking a common layout.
  SmallSetVector<CallInst *, 4> InlineCalls;
  // A trial body will replace this caller. Ignore its superseded slot uses,
  // while keeping the real globals visible to alias analysis and MemorySSA.
  const Function *ReplacedCaller = nullptr;
  MapVector<const SCEVAddRecExpr *, SmallVector<Instruction *>> Groups;
  SmallVector<Instruction *, 16> NonInnerAccesses;
  SmallVector<Instruction *, 16> InnerLoopInvariantAccesses;
  SmallSet<const GlobalVariable *, 2> GlobalAliases;
  SmallVector<PointerStoreRecord, 8> PointerStores;
  SmallPtrSet<const LoadInst *, 8> GlobalAliasAccessLoads;
  // Element sizes chosen from a common layout, after examining all accesses.
  DenseMap<Instruction *, std::uint64_t> ElementBytes;
};

using AllocMap = DenseMap<const Instruction *, AllocationInfo *>;

class ArrayRemappingPass : public OptionalPassInfoMixin<ArrayRemappingPass> {
public:
  std::function<ScalarEvolution &(Function &)> GetSE;
  std::function<LoopInfo &(Function &)> GetLI;
  std::function<MemorySSA &(Function &)> GetMSSA;
  std::function<AAResults &(Function &)> GetAA;

  AllocMap Allocations;

  bool shouldRemapAllocation(AllocationInfo &AI, AccessInfo &Acc,
                             const DataLayout &DL);

  bool checkUsersOfAllocation(AllocationInfo &AI, AccessInfo &Acc);

  bool checkStoreOfPointerValue(AllocationInfo &AI, AccessInfo &Acc,
                                StoreInst &SI,
                                SmallVectorImpl<Value *> &Worklist);

  bool checkLoadStoreToPointer(AllocationInfo &AI, AccessInfo &Acc,
                               Instruction &I);

  bool validateGlobalAliasLoads(AllocationInfo &AI, AccessInfo &Acc);

  bool runThePass(Module &M, ModuleAnalysisManager &AM);

  bool performTransform(AllocationInfo &AI, AccessInfo &Acc, Module &M);

  PreservedAnalyses run(Module &M, ModuleAnalysisManager &AM);
};

} // namespace llvm

#endif // LLVM_TRANSFORMS_ARRAY_REMAPPING_H
