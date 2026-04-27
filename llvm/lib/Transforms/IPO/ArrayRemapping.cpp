#include "llvm/Transforms/IPO/ArrayRemapping.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/InlineCost.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/MemoryBuiltins.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Analysis.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/DebugLog.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/ScalarEvolutionExpander.h"

using namespace llvm;

#define DEBUG_TYPE "array-remapping"

static cl::opt<bool>
    EnableArrayRemapping("enable-array-remapping",
                         cl::desc("Enable array remapping pass"),
                         cl::init(true));

// Charge the caller for each trial analysis and the callee for each inline.
static cl::opt<unsigned> InlineTrialBudget(
    "array-remapping-inline-budget", cl::Hidden, cl::init(32768),
    cl::desc(
        "Per-module instruction budget for array remapping inline trials"));
static cl::opt<unsigned> InlineGrowthLimit(
    "array-remapping-inline-growth", cl::Hidden, cl::init(1024),
    cl::desc("Maximum total callee instructions inlined per remapped group"));

constexpr std::uint64_t MinAllocSize = 1000;

using TLIFunction = std::function<const TargetLibraryInfo &(Function &)>;

[[nodiscard]] static std::optional<std::uint64_t>
isAllocation(Instruction &I, TLIFunction GetTLI) {
  if (auto *AI = dyn_cast<AllocaInst>(&I)) {
    return AI->getAllocationSize(AI->getDataLayout());
  }

  if (auto *CI = dyn_cast<CallInst>(&I); CI && isAllocationFn(CI)) {
    const TargetLibraryInfo &TLI = GetTLI(*CI->getFunction());
    std::uint64_t AllocSize;
    if (getObjectSize(CI, AllocSize, CI->getDataLayout(), &TLI,
                      ObjectSizeOpts())) {
      return {AllocSize};
    }
  }

  return std::nullopt;
}

static void collectAllocations(SmallVectorImpl<AllocationInfo> &Objects,
                               Function &F, TLIFunction GetTLI) {
  LDBG() << "Checking Fn " << F.getName();
  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      if (std::optional<std::uint64_t> Size = isAllocation(I, GetTLI);
          Size && *Size > MinAllocSize) {
        Objects.emplace_back(I, *Size);
      }
    }
  }
}

static bool visitPointerSwap(const StoreInst *Store, LoadInst *LI,
                             SmallVectorImpl<PointerStoreRecord> &PointerStores,
                             SmallVectorImpl<GlobalVariable *> &GVWorklist) {
  Value *LoadPtr = LI->getPointerOperand()->stripPointerCasts();
  if (auto *AliasGV = dyn_cast<GlobalVariable>(LoadPtr)) {
    if (!AliasGV->hasInternalLinkage())
      return false;
    GVWorklist.push_back(AliasGV);
    PointerStores.push_back({Store, PointerStoreKind::AliasTransfer, 0});
    return true;
  }
  return false;
}

// Look for sibling allocations reached via a pointer swap.
static bool visitSiblings(const StoreInst *Store, const Instruction *BaseInst,
                          SmallVectorImpl<PointerStoreRecord> &PointerStores,
                          SmallVectorImpl<Value *> &Worklist,
                          AllocMap &Allocations, AllocationInfo &AI,
                          std::int64_t Offset) {
  auto It = Allocations.find(BaseInst);
  if (It == Allocations.end())
    return false;

  AllocationInfo &OtherAI = *It->second;

  if (!AI.Sibling && AI.Size == OtherAI.Size) {
    AI.Sibling = &OtherAI;
    OtherAI.Sibling = &AI;
    Worklist.push_back(OtherAI.Allocation);

    LDBG() << "\tFound sibling allocation: " << *BaseInst;
  }

  if (&OtherAI == AI.Sibling) {
    PointerStores.push_back({Store, PointerStoreKind::Sibling, Offset});
    return true;
  }

  return false;
}

static bool visitStoresToGV(StoreInst *Store,
                            SmallVectorImpl<PointerStoreRecord> &PointerStores,
                            SmallVectorImpl<GlobalVariable *> &GVWorklist,
                            SmallVectorImpl<Value *> &Worklist,
                            AllocMap &Allocations, AllocationInfo &AI,
                            const DataLayout &DL) {
  SmallVector<PointerStoreRecord, 8> Stores;
  Value *Stored = Store->getValueOperand()->stripPointerCasts();

  // null pointers don't affect alias analysis.
  if (isa<ConstantPointerNull>(Stored)) {
    PointerStores.push_back({Store, PointerStoreKind::Null, 0});
    return true;
  }

  // Look for a pointer swap pattern, where a value is loaded from another
  // internal GV and stored to this internal GV. In this case we add the other
  // GV to the worklist to visit.
  if (auto *LI = dyn_cast<LoadInst>(Stored)) {
    return visitPointerSwap(Store, LI, PointerStores, GVWorklist);
  }

  std::int64_t Offset = 0;
  if (const Value *Base =
          GetPointerBaseWithConstantOffset(Stored, Offset, DL)) {
    Base = Base->stripPointerCasts();

    // Record any store of the original Allocation, plus any offset.
    if (Base == AI.Allocation) {
      PointerStores.push_back({Store, PointerStoreKind::Allocation, Offset});
      return true;
    }

    // Look for sibling allocations reached via a pointer swap.
    if (auto *BaseInst = dyn_cast<Instruction>(Base)) {
      return visitSiblings(Store, BaseInst, PointerStores, Worklist,
                           Allocations, AI, Offset);
    }
  }

  return false;
}

static const SCEVAddRecExpr *getAddRecForLoop(Value *V, const Loop *L,
                                              ScalarEvolution &SE) {
  const SCEV *S = SE.getSCEVAtScope(V, L);
  const auto *AR = dyn_cast<SCEVAddRecExpr>(S);

  if (!AR || AR->getLoop() != L)
    return nullptr;

  return AR;
}

static std::optional<APInt> getConstantStride(const SCEVAddRecExpr &AR,
                                              ScalarEvolution &SE) {
  const SCEV *Step = AR.getStepRecurrence(SE);
  if (const auto *C = dyn_cast<SCEVConstant>(Step))
    return C->getAPInt();

  return std::nullopt;
}

static std::uint64_t getAccessBytes(const Instruction *I,
                                    const DataLayout &DL) {
  if (!I)
    return 0;

  if (auto *LI = dyn_cast<LoadInst>(I)) {
    auto TS = DL.getTypeStoreSize(LI->getType());
    return TS.isScalable() ? 0 : TS.getFixedValue();
  }

  if (auto *SI = dyn_cast<StoreInst>(I)) {
    auto TS = DL.getTypeStoreSize(SI->getValueOperand()->getType());
    return TS.isScalable() ? 0 : TS.getFixedValue();
  }

  return 0;
}

