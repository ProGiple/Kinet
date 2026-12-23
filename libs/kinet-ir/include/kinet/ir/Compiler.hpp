#pragma once

#include "kinet/frontend/Ast.hpp"
#include "kinet/ir/Bytecode.hpp"
#include "kinet/ir/Optimizer.hpp"
#include "kinet/sema/SemaContext.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kinet::ir {

struct CompileError {
    std::string message{};
    core::Span span{};
};

struct CompileResult {
    BytecodeModule module{};
    std::vector<CompileError> errors{};

    bool ok() const noexcept { return errors.empty(); }
};

class Compiler {
public:
    CompileResult compile(const frontend::Program& program, const sema::SemaContext& sema);
    CompileResult compile(const std::vector<const frontend::Program*>& programs, const sema::SemaContext& sema);
    CompileResult compileProcessors(const std::vector<const frontend::Program*>& programs, const sema::SemaContext& sema);

private:
    struct FieldLayout {
        uint8_t slotOffset = 0;
        uint8_t slots = 1;
        sema::TypeID type = sema::kErrorType;
        const frontend::FieldDecl* decl = nullptr;
        int16_t bitFieldIdx = -1;
    };

    struct ClassLayout {
        uint16_t classIdx = 0;
        uint16_t totalSlots = 0;
        std::unordered_map<std::string_view, FieldLayout> fields{};
        std::vector<FieldLayout> orderedFields{};
        std::vector<FieldLayout> scopedFields{};
        std::unordered_map<sema::TypeID, uint8_t> baseFieldOffsets{};
        std::unordered_map<std::string_view, uint16_t> enumEntrySlots{};
        std::unordered_map<std::string_view, uint16_t> staticFieldSlots{};
        std::optional<uint16_t> defaultCtorFuncIdx{};
        std::optional<uint16_t> userDtorFuncIdx{};
        std::optional<uint16_t> destroyFuncIdx{};
    };

    struct LazyExprInfo {
        uint16_t funcIdx = 0;
        uint16_t flagGlobal = 0;
        uint16_t valGlobal = 0;
        std::vector<std::pair<uint8_t, uint8_t>> captureRegSlots{};
    };

    struct LocalVar {
        std::string_view name{};
        sema::TypeID type = sema::kErrorType;
        uint8_t reg = 0;
        uint8_t slots = 1;
        bool isOwnedHeap = false;
        bool isManualHeap = false;
        bool isOwnedConcurrency = false;
        bool isGlobalStatic = false;
        uint16_t globalSlot = 0;
        const sema::MethodSig* lazyMethodSig = nullptr;
        std::optional<LazyExprInfo> lazyExpr{};
        uint32_t initIp = 0;
        bool isBoxedCell = false;
        uint16_t cellClassIdx = 0;
    };

    struct LazyMethodSlots {
        uint16_t flagGlobal = 0;
        uint16_t valGlobal = 0;
        uint16_t funcIdx = 0;
    };

    struct LoopContext {
        std::vector<size_t> breakPatches{};
        std::vector<size_t> continuePatches{};
        size_t scopeDepth = 0;
        size_t afterDepth = 0;
        uint32_t arenaDepth = 0;
        const frontend::Stmt* afterStmt = nullptr;
    };

    static std::string mangleMethod(std::string_view clsName, const sema::MethodSig& sig);
    std::string vtableKey(const sema::MethodSig& sig) const;
    std::string vtableKeyWithParamSubst(const sema::MethodSig& sig, sema::TypeID fromTid, sema::TypeID toTid) const;
    uint8_t slotWidth(sema::TypeID type) const noexcept;
    bool isHeapRefType(sema::TypeID type) const noexcept;
    sema::TypeID exprType(const frontend::Expr& expr) const noexcept;

