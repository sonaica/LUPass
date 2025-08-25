#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"

using namespace llvm;

struct LUPass : public PassInfoMixin<LUPass> {
  PreservedAnalyses run(Loop &L, LoopAnalysisManager &LAM,
                        LoopStandardAnalysisResults &LSAR, LPMUpdater &LPMU) {
    loopSimplifyForm(L, LSAR);
    if (doPass(L, LSAR)) {
      return PreservedAnalyses::none();
    }
    return PreservedAnalyses::all();
  }

private:
  void loopSimplifyForm(Loop &L, LoopStandardAnalysisResults &LSAR);
  std::vector<BranchInst *> findConditions(Loop &L);
  bool isInvariantCondition(Instruction *Inst, Loop &L);
  bool doPass(Loop &L, LoopStandardAnalysisResults &LSAR);
  BasicBlock *cloneLoop(Loop &L, BasicBlock *InsertBefore);
};

void LUPass::loopSimplifyForm(Loop &L, LoopStandardAnalysisResults &LSAR) {
  if (!L.isLoopSimplifyForm())
    simplifyLoop(&L, &LSAR.DT, &LSAR.LI, nullptr, nullptr, nullptr, false);
  return;
}

bool LUPass::isInvariantCondition(Instruction *Inst, Loop &L) {
  BranchInst *BI = dyn_cast<BranchInst>(Inst);
  if (!BI || !BI->isConditional()) {
    return false;
  }

  Value *condition = BI->getCondition();
  if (L.isLoopInvariant(condition)) {
    PHINode *PHICondition = dyn_cast<PHINode>(condition);
    if (PHICondition)
      return false;
    if (Instruction *condInst = dyn_cast<Instruction>(condition)) {
      for (Value *op : condInst->operands()) {
        if (!L.isLoopInvariant(op)) {
          return false;
        }
      }
    }
    return true;
  }
  return false;
}

std::vector<BranchInst *> LUPass::findConditions(Loop &L) {
  std::vector<BranchInst *> conditions;
  for (BasicBlock *BB : L.blocks()) {
    for (Instruction &inst : *BB) {
      if (isInvariantCondition(&inst, L)) {
        conditions.push_back(dyn_cast<BranchInst>(&inst));
      }
    }
  }
  return conditions;
}

BasicBlock *LUPass::cloneLoop(Loop &L, BasicBlock *InsertBefore) {
  Function *F = L.getHeader()->getParent();
  LLVMContext &context = F->getContext();
  BasicBlock *preHeader = L.getLoopPreheader();

  if (!preHeader) {
    return nullptr;
  }

  BasicBlock *clonedPreHeader =
      BasicBlock::Create(context, "cloned-preheader", F);
  BasicBlock *header = L.getHeader();
  BasicBlock *clonedHeader = BasicBlock::Create(context, "cloned-header", F);

  IRBuilder<> headerBuilder(clonedHeader);

  for (Instruction &inst : *header) {
    if (inst.isTerminator())
      continue;
    Instruction *clonedInst = inst.clone();
    headerBuilder.Insert(clonedInst);
  }

  IRBuilder<> preHeaderBuilder(clonedPreHeader);
  preHeaderBuilder.CreateBr(clonedHeader);

  clonedHeader->moveAfter(clonedPreHeader);

  return clonedPreHeader;
}

bool LUPass::doPass(Loop &L, LoopStandardAnalysisResults &LSAR) {
  std::vector<BranchInst *> branches = findConditions(L);
  bool result = false;
  for (int i = 0; i < branches.size(); ++i) {
    Function *F = L.getHeader()->getParent();
    LLVMContext &context = F->getContext();

    BasicBlock *preHeader = L.getLoopPreheader();
    if (!preHeader) {
      continue;
    }

    BasicBlock *newPreheader =
        BasicBlock::Create(context, "unswitched-preheader", F);
    BasicBlock *thenBranch = BasicBlock::Create(context, "then-branch", F);
    BasicBlock *elseBranch = BasicBlock::Create(context, "else-branch", F);

    IRBuilder<> Builder(newPreheader);
    Builder.CreateCondBr(branches[i]->getCondition(), thenBranch, elseBranch);
    Builder.SetInsertPoint(thenBranch);
    Builder.CreateBr(preHeader);

    Builder.SetInsertPoint(elseBranch);
    BasicBlock *clonedHeader = cloneLoop(L, preHeader);

    BasicBlock *branchSucc = branches[i]->getSuccessor(0);
    branches[i]->eraseFromParent();
    BranchInst::Create(branchSucc, preHeader);

    for (Instruction &inst : *clonedHeader) {
      if (BranchInst *clonedBranch = dyn_cast<BranchInst>(&inst)) {
        if (clonedBranch->isConditional()) {
          BasicBlock *clonedSucc = clonedBranch->getSuccessor(1);
          clonedBranch->eraseFromParent();
          BranchInst::Create(clonedSucc, clonedHeader);
          break;
        }
      }
    }
    result = true;
  }
  return result;
}

extern "C" PassPluginLibraryInfo llvmGetPassPluginInfo() {
  return {.APIVersion = LLVM_PLUGIN_API_VERSION,
          .PluginName = "LUPass",
          .PluginVersion = LLVM_VERSION_STRING,
          .RegisterPassBuilderCallbacks = [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "lu-pass") {
                    FPM.addPass(createFunctionToLoopPassAdaptor(LUPass()));
                    return true;
                  }
                  return false;
                });
          }};
}