static Value *getPointerBaseWithOffset(Value *Ptr, std::int64_t &BaseOff,
                                       const DataLayout &DL) {
  Value *BasePtr = GetPointerBaseWithConstantOffset(Ptr, BaseOff, DL);
  if (!BasePtr)
    return nullptr;

  BasePtr = BasePtr->stripPointerCasts();
  while (auto *GEP = dyn_cast<GEPOperator>(BasePtr)) {
    if (GEP->hasAllConstantIndices())
      break;

    // If the base still carries a dynamic GEP, walk up to a stable base and
    // drop the constant offset. This keeps the remap base invariant across
    // iterations and avoids baking dynamic indices into the base.
    BasePtr = GEP->getPointerOperand()->stripPointerCasts();
    BaseOff = 0;
  }
  return BasePtr->stripPointerCasts();
}

namespace {
struct RemapInfo {
  std::uint64_t ElemSize;
  std::int64_t InternalOffset;
  Value *BasePtr;
};
} // namespace

static const SCEV *getRemapIndex(Value *Ptr, const RemapInfo &Info,
                                 ScalarEvolution &SE) {
  const SCEV *Index =
      SE.getMinusSCEV(SE.getSCEV(Ptr), SE.getSCEV(Info.BasePtr));
  return SE.getAddExpr(Index,
                       SE.getConstant(Index->getType(), Info.InternalOffset));
}

static std::optional<RemapInfo>
getRemapInfo(Value *Ptr, std::uint64_t AccessBytes, const AllocationInfo &AI,
             const DataLayout &DL, std::uint64_t GroupSize, std::int64_t Offset,
             std::uint64_t ElemSize, ScalarEvolution &SE) {
  if (!Ptr || AccessBytes == 0)
    return std::nullopt;

  std::int64_t BaseOff = 0;
  Value *BasePtr = getPointerBaseWithOffset(Ptr, BaseOff, DL);
  if (!BasePtr)
    return std::nullopt;
  bool BaseIsAlloc = BasePtr == AI.Allocation ||
                     (AI.Sibling && BasePtr == AI.Sibling->Allocation);
  std::int64_t InternalOff = BaseIsAlloc ? 0 : Offset;
  if (ElemSize == 0 || (GroupSize % ElemSize) != 0 || AccessBytes > ElemSize)
    return std::nullopt;

  // Use the complete offset, including dynamic indices, to prove that this
  // access stays within one element. A contiguous access crossing an element
  // boundary would need to be split after remapping.
  RemapInfo Info{ElemSize, InternalOff, BasePtr};
  const SCEV *Index = getRemapIndex(Ptr, Info, SE);
  const SCEV *SubElemOff =
      SE.getURemExpr(Index, SE.getConstant(Index->getType(), ElemSize));
  if (SE.getUnsignedRangeMax(SubElemOff).ugt(ElemSize - AccessBytes)) {
    LDBG() << "Access may cross an element boundary: " << *Ptr;
    return std::nullopt;
  }

  return Info;
}

static Value *tryBuildAffineRemap(Value *Ptr, Instruction *Ctx,
                                  const SCEVAddRecExpr *AR,
                                  const RemapInfo &RInfo, ScalarEvolution &SE,
                                  std::uint64_t GroupSize,
                                  std::uint64_t NumberOfGroups) {
  if (!AR)
    return nullptr;

  const Loop *L = AR->getLoop();
  if (!L)
    return nullptr;

  const std::optional<APInt> Stride = getConstantStride(*AR, SE);
  assert(Stride && "Expected AddRec with constant stride!");
  assert(Stride->getSExtValue() % static_cast<std::int64_t>(GroupSize) == 0 &&
         "Expected Stride divisible by GroupSize!");
  std::int64_t StepGroups =
      Stride->getSExtValue() / static_cast<std::int64_t>(GroupSize);

  const auto *StartOffsetSCEV = dyn_cast<SCEVConstant>(
      SE.getMinusSCEV(AR->getStart(), SE.getSCEV(RInfo.BasePtr)));
  if (!StartOffsetSCEV)
    return nullptr;

  std::int64_t StartOff = StartOffsetSCEV->getAPInt().getSExtValue();
  std::int64_t AdjustedStartOff = StartOff + RInfo.InternalOffset;
  if (AdjustedStartOff < 0)
    return nullptr;

  const auto [OffDiv, OffRem] = std::div(AdjustedStartOff, GroupSize);
  std::int64_t GroupOff =
      (OffRem / RInfo.ElemSize) * static_cast<std::int64_t>(NumberOfGroups);
  std::int64_t RemapStartBytes =
      (GroupOff + OffDiv) * RInfo.ElemSize + AdjustedStartOff % RInfo.ElemSize;

  Type *IntPtrTy = Ctx->getDataLayout().getIntPtrType(Ctx->getContext());
  const SCEV *StartBytesSCEV = SE.getConstant(IntPtrTy, RemapStartBytes, true);
  const SCEV *StepBytesSCEV = SE.getConstant(
      IntPtrTy, StepGroups * static_cast<std::int64_t>(RInfo.ElemSize));

  const SCEV *RemapAR =
      SE.getAddRecExpr(StartBytesSCEV, StepBytesSCEV, L, SCEV::FlagNone);

  SCEVExpander Expander(SE, "ar.scev");
  Value *RemapBytes = Expander.expandCodeFor(RemapAR, IntPtrTy, Ctx);

  IRBuilder Builder(Ctx);
  Value *BasePtr = RInfo.BasePtr;
  if (RInfo.InternalOffset) {
    Value *InternalOffset =
        ConstantInt::get(IntPtrTy, RInfo.InternalOffset, true);
    Value *NegInternalOffset =
        Builder.CreateNeg(InternalOffset, "ar.offset.neg");
    BasePtr = Builder.CreateGEP(Builder.getInt8Ty(), BasePtr, NegInternalOffset,
                                "ar.base.offset");
  }

  return Builder.CreateGEP(Builder.getInt8Ty(), BasePtr, RemapBytes,
                           "ar.newptr");
}