    void buildClassLayouts(const std::vector<const frontend::Program*>& programs);
    void compileMarkLayouts(const std::vector<const frontend::Program*>& programs);
    uint32_t getOrRegisterReflectType(sema::TypeID tid);
    void populateRuntimeReflection(const std::vector<const frontend::Program*>& programs);
    void emitFieldInitializers(const ClassLayout& layout);
    void compileDefaultConstructor(const sema::ClassSymbol& cls, const ClassLayout& layout, uint16_t funcIdx);
    void compileDestroyWrapper(const sema::ClassSymbol& cls, const ClassLayout& layout, uint16_t funcIdx);
    void emitDestroyAndFree(uint8_t objReg, sema::TypeID objType, uint32_t line);
    void emitFrameClone(uint8_t dstReg, uint8_t srcReg, sema::TypeID frameType, bool allocOwned, uint32_t line);
    void compileEnumInit(const std::vector<const frontend::Program*>& programs, uint16_t funcIdx);
    void compileMethod(const sema::ClassSymbol& cls, const sema::MethodSig& sig, uint16_t funcIdx, uint8_t thisFieldOffset = 0);
    void populateVtables(const std::vector<const frontend::Program*>& programs);

    void compileStmt(const frontend::Stmt& stmt);
    void compileBlock(const frontend::BlockStmt& block);
    void compileVarDecl(const frontend::VarDeclStmt& decl, core::Span span);
    void compileIfStmt(const frontend::IfStmt& stmt);
    void compileWhileStmt(const frontend::WhileStmt& stmt, std::optional<uint8_t> iterCountReg = std::nullopt);
    void compileDoWhileStmt(const frontend::DoWhileStmt& stmt, std::optional<uint8_t> iterCountReg = std::nullopt);
    void compileForCStmt(const frontend::ForCStmt& stmt, std::optional<uint8_t> iterCountReg = std::nullopt);
    void compileForInStmt(const frontend::ForInStmt& stmt, std::optional<uint8_t> iterCountReg = std::nullopt);
    void compileReturnStmt(const frontend::ReturnStmt& stmt, core::Span span);
    void compileLoopControlStmt(const frontend::LoopControlStmt& stmt, core::Span span);
    void compileConstructStmt(const frontend::ConstructStmt& stmt, core::Span span);
    void compileTupleUnpackStmt(const frontend::TupleUnpackStmt& stmt, core::Span span);
    void compileArenaStmt(const frontend::ArenaStmt& stmt);
    void compileProvideStmt(const frontend::ProvideStmt& stmt);
    void compileTryStmt(const frontend::TryStmt& stmt);
    uint8_t compileExceptionalWrap(const frontend::ExceptionalWrapExpr& expr, uint8_t dst, sema::TypeID expectedType, core::Span span);
    void emitBoxValueIfNeeded(uint8_t dst, sema::TypeID targetType, uint8_t srcReg, sema::TypeID srcType, uint32_t line);
    bool needsPrimitiveBoxing(sema::TypeID targetType, sema::TypeID srcType) const noexcept;
    const ClassLayout* findBoxedClassLayout(sema::TypeID srcType) const noexcept;
    uint8_t compileWhen(const frontend::Expr& subject,
                        const std::vector<frontend::WhenBranch>& branches,
                        uint8_t dst,
                        sema::TypeID expectedType,
                        bool isExpr,
                        core::Span span);
    void emitDefersInScope(size_t scopeIdx, bool isReturn);