static Value *buildNonAffineRemap(Value *Ptr, Instruction *Ctx,
                                  const RemapInfo &RInfo,
                                  std::uint64_t GroupSize,
                                  std::uint64_t NumberOfGroups) {
  IRBuilder Builder(Ctx);
  Type *IntPtrTy = Builder.getIntPtrTy(Ctx->getDataLayout());
  Value *PtrInt = Builder.CreatePtrToInt(Ptr, IntPtrTy, "ar.ptr");
  Value *BasePtrInt =
      Builder.CreatePtrToInt(RInfo.BasePtr, IntPtrTy, "ar.base");
  Value *Index = Builder.CreateSub(PtrInt, BasePtrInt, "ar.index");

  if (RInfo.InternalOffset) {
    Index = Builder.CreateAdd(
        Index, ConstantInt::getSigned(IntPtrTy, RInfo.InternalOffset),
        "ar.index.offset");
  }

  Value *ElemSize = ConstantInt::get(IntPtrTy, RInfo.ElemSize);
  Value *IndexElems = Builder.CreateUDiv(Index, ElemSize, "ar.index.elem");
  Value *GroupSizeElems =
      ConstantInt::get(IntPtrTy, GroupSize / RInfo.ElemSize);
  Value *Rem = Builder.CreateURem(IndexElems, GroupSizeElems, "ar.rem");
  Value *Div = Builder.CreateUDiv(IndexElems, GroupSizeElems, "ar.div");

  Value *NumGroups = ConstantInt::get(IntPtrTy, NumberOfGroups);
  Value *GroupElemScaled = Builder.CreateMul(Rem, NumGroups, "ar.grp.scaled");
  Value *RemapElem = Builder.CreateAdd(GroupElemScaled, Div, "ar.remap.elem");
  Value *RemapBytes = Builder.CreateMul(RemapElem, ElemSize, "ar.remap.bytes");
  Value *RemapBytesSub = Builder.CreateAdd(
      RemapBytes, Builder.CreateURem(Index, ElemSize, "ar.subelem"),
      "ar.remap.bytes.sub");

  Value *BasePtr = RInfo.BasePtr;
  if (RInfo.InternalOffset) {
    Value *InternalOffset =
        ConstantInt::get(IntPtrTy, RInfo.InternalOffset, true);
    Value *NegInternalOffset =
        Builder.CreateNeg(InternalOffset, "ar.offset.neg");
    BasePtr = Builder.CreateGEP(Builder.getInt8Ty(), BasePtr, NegInternalOffset,
                                "ar.base.offset");
  }

  return Builder.CreateGEP(Builder.getInt8Ty(), BasePtr, RemapBytesSub,
                           "ar.newptr");
}

namespace {
class CheckUsersVisitor : public InstVisitor<CheckUsersVisitor, bool> {
  ScalarEvolution &SE;
  LoopInfo &LI;
  AllocationInfo &AI;
  AccessInfo &Acc;
  AllocMap &Allocations;
  Value *UsedValue;
  SmallVectorImpl<Value *> &Worklist;

public:
  CheckUsersVisitor(ScalarEvolution &SE, LoopInfo &LI, AllocationInfo &AI,
                    AccessInfo &Acc, AllocMap &Allocations, Value *UsedValue,
                    SmallVectorImpl<Value *> &Worklist)
      : SE{SE}, LI{LI}, AI{AI}, Acc{Acc}, Allocations{Allocations},
        UsedValue{UsedValue}, Worklist{Worklist} {};

  bool visitGetElementPtrInst(GetElementPtrInst &I) {
    Worklist.push_back(&I);
    return true;
  }

  bool visitStoreInst(StoreInst &SI) {
    // Stores to the pointer are 'normal' uses.
    if (SI.getPointerOperand() == UsedValue) {
      if (!visitLoadStoreToPointer(SI)) {
        return false;
      }
      return true;
    }

    if (!visitStoreOfPointerValue(SI)) {
      return false;
    }

    return true;
  }

  bool visitLoadInst(LoadInst &LI) {
    if (!visitLoadStoreToPointer(LI)) {
      return false;
    }

    return true;
  }

  bool visitICmpInst(ICmpInst &Cmp) {
    // Only allow equality/inequality comparisons (e.g. null checks)
    if (Cmp.getPredicate() != ICmpInst::ICMP_EQ &&
        Cmp.getPredicate() != ICmpInst::ICMP_NE) {
      return false;
    }
    return true;
  }

  bool visitCallInst(CallInst &CI) {
    Function *CF = CI.getCalledFunction();
    if (!CF)
      return false;

    if (isFreeLikeFn(CF))
      return true;
    if (!InlineTrialBudget || !InlineGrowthLimit || !CF->hasExactDefinition() ||
        CI.isNoInline() || CF == CI.getCaller() ||
        CI.getCaller() != AI.Allocation->getFunction())
      return false;
    // Passing the pointer through an operand bundle is not an ordinary
    // argument.
    for (const Use &U : CI.operands())
      if (U.get() == UsedValue && !CI.isArgOperand(&U))
        return false;
    Acc.InlineCalls.insert(&CI);
    return true;
  }

  bool visitInstruction(Instruction &) { return false; }

private:
  bool visitLoadStoreToPointer(Instruction &I);
  bool visitStoreOfPointerValue(StoreInst &I);
};
} // namespace

bool CheckUsersVisitor::visitLoadStoreToPointer(Instruction &I) {
  auto *Ptr = getLoadStorePointerOperand(&I);
  auto *Loop = LI.getLoopFor(I.getParent());

  if (!Loop || !Loop->isInnermost()) {
    Acc.NonInnerAccesses.push_back(&I);
    return true;
  }

  const SCEV *S = SE.getSCEVAtScope(Ptr, Loop);
  if (!S) {
    LDBG() << "Could not compute SCEV for Ptr: " << *Ptr;
    return false;
  }

  if (SE.isLoopInvariant(S, Loop)) {
    Acc.InnerLoopInvariantAccesses.push_back(&I);
    return true;
  }

  auto *AR = getAddRecForLoop(Ptr, Loop, SE);
  if (!AR || !getConstantStride(*AR, SE)) {
    LDBG() << "No AddRec with constant stride in inner loop for Ptr: " << *Ptr;
    return false;
  }

  Acc.Groups[AR].push_back(&I);
  return true;
}

bool CheckUsersVisitor::visitStoreOfPointerValue(StoreInst &SI) {
  Value *PtrOp = SI.getPointerOperand()->stripPointerCasts();
  auto *RootGV = dyn_cast<GlobalVariable>(PtrOp);

  if (!RootGV || !RootGV->hasInternalLinkage())
    return false;

  SmallVector<GlobalVariable *, 2> GVWorklist;
  GVWorklist.push_back(RootGV);

  const DataLayout &DL = RootGV->getParent()->getDataLayout();

  while (!GVWorklist.empty()) {
    GlobalVariable *GV = GVWorklist.pop_back_val();

    if (Acc.ReplacedCaller &&
        (!GV->hasInternalLinkage() || !GV->hasInitializer() ||
         !GV->getInitializer()->isNullValue() || GV->isExternallyInitialized()))
      return false;

    // Insert into list of aliases and skip if we've already visited this GV
    // alias, so that we can terminate
    if (!Acc.GlobalAliases.insert(GV).second)
      continue;

    LDBG() << "Visiting GV: " << *GV;

    for (User *U : GV->users()) {
      if (Acc.ReplacedCaller) {
        auto *I = dyn_cast<Instruction>(U);
        if (I && I->getFunction() == Acc.ReplacedCaller)
          continue;
        if (!I || I->getFunction() != AI.Allocation->getFunction())
          return false;
      }
      if (auto *Store = dyn_cast<StoreInst>(U)) {
        // Bail if we are capturing the GV address.
        if (Store->getValueOperand()->stripPointerCasts() == GV) {
          LDBG() << "\tFound a disallowed store of GV value: " << *Store;
          return false;
        }

        if (Store->getPointerOperand()->stripPointerCasts() != GV)
          continue;

        // Check any stores to the GV.
        if (!visitStoresToGV(Store, Acc.PointerStores, GVWorklist, Worklist,
                             Allocations, AI, DL)) {
          LDBG("\tFound unhandled store to GV: ") << *Store;
          return false;
        }
      } else if (auto *LI = dyn_cast<LoadInst>(U)) {
        if (LI->getPointerOperand()->stripPointerCasts() == GV)
          Acc.GlobalAliasAccessLoads.insert(LI);

        Worklist.push_back(LI);
      } else {
        LDBG() << "\tFound unhandled User of GV Alias" << *U;
        return false;
      }
    }
  }

  return true;
}

bool ArrayRemappingPass::checkUsersOfAllocation(AllocationInfo &AI,
                                                AccessInfo &Acc) {
  SmallVector<Value *> Worklist{AI.Allocation};
  SmallPtrSet<Value *, 32> Visited;

  while (!Worklist.empty()) {
    Value *V = Worklist.pop_back_val();

    // Skip if value has already been processed
    if (!Visited.insert(V).second)
      continue;

    for (User *U : V->users()) {
      Instruction *I = dyn_cast<Instruction>(U);
      if (!I)
        return false;

      LDBG() << "\tVisiting User: " << *I;

      CheckUsersVisitor Visitor(GetSE(*I->getFunction()),
                                GetLI(*I->getFunction()), AI, Acc, Allocations,
                                V, Worklist);
      if (!Visitor.visit(*I)) {
        LDBG() << "\tFound unhandled User of Allocation";
        return false;
      }
    }
  }

  return true;
}

static bool loadFeedsOnlyFree(const LoadInst *LI, const DataLayout &DL) {
  SmallVector<const Value *> Worklist{LI};
  SmallPtrSet<const Value *, 16> Visited;
  bool SawFree = false;

  while (!Worklist.empty()) {
    const Value *V = Worklist.pop_back_val();
    for (const User *U : V->users()) {
      if (!Visited.insert(U).second)
        continue;

      if (auto *CB = dyn_cast<CallBase>(U)) {
        Function *F = CB->getCalledFunction();
        if (!F || F->getName() != "free")
          return false;

        bool Matches = llvm::any_of(CB->args(), [&](const Use &ArgUse) {
          Value *Arg = ArgUse.get();
          if (!Arg->getType()->isPointerTy())
            return false;
          std::int64_t Offset = 0;
          return GetPointerBaseWithConstantOffset(Arg, Offset, DL) == LI;
        });
        if (!Matches)
          return false;
        SawFree = true;
        continue;
      }

      if (auto *I = dyn_cast<Instruction>(U)) {
        if (isa<BitCastInst, AddrSpaceCastInst, GetElementPtrInst, SelectInst,
                PHINode, ICmpInst>(I)) {
          Worklist.push_back(I);
          continue;
        }
      }

      return false;
    }
  }

  return SawFree;
}

namespace {
using StoreInfoMap = DenseMap<const StoreInst *, const PointerStoreRecord *>;
} // namespace

// Verify that store has the same offset as allocation.
static bool validateGVLoadStoreOffset(StoreInfoMap &StoreInfo,
                                      AllocationInfo &AI, StoreInst &SI) {
  auto It = StoreInfo.find(&SI);
  if (It == StoreInfo.end()) {
    LDBG() << "Untracked store to alias: " << SI;
    return false;
  }

  const PointerStoreRecord &Info = *It->second;
  switch (Info.Kind) {
  case PointerStoreKind::Sibling:
  case PointerStoreKind::Allocation:
    if (!AI.InternalOffset)
      AI.InternalOffset = Info.Offset;
    else if (AI.InternalOffset != Info.Offset) {
      LDBG() << "Inconsistent offsets " << AI.InternalOffset << ","
             << Info.Offset << "\n"
             << SI;
      return false;
    }

    LDBG() << "Store of Allocation/Sibling at expected offset " << SI;
    break;
  case PointerStoreKind::Null:
    LDBG() << "Load resolves to null store: " << SI;
    return false;
  case PointerStoreKind::AliasTransfer:
    LDBG() << "Found AliasTransfer Store: " << SI << " (Ignoring)";
  }
  return true;
}

// Verify that all loads from the GV resolve to the same offset into an
// allocation.
static bool validateGVLoadOffsets(MemorySSA &MSSA, MemoryAccess *Start,
                                  AllocationInfo &AI, StoreInfoMap &StoreInfo,
                                  const MemoryLocation &Loc) {
  if (!Start)
    return false;
  SmallVector<MemoryAccess *> Worklist{Start};
  SmallPtrSet<MemoryAccess *, 8> Visited;

  while (!Worklist.empty()) {
    MemoryAccess *MA = Worklist.pop_back_val();
    if (!Visited.insert(MA).second)
      continue;

    if (MSSA.isLiveOnEntryDef(MA)) {
      LDBG() << "Load may reach unknown memory state";
      return false;
    }

    LDBG() << "\tVisiting MA " << *MA;

    if (auto *MD = dyn_cast<MemoryDef>(MA)) {
      Instruction *Inst = MD->getMemoryInst();
      if (auto *SI = dyn_cast<StoreInst>(Inst)) {
        if (!validateGVLoadStoreOffset(StoreInfo, AI, *SI))
          return false;
        continue;
      }

      if (auto *CB = dyn_cast<CallBase>(Inst)) {
        if (!CB->getCalledFunction())
          return false;
        if (auto Name = CB->getCalledFunction()->getName(); is_contained(
                {"fopen", "fclose", "fgetc", "fread", "fwrite", "printf"},
                Name)) {
          LDBG() << "Manually marking call as safe: " << *CB;
          Worklist.push_back(MSSA.getWalker()->getClobberingMemoryAccess(
              MD->getDefiningAccess(), Loc));
          continue;
        }

        LDBG() << "Call may modify: " << *CB;
      }

      LDBG() << "Memory def clobbers alias: " << *Inst;
      return false;
    }

    if (auto *MP = dyn_cast<MemoryPhi>(MA)) {
      for (Use &Op : MP->operands()) {
        Worklist.push_back(MSSA.getWalker()->getClobberingMemoryAccess(
            cast<MemoryAccess>(Op.get()), Loc));
      }
    } else if (auto *MU = dyn_cast<MemoryUse>(MA)) {
      MemoryAccess *Clobber = MSSA.getWalker()->getClobberingMemoryAccess(MU);
      if (!Clobber) {
        LDBG() << "MemoryUse without clobber\n";
        return false;
      }
      Worklist.push_back(Clobber);
    } else {
      LDBG("Unexpected MemorySSA access\n");
      return false;
    }
  }
  return true;
}