    uint8_t compileExpr(const frontend::Expr& expr,
                        std::optional<uint8_t> targetReg = std::nullopt,
                        sema::TypeID expectedType = sema::kErrorType,
                        bool allocOwned = false);
    uint8_t compileLiteral(const frontend::LiteralExpr& expr, uint8_t dst, sema::TypeID targetType, core::Span span);
    uint8_t compileUnary(const frontend::Expr& exprNode, const frontend::UnaryExpr& expr, uint8_t dst, core::Span span);
    uint8_t compileBinary(const frontend::Expr& exprNode, const frontend::BinaryExpr& expr, uint8_t dst, sema::TypeID expectedType, core::Span span);
    uint8_t compileCall(const frontend::CallExpr& expr,
                        uint8_t dst,
                        sema::TypeID callResultType,
                        bool allocOwned,
                        core::Span span);
    uint8_t compileNew(sema::TypeID clsType,
                       std::string_view typeName,
                       const std::vector<frontend::CallArg>* args,
                       const sema::MethodSig* ctorSig,
                       uint8_t dst,
                       bool allocOwned,
                       core::Span span);
    uint8_t compileArrayLiteral(const frontend::ArrayLiteralExpr& expr,
                                uint8_t dst,
                                sema::TypeID arrType,
                                bool allocOwned,
                                core::Span span);
    uint8_t compileTupleExpr(const frontend::TupleExpr& expr,
                             uint8_t dst,
                             sema::TypeID expectedType,
                             core::Span span);
    static bool isHandleClass(std::string_view clsName) noexcept;
    uint8_t compileCast(const frontend::Expr& fullExpr, const frontend::CastExpr& expr, uint8_t dst, sema::TypeID expectedType, core::Span span);
    uint16_t registerExternFunc(std::string_view symbolName,
                                std::string_view libPath,
                                sema::TypeID retType,
                                const std::vector<sema::TypeID>& paramTypes);
    uint8_t compileExternCall(uint16_t extIdx,
                              sema::TypeID retType,
                              const std::vector<sema::TypeID>& paramTypes,
                              const std::vector<frontend::CallArg>* args,
                              uint8_t dst,
                              core::Span span);
    uint8_t compileHostCall(const sema::MethodSig& sig,
                            std::optional<uint8_t> receiverReg,
                            const std::vector<frontend::CallArg>* args,
                            uint8_t dst,
                            core::Span span,
                            bool packVararg = false,
                            sema::TypeID expectedRetType = sema::kErrorType);
    uint8_t compileZeroArgCall(const sema::MethodSig& sig,
                               std::optional<uint8_t> receiverReg,
                               uint8_t dst,
                               core::Span span,
                               bool forceDirect = false,
                               const frontend::Expr* callSite = nullptr);
    uint8_t compileMethodCallWithRecv(const sema::MethodSig& sig,
                                      std::optional<uint8_t> receiverReg,
                                      const std::vector<frontend::CallArg>& args,
                                      const frontend::Expr* callSite,
                                      uint8_t dst,
                                      core::Span span,
                                      bool useVirtual,
                                      bool packVararg);
    uint8_t compileCascade(const frontend::Expr& exprNode,
                           const frontend::CascadeExpr& expr,
                           uint8_t dst,
                           sema::TypeID targetType,
                           bool allocOwned,
                           core::Span span);
    uint8_t compileLambdaExpr(const frontend::LambdaExpr& expr, uint8_t dst, bool allocOwned, core::Span span);
    uint8_t compileMethodRef(const frontend::Expr& expr, const sema::SemaContext::MethodRefTarget& mr, uint8_t dst, bool allocOwned);
    uint8_t compileCopyExpr(const frontend::CopyExpr& expr, uint8_t dst, bool allocOwned, core::Span span);
    void compileFieldInits(sema::TypeID targetType, uint8_t objReg, const std::vector<frontend::CallArg>& inits, core::Span span);
    uint8_t compileConcurrencyCall(sema::TypeID objType,
                                   std::string_view methodName,
                                   const frontend::Expr* objExpr,
                                   const std::vector<frontend::CallArg>* args,
                                   uint8_t dst,
                                   core::Span span,
                                   std::optional<uint8_t> precompiledObjReg = std::nullopt);
    std::optional<uint8_t> tryCompileConcurrencyIntrinsic(const sema::MethodSig& sig,
                                                          std::optional<uint8_t> receiverReg,
                                                          const std::vector<frontend::CallArg>* args,
                                                          uint8_t dst,
                                                          core::Span span);
    uint8_t concurrencyElemKind(sema::TypeID elemType) const noexcept;
    bool isThreadClassOrSubclass(const sema::ClassSymbol& cls) const noexcept;
    std::optional<int64_t> tryEvalConstInt(const frontend::Expr& expr) const noexcept;
    std::optional<double> tryEvalConstDouble(const frontend::Expr& expr) const noexcept;
    std::optional<bool> tryEvalConstBool(const frontend::Expr& expr) const noexcept;
    size_t estimateStaticArenaBytes(const frontend::Stmt& stmt) const noexcept;
    void emitToString(uint8_t dstStr, uint8_t srcReg, sema::TypeID srcType, uint32_t line);

    const ClassLayout* findLayout(sema::TypeID type) const noexcept;
    const FieldLayout* findFieldLayout(sema::TypeID objType, std::string_view fieldName) const noexcept;