// Ensure that all loads from global variable aliases see the same offset into
// the allocation, and any sibling allocations if existing.
bool ArrayRemappingPass::validateGlobalAliasLoads(AllocationInfo &AI,
                                                  AccessInfo &Acc) {
  LDBG() << "validateGlobalAliasLoads: aliases=" << Acc.GlobalAliases.size()
         << " access_loads=" << Acc.GlobalAliasAccessLoads.size()
         << " pointer_stores=" << Acc.PointerStores.size();

  if (Acc.GlobalAliases.empty())
    return true;

  // If the internal GV that captured the allocation is never actually loaded
  // from then this is trivially safe
  if (Acc.GlobalAliasAccessLoads.empty())
    return true;

  // NOTE: We only query MemorySSA for the allocation's function. This is
  // conservative: if alias loads appear in other functions, the analysis will
  // bail rather than attempt a cross-function reasoning.
  MemorySSA &MSSA = GetMSSA(*AI.Allocation->getFunction());
  const DataLayout &DL = AI.Allocation->getModule()->getDataLayout();
  MemorySSAWalker *Walker = MSSA.getWalker();
  if (!Walker) {
    LDBG() << "Unable to acquire MemorySSA walker";
    return false;
  }

  DenseMap<const StoreInst *, const PointerStoreRecord *> StoreInfo;
  for (const PointerStoreRecord &Record : Acc.PointerStores)
    StoreInfo[Record.Store] = &Record;

  for (const LoadInst *LI : Acc.GlobalAliasAccessLoads) {
    LDBG() << "Checking AccessLoad: " << *LI;

    if (loadFeedsOnlyFree(LI, DL)) {
      LDBG() << "> Load only feeds free";
      continue;
    }

    MemoryAccess *UseMA = MSSA.getMemoryAccess(LI);
    if (!UseMA) {
      LDBG() << "Load missing from MemorySSA: " << *LI;
      return false;
    }

    MemoryLocation Loc = MemoryLocation::get(LI);
    MemoryAccess *Clobber = MSSA.getWalker()->getClobberingMemoryAccess(UseMA);
    if (!validateGVLoadOffsets(MSSA, Clobber, AI, StoreInfo, Loc)) {
      LDBG() << "Load does not resolve to canonical pointer: " << *LI;
      return false;
    }
  }
  return true;
}

static std::uint64_t
computeStrideGCD(const AccessInfo &Acc,
                 std::function<ScalarEvolution &(Function &)> GetSE) {
  return accumulate(
      Acc.Groups, 0,
      [&](std::uint64_t GCD,
          std::pair<const SCEVAddRecExpr *, SmallVector<Instruction *>> Group) {
        auto [AR, Insts] = Group;
        auto &SE = GetSE(*Insts.front()->getFunction());
        const auto &Offset = AR->getStart();
        auto Stride = getConstantStride(*AR, SE);

        LDBG() << "(Offset, Stride): (" << *Offset << ", " << Stride << ")";

        LLVM_DEBUG({
          for (auto *I : Insts) {
            LDBG() << "\t" << *I;
          }
        });

        return std::gcd(Stride->getSExtValue(), GCD);
      });
}

// Refine the uniform layout by subdividing its elements. An element containing
// only four-byte flags, for example, need not have the eight-byte stride of an
// unrelated double field. All accesses in a uniform element must agree on its
// subdivision, including narrower accesses overlapping a wider one.
// Subdividing [F, F + MaxElementBytes) only rearranges bytes in its original
// output interval [F * NumberOfGroups, (F + MaxElementBytes) * NumberOfGroups),
// so independently refined fields cannot overlap after remapping.
static void
refineElementSizes(const AllocationInfo &AI, AccessInfo &Acc,
                   const DataLayout &DL,
                   function_ref<ScalarEvolution &(Function &)> GetSE) {
  // Power-of-two subdivisions nest, so the largest required size is sufficient
  // to keep every access contiguous. Retain the uniform layout otherwise.
  if (!isPowerOf2_64(AI.MaxElementBytes))
    return;

  DenseMap<Instruction *, std::uint64_t> AccessFields;
  DenseMap<std::uint64_t, std::uint64_t> FieldSizes;
  for (auto [Access, ElemSize] : Acc.ElementBytes) {
    Value *Ptr = getLoadStorePointerOperand(Access);
    auto &SE = GetSE(*Access->getFunction());
    auto Info =
        getRemapInfo(Ptr, getAccessBytes(Access, DL), AI, DL, AI.StrideGCD,
                     AI.InternalOffset.value_or(0), ElemSize, SE);
    assert(Info && "Access must be valid in the uniform layout");
    const SCEV *Index = getRemapIndex(Ptr, *Info, SE);
    const auto *FieldOffset = dyn_cast<SCEVConstant>(
        SE.getURemExpr(Index, SE.getConstant(Index->getType(), AI.StrideGCD)));
    if (!FieldOffset) {
      // An access with an unknown field could overlap any of the proposed
      // subdivisions. Do not change the layout for any access in this case.
      LDBG() << "Retaining uniform layout for unknown field: " << *Access;
      return;
    }

    std::uint64_t Off = FieldOffset->getAPInt().getZExtValue();
    std::uint64_t Field = Off / AI.MaxElementBytes;
    std::uint64_t AccessBytes = getAccessBytes(Access, DL);
    std::uint64_t Size = PowerOf2Ceil(AccessBytes);
    while (Off % Size + AccessBytes > Size)
      Size *= 2;
    assert(Size <= AI.MaxElementBytes && "Access crosses a uniform element");
    FieldSizes[Field] = std::max(FieldSizes.lookup(Field), Size);
    AccessFields[Access] = Field;
  }

  // Ensure the ordinary remapping legality check can also prove the narrower
  // boundaries before committing any of the layout changes.
  for (auto [Access, Field] : AccessFields)
    if (!getRemapInfo(getLoadStorePointerOperand(Access),
                      getAccessBytes(Access, DL), AI, DL, AI.StrideGCD,
                      AI.InternalOffset.value_or(0), FieldSizes.lookup(Field),
                      GetSE(*Access->getFunction())))
      return;

  for (auto &[Access, Size] : Acc.ElementBytes)
    Size = FieldSizes.lookup(AccessFields.lookup(Access));
}

bool ArrayRemappingPass::shouldRemapAllocation(AllocationInfo &AI,
                                               AccessInfo &Acc,
                                               const DataLayout &DL) {
  if (!checkUsersOfAllocation(AI, Acc)) {
    Acc.InlineCalls.clear();
    return false;
  }
  if (!Acc.InlineCalls.empty() || !validateGlobalAliasLoads(AI, Acc))
    return false;

  auto AccumulateElemSize = [&](std::pair<std::uint64_t, std::uint64_t> Sizes,
                                const Instruction *I) {
    std::uint64_t Size = 0;
    if (auto *LI = dyn_cast<LoadInst>(I)) {
      auto TS = DL.getTypeStoreSize(LI->getType());
      if (!TS.isScalable())
        Size = TS.getFixedValue();
    } else if (auto *SI = dyn_cast<StoreInst>(I)) {
      auto TS = DL.getTypeStoreSize(SI->getValueOperand()->getType());
      if (!TS.isScalable())
        Size = TS.getFixedValue();
    } else {
      return Sizes;
    }

    if (Size == 0)
      return Sizes;

    std::uint64_t GCD = std::gcd(Sizes.first, Size);
    std::uint64_t Max = std::max(Sizes.second, Size);
    return std::make_pair(GCD, Max);
  };

  std::pair<std::uint64_t, std::uint64_t> Sizes;
  for (auto [Ar, Insts] : Acc.Groups) {
    Sizes = accumulate(Insts, Sizes, AccumulateElemSize);
  }
  Sizes = accumulate(Acc.NonInnerAccesses, Sizes, AccumulateElemSize);
  Sizes = accumulate(Acc.InnerLoopInvariantAccesses, Sizes, AccumulateElemSize);
  auto [ElementBytesGCD, ElementBytesMax] = Sizes;

  if (ElementBytesGCD == 0 || ElementBytesMax == 0) {
    LDBG() << "Could not determine a fixed element size across all accesses.";
    return false;
  }

  LDBG() << "ElementSizeBytes: gcd=" << Sizes.first << ", max=" << Sizes.second;

  std::uint64_t StrideGCD = computeStrideGCD(Acc, GetSE);

  if (Sizes.second > StrideGCD) {
    LDBG() << "Max element size (" << ElementBytesMax
           << ") exceeds gcd stride/group-size (" << StrideGCD
           << ") - bailing due to improper stride.";
    return false;
  }
  if ((StrideGCD % ElementBytesGCD) != 0) {
    LDBG() << "GroupSizeBytes (" << StrideGCD
           << ") not divisible by GCDElementBytes (" << ElementBytesGCD
           << ") - bailing due to misaligned step.";
    return false;
  }
  if (StrideGCD == 0 || (AI.Size % StrideGCD) != 0) {
    LDBG() << "Cannot remap: invalid GroupSize or size not divisible.";
    return false;
  }
  AI.StrideGCD = StrideGCD;
  AI.MaxElementBytes = ElementBytesMax;

  std::uint64_t GroupSize = AI.StrideGCD;
  std::int64_t Offset = AI.InternalOffset.value_or(0);

  auto CheckAccess = [&](Instruction *Access) {
    std::uint64_t AccessBytes = getAccessBytes(Access, DL);
    if (!getRemapInfo(getLoadStorePointerOperand(Access), AccessBytes, AI, DL,
                      GroupSize, Offset, AI.MaxElementBytes,
                      GetSE(*Access->getFunction()))) {
      LDBG() << "RemapInfo missing for access: " << *Access
             << " access_bytes=" << AccessBytes;
      return false;
    }
    Acc.ElementBytes[Access] = AI.MaxElementBytes;
    return true;
  };

  for (auto [AR, Insts] : Acc.Groups) {
    if (!all_of(Insts, CheckAccess)) {
      LDBG() << "Cannot remap pointer; bailing.";
      return false;
    }
  }

  if (!all_of(Acc.NonInnerAccesses, CheckAccess)) {
    LDBG() << "Cannot remap non-inner access; bailing.";
    return false;
  }

  if (!all_of(Acc.InnerLoopInvariantAccesses, CheckAccess)) {
    LDBG() << "Cannot remap invariant access; bailing";
    return false;
  }

  refineElementSizes(AI, Acc, DL, GetSE);
  return true;
}

static Value *remapPointerValue(const DataLayout &DL, const AllocationInfo &AI,
                                Value *Ptr, Instruction *Ctx,
                                const SCEVAddRecExpr *AR,
                                std::uint64_t ElemSize, ScalarEvolution &SE) {
  std::uint64_t GroupSize = AI.StrideGCD;
  std::uint64_t NumberOfGroups = AI.Size / GroupSize;
  std::uint64_t AccessBytes = getAccessBytes(Ctx, DL);
  if (AccessBytes == 0)
    return Ptr;

  std::int64_t Offset = AI.InternalOffset.value_or(0);
  auto Info =
      getRemapInfo(Ptr, AccessBytes, AI, DL, GroupSize, Offset, ElemSize, SE);
  if (!Info)
    return Ptr;

  if (Value *AffinePtr = tryBuildAffineRemap(Ptr, Ctx, AR, *Info, SE, GroupSize,
                                             NumberOfGroups)) {
    LDBG() << "Remap using affine SCEV path: ptr=" << *Ptr << " ctx=" << *Ctx;
    return AffinePtr;
  };

  return buildNonAffineRemap(Ptr, Ctx, *Info, GroupSize, NumberOfGroups);
}

static bool rewritePointerOperand(const DataLayout &DL,
                                  const AllocationInfo &AI, Instruction *I,
                                  const SCEVAddRecExpr *AR,
                                  std::uint64_t ElemSize, ScalarEvolution &SE) {
  Value *Ptr = getLoadStorePointerOperand(I);
  if (auto *LI = dyn_cast<LoadInst>(I)) {
    if (loadFeedsOnlyFree(LI, DL))
      return false;
  }

  Value *NewPtr = remapPointerValue(DL, AI, Ptr, I, AR, ElemSize, SE);
  if (NewPtr == Ptr) {
    LLVM_DEBUG(dbgs() << "[SKIP] Remap returned original pointer: " << *I
                      << "\n");
    return false;
  }

  // The displacement introduced by remapping is a multiple of ElemSize.
  // Stronger original alignment need not survive (e.g. packed i32 flags
  // originally stored in eight-byte slots).
  if (auto *LI = dyn_cast<LoadInst>(I)) {
    LI->setOperand(0, NewPtr);
    LI->setAlignment(commonAlignment(LI->getAlign(), ElemSize));
  } else if (auto *SI = dyn_cast<StoreInst>(I)) {
    SI->setOperand(StoreInst::getPointerOperandIndex(), NewPtr);
    SI->setAlignment(commonAlignment(SI->getAlign(), ElemSize));
  }
  return true;
}