    void emit(uint32_t inst, uint32_t line);
    size_t emitJump(OpCode op, uint8_t reg, uint32_t line);
    void patchJump(size_t pos, size_t target);
    void emitIntConst(uint8_t dst, int64_t value, uint32_t line);
    void emitBitIntNormalize(uint8_t reg, sema::TypeID tid, uint32_t line);
    void emitFloatConst(uint8_t dst, double value, uint32_t line);
    uint16_t allocGlobalSlots(sema::TypeID type);
    void emitLoadGlobal(uint8_t dstReg, uint16_t globalSlot, uint8_t slots, uint32_t line);
    void emitSetGlobal(uint8_t srcReg, uint16_t globalSlot, uint8_t slots, uint32_t line);

    uint8_t allocRegs(uint8_t count);
    void pushScope();
    void popScope(uint32_t line);
    void emitLocalCleanup(const LocalVar& v, uint32_t line, bool isInnerScope);
    void emitScopeCleanupDownTo(size_t targetDepth, uint32_t line);
    void emitActiveAftersDownTo(size_t targetDepth);
    LocalVar* findLocal(std::string_view name) noexcept;
    LocalVar& declareLocal(std::string_view name, sema::TypeID type, bool isOwnedHeap = false, bool isManualHeap = false);

    const sema::MethodSig* resolveZeroArgMethod(sema::TypeID receiverType,
                                                std::string_view name,
                                                std::optional<std::string_view> unifier,
                                                sema::TypeID expectedRet) const noexcept;

    void reportError(std::string message, core::Span span);

    const sema::SemaContext* sema_ = nullptr;
    BytecodeModule module_{};
    std::vector<CompileError> errors_{};
    std::unordered_map<const sema::MethodSig*, uint16_t> sigToFuncIdx_{};
    std::unordered_map<sema::TypeID, ClassLayout> layouts_{};
    std::unordered_map<const sema::MethodSig*, LazyMethodSlots> lazyMethodSlots_{};
    std::unordered_map<sema::TypeID, uint32_t> reflectTypeMap_{};
    bool isProcessorCompile_ = false;
    bool includeCoreEnums_ = false;

    const sema::ClassSymbol* currentClass_ = nullptr;
    const sema::MethodSig* currentMethod_ = nullptr;
    FunctionChunk* chunk_ = nullptr;
    bool hasThisReg_ = false;
    uint8_t thisFieldOffset_ = 0;
    uint32_t nextLambdaId_ = 0;
    uint32_t arenaDepth_ = 0;
    std::optional<uint8_t> deferCounterReg_{};
    uint32_t nextDeferOrder_ = 0;
    uint32_t currentActiveDeferOrder_ = 0;
    std::vector<uint32_t> scopeDeferBaseOrder_{};
    std::vector<std::pair<uint32_t, const frontend::DeferStmt*>> methodUnwindDefers_{};
    std::vector<std::unordered_map<std::string_view, sema::TypeID>> narrowedUnionRegs_{};

    uint8_t regTop_ = 0;
    uint8_t maxTempReg_ = 0;
    std::vector<std::vector<LocalVar>> scopes_{};
    std::vector<LoopContext> loops_{};
    struct WhenCompileCtx {
        uint8_t dstReg = 0;
        sema::TypeID resultType = sema::kErrorType;
        std::vector<size_t>* endJumps = nullptr;
    };

    std::vector<const frontend::Stmt*> activeAfters_{};
    std::vector<std::vector<const frontend::DeferStmt*>> deferScopes_{};
    std::vector<WhenCompileCtx> whenStack_{};
    struct LambdaCaptureSlot {
        uint8_t slotOffset = 0;
        uint8_t slots = 1;
        sema::TypeID type = sema::kErrorType;
        bool isBoxedCell = false;
        uint16_t cellClassIdx = 0;
    };
    std::unordered_map<sema::TypeID, uint16_t> cellClassCache_{};
    uint16_t getOrCreateCellClass(sema::TypeID valType);
    void emitCellLoad(uint8_t dst, uint8_t cellReg, sema::TypeID valType, core::Span span);
    void emitCellStore(uint8_t cellReg, sema::TypeID valType, uint8_t valReg, core::Span span);
    std::unordered_map<std::string_view, LambdaCaptureSlot> activeLambdaCaptures_{};
    std::optional<uint8_t> outerThisCaptureSlot_{};
    const sema::ClassSymbol* outerThisCaptureClass_ = nullptr;
};

}