// The Array Remapping transform performed by this pass is conceptually the same
// as instance interleaving (AoS -> SoA), but performed on an array. The pass is
// based on transform described in the LLVM dev meeting presentation
// https://llvm.org/devmtg/2014-10/Slides/Prashanth-DLO.pdf.
//
// We choose a single global GroupSize (bytes) per allocation, equal to the GCD
// of all inner-loop strides observed for this allocation. We choose a single
// NumberOfGroups = AllocationSizeBytes / GroupSize.
// Element sizes may vary between fields if refineElementSizes proves that all
// accesses agree on a subdivision of the original uniform layout.
//
// The general remap formula (from above slides) in element units:
//
//     remap(i) = (i % GroupSize) * NumberOfGroups + (i / GroupSize)
//
// In practice, we use the following steps to perform the transform:
//
// - Compute Index Idx from Base Allocation:
//     Idx = Ptr - BasePtr (+ Offset if BasePtr is interior to Allocation)
// - Compute the remainder (field index) and division (group index)
//     RemBytes = Idx % GroupSize
//     Div      = Idx / GroupSize
// - Remap in element space:
//     RemapElems = (RemBytes / ElemSize) * GroupSize + Div
// - Back to Bytes:
//     RemapBytes = RemapElems * ElemSize
//     NewPtr     = BasePtr + RemapBytes (- Offset if BasePtr is interior)
bool ArrayRemappingPass::performTransform(AllocationInfo &AI, AccessInfo &Acc,
                                          Module &M) {
  assert(AI.StrideGCD != 0 && "StrideGCD should be non-zero!");

  std::uint64_t GroupSize = AI.StrideGCD;
  std::uint64_t NumberOfGroups = AI.Size / GroupSize;

  assert(NumberOfGroups != 0 && "NumberOfGroups should be non-zero!");

  const DataLayout &DL = M.getDataLayout();

  LDBG() << "[INFO] Remap params: alloc=" << AI.Allocation->getNameOrAsOperand()
         << " size=" << AI.Size << " group_size=" << GroupSize
         << " num_groups=" << NumberOfGroups
         << " max_elem_size=" << AI.MaxElementBytes
         << " offset=" << AI.InternalOffset;

  // Remap steps (byte-level):
  // 1) Idx = Ptr - BasePtr (+ Offset if BasePtr is interior to Allocation)
  // 2) (Rem, Div) = Idx % GroupSize, Idx / GroupSize
  // 3) RemapBytes = ((Rem / ElemSize) * NumGroups + Div) * ElemSize +
  //    SubElemOff
  // 4) NewPtr     = BasePtr + RemapBytes (- Offset if BasePtr is interior)
  bool Rewritten = false;

  auto RewriteAccesses = [&](SmallVectorImpl<Instruction *> &Accesses,
                             const SCEVAddRecExpr *AR) {
    for (auto *I : Accesses)
      Rewritten |= (rewritePointerOperand(
          DL, AI, I, AR, Acc.ElementBytes.lookup(I), GetSE(*I->getFunction())));
  };

  for (auto [AR, Insts] : Acc.Groups)
    RewriteAccesses(Insts, AR);

  RewriteAccesses(Acc.NonInnerAccesses, nullptr);
  RewriteAccesses(Acc.InnerLoopInvariantAccesses, nullptr);

  LDBG() << "[INFO] Remap transform changed=" << Rewritten;
  return Rewritten;
}

namespace {
// Spend this budget on failed trials too. Charging whole caller traversals
// keeps a chain of small helpers from running an unbounded number of analyses.
static bool charge(unsigned &Remaining, unsigned Cost) {
  if (Cost > Remaining)
    return false;
  Remaining -= Cost;
  return true;
}

static bool inlineBlockers(ArrayRef<CallInst *> Calls, Function &Original,
                           FunctionAnalysisManager &FAM, unsigned &Budget,
                           unsigned &Growth) {
  auto GetTLI = [&](Function &F) -> const TargetLibraryInfo & {
    return FAM.getResult<TargetLibraryAnalysis>(F);
  };
  auto GetAC = [&](Function &F) -> AssumptionCache & {
    return FAM.getResult<AssumptionAnalysis>(F);
  };
  for (CallInst *CI : Calls) {
    Function &Callee = *CI->getCalledFunction();
    unsigned Size = Callee.getInstructionCount();
    if (&Callee == &Original || !charge(Growth, Size) ||
        !charge(Budget, Size) || isAllocationFn(CI) ||
        !isInlineViable(Callee).isSuccess())
      return false;

    auto &TTI = FAM.getResult<TargetIRAnalysis>(*CI->getCaller());
    auto Decision =
        getAttributeBasedInliningDecision(*CI, &Callee, TTI, GetTLI);
    if ((Decision && !Decision->isSuccess()) ||
        !getInliningCostEstimate(*CI, TTI, GetAC, nullptr, GetTLI))
      return false;

    Function *Caller = CI->getCaller();
    InlineFunctionInfo IFI;
    IFI.UpdateProfile = false;
    if (!InlineFunction(*CI, IFI, /*MergeAttributes=*/true, nullptr,
                        /*InsertLifetime=*/true, /*TrackInlineHistory=*/true)
             .isSuccess())
      return false;
    // The next call may consult analyses of the same caller.
    FAM.invalidate(*Caller, PreservedAnalyses::none());
  }
  return true;
}

// Install the already checked body. Keep the Function object (and its external
// users) and update the allocation worklist before erasing its old
// instructions.
static void commitTrial(Function &F, Function &Trial, ValueToValueMapTy &Map,
                        AllocMap &Allocs, FunctionAnalysisManager &FAM) {
  FAM.clear(F, F.getName());
  FAM.clear(Trial, Trial.getName());
  for (const Instruction &I : instructions(F)) {
    auto It = Allocs.find(&I);
    if (It == Allocs.end())
      continue;
    AllocationInfo *AI = It->second;
    Allocs.erase(It);
    AI->Allocation = cast<Instruction>(Map.lookup(&I));
    Allocs[AI->Allocation] = AI;
  }
  for (Argument &Arg : Trial.args())
    Arg.replaceAllUsesWith(F.getArg(Arg.getArgNo()));

  for (BasicBlock &BB : F)
    BB.dropAllReferences();
  F.erase(F.begin(), F.end());
  F.splice(F.end(), &Trial);
  F.setAttributes(Trial.getAttributes());
  F.setSubprogram(Trial.getSubprogram());
  if (Trial.hasPersonalityFn())
    F.setPersonalityFn(Trial.getPersonalityFn());
  if (Trial.hasGC())
    F.setGC(Trial.getGC());
}

static bool tryInlineAndRemap(ArrayRemappingPass &Pass, AllocationInfo &AI,
                              const AccessInfo &OriginalAccesses,
                              FunctionAnalysisManager &FAM, unsigned &Budget) {
  Function &F = *AI.Allocation->getFunction();
  if (!Budget || !InlineGrowthLimit || F.hasOptSize() || F.hasOptNone() ||
      (AI.Sibling && AI.Sibling->Allocation->getFunction() != &F) ||
      !charge(Budget, F.getInstructionCount()) ||
      any_of(F, [](const BasicBlock &BB) { return BB.hasAddressTaken(); }))
    return false;

  // Every original slot user must move with this caller. Keep the actual
  // global in the clone so queries about call clobbers see its real identity.
  for (const GlobalVariable *GV : OriginalAccesses.GlobalAliases)
    if (!GV->hasInitializer() || !GV->getInitializer()->isNullValue() ||
        GV->isExternallyInitialized() ||
        !all_of(GV->users(), [&](const User *U) {
          auto *I = dyn_cast<Instruction>(U);
          return I && I->getFunction() == &F;
        }))
      return false;

  Module &M = *F.getParent();
  ValueToValueMapTy Map;
  Function *Trial = CloneFunction(&F, Map);
  Trial->setName(F.getName() + ".remap.trial");
  scope_exit Cleanup([&] {
    FAM.clear(*Trial, Trial->getName());
    Trial->eraseFromParent();
  });

  SmallVector<CallInst *> Calls;
  for (CallInst *CI : OriginalAccesses.InlineCalls)
    Calls.push_back(cast<CallInst>(Map.lookup(CI)));

  ArrayRemappingPass TrialPass;
  TrialPass.GetSE = Pass.GetSE;
  TrialPass.GetLI = Pass.GetLI;
  TrialPass.GetMSSA = Pass.GetMSSA;
  TrialPass.GetAA = Pass.GetAA;
  unsigned Growth = InlineGrowthLimit;
  while (inlineBlockers(Calls, F, FAM, Budget, Growth) &&
         charge(Budget, Trial->getInstructionCount())) {
    // Start over with fresh analyses and sibling state after changing the CFG.
    // An inline may have exposed a further helper anywhere on the use chain.
    auto *RootInst = dyn_cast_or_null<Instruction>(Map.lookup(AI.Allocation));
    if (!RootInst || RootInst->getFunction() != Trial)
      return false;
    AllocationInfo Root(*RootInst, AI.Size);
    std::optional<AllocationInfo> Sibling;
    TrialPass.Allocations.clear();
    TrialPass.Allocations[Root.Allocation] = &Root;
    if (AI.Sibling) {
      auto *SiblingInst =
          dyn_cast_or_null<Instruction>(Map.lookup(AI.Sibling->Allocation));
      if (!SiblingInst || SiblingInst->getFunction() != Trial)
        return false;
      Sibling.emplace(*SiblingInst, AI.Sibling->Size);
      TrialPass.Allocations[Sibling->Allocation] = &*Sibling;
    }
    AccessInfo Acc;
    Acc.ReplacedCaller = &F;
    if (TrialPass.shouldRemapAllocation(Root, Acc, M.getDataLayout())) {
      // A single field or a single record does not justify duplicating code.
      if (Root.StrideGCD <= Root.MaxElementBytes ||
          Root.Size <= Root.StrideGCD ||
          !TrialPass.performTransform(Root, Acc, M))
        return false;
      for (const Instruction &I : instructions(F)) {
        if (Pass.Allocations.contains(&I)) {
          auto *New = dyn_cast_or_null<Instruction>(Map.lookup(&I));
          if (!New || New->getFunction() != Trial)
            return false;
        }
      }
      commitTrial(F, *Trial, Map, Pass.Allocations, FAM);
      LDBG() << "Committed inline trial in " << F.getName();
      return true;
    }
    if (Acc.InlineCalls.empty())
      return false;
    Calls.assign(Acc.InlineCalls.begin(), Acc.InlineCalls.end());
  }
  return false;
}
} // namespace

bool ArrayRemappingPass::runThePass(Module &M, ModuleAnalysisManager &AM) {
  if (!EnableArrayRemapping) {
    LDBG() << "[INFO] Array remapping disabled via flag.";
    return false;
  }

  auto &FAM = AM.getResult<FunctionAnalysisManagerModuleProxy>(M).getManager();
  auto GetTLI = [&FAM](Function &F) -> const TargetLibraryInfo & {
    return FAM.getResult<TargetLibraryAnalysis>(F);
  };

  GetSE = [&FAM](Function &F) -> ScalarEvolution & {
    return FAM.getResult<ScalarEvolutionAnalysis>(F);
  };

  GetLI = [&FAM](Function &F) -> LoopInfo & {
    return FAM.getResult<LoopAnalysis>(F);
  };

  GetMSSA = [&FAM](Function &F) -> MemorySSA & {
    return FAM.getResult<MemorySSAAnalysis>(F).getMSSA();
  };
  GetAA = [&FAM](Function &F) -> AAResults & {
    return FAM.getResult<AAManager>(F);
  };

  SmallVector<AllocationInfo> Objects;
  for (Function &F : M) {
    if (F.isDeclaration())
      continue;

    collectAllocations(Objects, F, GetTLI);
  }

  Allocations.clear();
  for (AllocationInfo &AI : Objects)
    Allocations[AI.Allocation] = &AI;
  unsigned RemainingBudget = InlineTrialBudget;

  bool Changed = false;

  for (auto &AI : Objects) {
    LDBG() << "[INFO] Found Allocation in Fn '"
           << AI.Allocation->getFunction()->getName()
           << "' with size: " << AI.Size << " Bytes:";
    LLVM_DEBUG(AI.Allocation->dump());

    // If we have already discovered and analyzed this Allocation via another,
    // then we have already made the decision for this allocation.
    if (AI.Sibling) {
      LDBG() << "[INFO] Allocation '" << AI.Allocation->getNameOrAsOperand()
             << "' already encountered as Sibling of Allocation '"
             << AI.Sibling->Allocation->getNameOrAsOperand() << "'\n";
      continue;
    }

    AccessInfo Acc;
    if (!shouldRemapAllocation(AI, Acc, M.getDataLayout())) {
      if (!Acc.InlineCalls.empty() &&
          tryInlineAndRemap(*this, AI, Acc, FAM, RemainingBudget)) {
        Changed = true;
        continue;
      }
      LDBG() << "[FAIL] Not safe to perform ArrayRemapping on Allocation '"
             << AI.Allocation->getNameOrAsOperand() << "'\n";
      continue;
    }

    LDBG() << "[INFO] Safe to perform ArrayRemapping on Allocation '"
           << AI.Allocation->getNameOrAsOperand() << "'\n";

    if (performTransform(AI, Acc, M)) {
      Changed = true;
      FAM.invalidate(*AI.Allocation->getFunction(), PreservedAnalyses::none());
    }
  }

  Allocations.clear();
  return Changed;
}

PreservedAnalyses ArrayRemappingPass::run(Module &M,
                                          ModuleAnalysisManager &AM) {
  bool Changed = runThePass(M, AM);
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
