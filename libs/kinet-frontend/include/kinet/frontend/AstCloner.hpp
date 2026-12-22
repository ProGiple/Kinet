#pragma once

#include "kinet/frontend/Ast.hpp"

#include <memory>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace kinet::frontend {

class AstCloner {
public:
    using TypeSubstMap = std::unordered_map<std::string_view, TypeRef>;

    static TypeRef cloneTypeRef(const TypeRef& src, const TypeSubstMap& subst) {
        if (!src.isTuple && !src.isUnion && !src.isIntersection && src.bitWidth == 0) {
            if (auto it = subst.find(src.name); it != subst.end()) {
                TypeRef res = cloneTypeRef(it->second, {});
                res.span = src.span;
                if (src.isArray && !it->second.isArray) {
                    res.elemNullable = it->second.isNullable;
                    res.elemNonNull  = it->second.isNonNull;
                    res.isArray      = true;
                    res.isNullable   = src.isNullable;
                    res.isNonNull    = src.isNonNull;
                } else {
                    res.isArray      = res.isArray || src.isArray;
                    if (src.isNullable) {
                        res.isNullable = true;
                        res.isNonNull  = false;
                    } else if (src.isNonNull) {
                        res.isNonNull  = true;
                        res.isNullable = false;
                    }
                }
                res.isExceptional = res.isExceptional || src.isExceptional;
                res.isExactType   = res.isExactType || src.isExactType;
                if (src.memoryColor) res.memoryColor = src.memoryColor;
                if (!src.phaseNames.empty()) res.phaseNames = src.phaseNames;
                return res;
            }
        }
        TypeRef out = src;
        out.typeArgs.clear();
        out.typeArgs.reserve(src.typeArgs.size());
        for (const auto& ta : src.typeArgs) {
            out.typeArgs.push_back(cloneTypeRef(ta, subst));
        }
        return out;
    }

    static CallArg cloneCallArg(const CallArg& a, const TypeSubstMap& subst) {
        return CallArg{
            .name = a.name,
            .value = cloneExpr(a.value.get(), subst),
            .span = a.span
        };
    }

    static Mark cloneMark(const Mark& m, const TypeSubstMap& subst) {
        Mark out;
        out.span = m.span;
        out.name = m.name;
        out.args.reserve(m.args.size());
        for (const auto& a : m.args) out.args.push_back(cloneCallArg(a, subst));
        return out;
    }

    static WhenBranch cloneWhenBranch(const WhenBranch& b, const TypeSubstMap& subst) {
        WhenBranch out;
        out.span = b.span;
        out.isOther = b.isOther;
        for (const auto& p : b.patterns) out.patterns.push_back(cloneExpr(p.get(), subst));
        if (b.typePattern) out.typePattern = cloneTypeRef(*b.typePattern, subst);
        out.typeBinding = b.typeBinding;
        out.phasePattern = b.phasePattern;
        out.guard = cloneExpr(b.guard.get(), subst);
        out.body = cloneStmt(b.body.get(), subst);
        out.exprBody = cloneExpr(b.exprBody.get(), subst);
        return out;
    }

    static ExprPtr cloneExpr(const Expr* src, const TypeSubstMap& subst) {
        if (!src) return nullptr;
        const core::Span sp = src->span;
        return std::visit([&](const auto& node) -> ExprPtr {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, LiteralExpr>) {
                return makeExpr(sp, LiteralExpr{node.kind, node.value});
            } else if constexpr (std::is_same_v<T, IdentExpr>) {
                return makeExpr(sp, IdentExpr{node.name});
            } else if constexpr (std::is_same_v<T, GroupingExpr>) {
                return makeExpr(sp, GroupingExpr{cloneExpr(node.inner.get(), subst)});
            } else if constexpr (std::is_same_v<T, UnaryExpr>) {
                return makeExpr(sp, UnaryExpr{node.op, cloneExpr(node.operand.get(), subst), node.isPostfix});
            } else if constexpr (std::is_same_v<T, BinaryExpr>) {
                return makeExpr(sp, BinaryExpr{cloneExpr(node.left.get(), subst), node.op, cloneExpr(node.right.get(), subst)});
            } else if constexpr (std::is_same_v<T, TernaryExpr>) {
                return makeExpr(sp, TernaryExpr{cloneExpr(node.condition.get(), subst), cloneExpr(node.thenExpr.get(), subst), cloneExpr(node.elseExpr.get(), subst)});
            } else if constexpr (std::is_same_v<T, MemberExpr>) {
                return makeExpr(sp, MemberExpr{cloneExpr(node.object.get(), subst), node.member, node.isNullSafe});
            } else if constexpr (std::is_same_v<T, IndexExpr>) {
                return makeExpr(sp, IndexExpr{cloneExpr(node.object.get(), subst), cloneExpr(node.index.get(), subst)});
            } else if constexpr (std::is_same_v<T, CallExpr>) {
                CallExpr ce;
                ce.callee = cloneExpr(node.callee.get(), subst);
                ce.genericArgs.reserve(node.genericArgs.size());
                for (const auto& ga : node.genericArgs) ce.genericArgs.push_back(cloneTypeRef(ga, subst));
                ce.isFlowCall = node.isFlowCall;
                ce.args.reserve(node.args.size());
                for (const auto& a : node.args) ce.args.push_back(cloneCallArg(a, subst));
                return makeExpr(sp, std::move(ce));
            } else if constexpr (std::is_same_v<T, NewExpr>) {
                NewExpr ne{cloneTypeRef(node.type, subst), node.unifier,
                    node.arraySize ? cloneExpr(node.arraySize.get(), subst) : nullptr};
                ne.isInferredType = node.isInferredType;
                ne.fieldInits.reserve(node.fieldInits.size());
                for (const auto& a : node.fieldInits) ne.fieldInits.push_back(cloneCallArg(a, subst));
                return makeExpr(sp, std::move(ne));
            } else if constexpr (std::is_same_v<T, UnifierExpr>) {
                return makeExpr(sp, UnifierExpr{cloneExpr(node.target.get(), subst), node.unifier});
            } else if constexpr (std::is_same_v<T, CastExpr>) {
                return makeExpr(sp, CastExpr{cloneExpr(node.expr.get(), subst), cloneTypeRef(node.targetType, subst), node.binding});
            } else if constexpr (std::is_same_v<T, ArrayLiteralExpr>) {
                ArrayLiteralExpr ae;
                ae.elements.reserve(node.elements.size());
                for (const auto& e : node.elements) ae.elements.push_back(cloneExpr(e.get(), subst));
                return makeExpr(sp, std::move(ae));
            } else if constexpr (std::is_same_v<T, TupleExpr>) {
                TupleExpr te;
                te.elements.reserve(node.elements.size());
                for (const auto& e : node.elements) te.elements.push_back(cloneExpr(e.get(), subst));
                return makeExpr(sp, std::move(te));
            } else if constexpr (std::is_same_v<T, BuiltinOpExpr>) {
                BuiltinOpExpr bo;
                bo.opName = node.opName;
                bo.target = node.target;
                if (node.targetType) bo.targetType = cloneTypeRef(*node.targetType, subst);
                return makeExpr(sp, std::move(bo));
            } else if constexpr (std::is_same_v<T, FunExpr>) {
                return makeExpr(sp, FunExpr{cloneExpr(node.target.get(), subst)});
            } else if constexpr (std::is_same_v<T, LoopExpr>) {
                return makeExpr(sp, LoopExpr{cloneStmt(node.loop.get(), subst)});
            } else if constexpr (std::is_same_v<T, RangeExpr>) {
                return makeExpr(sp, RangeExpr{cloneExpr(node.start.get(), subst), cloneExpr(node.end.get(), subst), node.isExclusive});
            } else if constexpr (std::is_same_v<T, WhenExpr>) {
                WhenExpr we;
                we.subject = cloneExpr(node.subject.get(), subst);
                for (const auto& b : node.branches) we.branches.push_back(cloneWhenBranch(b, subst));
                return makeExpr(sp, std::move(we));
            } else if constexpr (std::is_same_v<T, CopyExpr>) {
                CopyExpr ce{cloneExpr(node.operand.get(), subst)};
                ce.fieldInits.reserve(node.fieldInits.size());
                for (const auto& a : node.fieldInits) ce.fieldInits.push_back(cloneCallArg(a, subst));
                return makeExpr(sp, std::move(ce));
            } else if constexpr (std::is_same_v<T, WaitExpr>) {
                return makeExpr(sp, WaitExpr{cloneExpr(node.operand.get(), subst)});
            } else if constexpr (std::is_same_v<T, LambdaExpr>) {
                LambdaExpr le;
                for (const auto& lm : node.methods) {
                    LambdaMethod m;
                    m.span = lm.span;
                    m.name = lm.name;
                    m.params = lm.params;
                    m.body = cloneStmt(lm.body.get(), subst);
                    m.exprBody = cloneExpr(lm.exprBody.get(), subst);
                    le.methods.push_back(std::move(m));
                }
                return makeExpr(sp, std::move(le));
            } else if constexpr (std::is_same_v<T, ExceptionalWrapExpr>) {
                return makeExpr(sp, ExceptionalWrapExpr{cloneExpr(node.inner.get(), subst)});
            } else if constexpr (std::is_same_v<T, CascadeExpr>) {
                CascadeExpr ce;
                ce.target = cloneExpr(node.target.get(), subst);
                ce.member = node.member;
                ce.assignOp = node.assignOp;
                ce.assignRhs = cloneExpr(node.assignRhs.get(), subst);
                ce.hasFlowArgs = node.hasFlowArgs;
                for (const auto& a : node.args) ce.args.push_back(cloneCallArg(a, subst));
                return makeExpr(sp, std::move(ce));
            }
        }, src->node);
    }

    static StmtPtr cloneStmt(const Stmt* src, const TypeSubstMap& subst) {
        if (!src) return nullptr;
        const core::Span sp = src->span;
        StmtPtr res = std::visit([&](const auto& node) -> StmtPtr {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, BlockStmt>) {
                BlockStmt bs;
                bs.statements.reserve(node.statements.size());
                for (const auto& s : node.statements) bs.statements.push_back(cloneStmt(s.get(), subst));
                return makeStmt(sp, std::move(bs));
            } else if constexpr (std::is_same_v<T, VarDeclStmt>) {
                VarDeclStmt vd;
                vd.name = node.name;
                if (node.type) vd.type = cloneTypeRef(*node.type, subst);
                vd.initializer = cloneExpr(node.initializer.get(), subst);
                vd.isLock = node.isLock;
                vd.isLink = node.isLink;
                vd.isCopy = node.isCopy;
                vd.isNonNullName = node.isNonNullName;
                vd.isClassManage = node.isClassManage;
                vd.isLazy = node.isLazy;
                vd.memoryColor = node.memoryColor;
                return makeStmt(sp, std::move(vd));
            } else if constexpr (std::is_same_v<T, ExprStmt>) {
                return makeStmt(sp, ExprStmt{cloneExpr(node.expr.get(), subst)});
            } else if constexpr (std::is_same_v<T, IfStmt>) {
                IfStmt is;
                for (const auto& b : node.branches) {
                    is.branches.push_back(IfBranch{b.span, cloneExpr(b.condition.get(), subst), cloneStmt(b.body.get(), subst)});
                }
                is.elseBranch = cloneStmt(node.elseBranch.get(), subst);
                is.afterBranch = cloneStmt(node.afterBranch.get(), subst);
                return makeStmt(sp, std::move(is));
            } else if constexpr (std::is_same_v<T, WhileStmt>) {
                return makeStmt(sp, WhileStmt{cloneExpr(node.condition.get(), subst), cloneStmt(node.body.get(), subst), cloneStmt(node.elseBranch.get(), subst), cloneStmt(node.afterBranch.get(), subst)});
            } else if constexpr (std::is_same_v<T, DoWhileStmt>) {
                return makeStmt(sp, DoWhileStmt{cloneStmt(node.body.get(), subst), cloneExpr(node.condition.get(), subst), cloneStmt(node.afterBranch.get(), subst)});
            } else if constexpr (std::is_same_v<T, ForCStmt>) {
                return makeStmt(sp, ForCStmt{cloneStmt(node.init.get(), subst), cloneExpr(node.condition.get(), subst), cloneExpr(node.step.get(), subst), cloneStmt(node.body.get(), subst), cloneStmt(node.elseBranch.get(), subst), cloneStmt(node.afterBranch.get(), subst)});
            } else if constexpr (std::is_same_v<T, ForInStmt>) {
                return makeStmt(sp, ForInStmt{node.varName, cloneExpr(node.startOrIterable.get(), subst), cloneExpr(node.rangeEnd.get(), subst), cloneExpr(node.step.get(), subst), node.isExclusive, node.isReverse, cloneStmt(node.body.get(), subst), cloneStmt(node.elseBranch.get(), subst), cloneStmt(node.afterBranch.get(), subst)});
            } else if constexpr (std::is_same_v<T, TryStmt>) {
                TryStmt ts;
                ts.errorVar = node.errorVar;
                ts.body = cloneStmt(node.body.get(), subst);
                for (const auto& c : node.catches) {
                    ts.catches.push_back(IfBranch{c.span, cloneExpr(c.condition.get(), subst), cloneStmt(c.body.get(), subst)});
                }
                ts.elseBranch = cloneStmt(node.elseBranch.get(), subst);
                ts.afterBranch = cloneStmt(node.afterBranch.get(), subst);
                return makeStmt(sp, std::move(ts));
            } else if constexpr (std::is_same_v<T, DeleteStmt>) {
                return makeStmt(sp, DeleteStmt{cloneExpr(node.target.get(), subst)});
            } else if constexpr (std::is_same_v<T, ReturnStmt>) {
                ReturnStmt rs;
                for (const auto& v : node.values) rs.values.push_back(cloneExpr(v.get(), subst));
                return makeStmt(sp, std::move(rs));
            } else if constexpr (std::is_same_v<T, LoopControlStmt>) {
                return makeStmt(sp, LoopControlStmt{node.kind, node.loopIndex});
            } else if constexpr (std::is_same_v<T, EnsureStmt>) {
                return makeStmt(sp, EnsureStmt{cloneExpr(node.condition.get(), subst)});
            } else if constexpr (std::is_same_v<T, DeferStmt>) {
                return makeStmt(sp, DeferStmt{node.kind, cloneStmt(node.body.get(), subst)});
            } else if constexpr (std::is_same_v<T, ThatStmt>) {
                return makeStmt(sp, ThatStmt{cloneExpr(node.value.get(), subst)});
            } else if constexpr (std::is_same_v<T, WhenStmt>) {
                WhenStmt ws;
                ws.subject = cloneExpr(node.subject.get(), subst);
                for (const auto& b : node.branches) ws.branches.push_back(cloneWhenBranch(b, subst));
                return makeStmt(sp, std::move(ws));
            } else if constexpr (std::is_same_v<T, ConstructStmt>) {
                ConstructStmt cs;
                cs.baseName = node.baseName;
                cs.unifier = node.unifier;
                for (const auto& a : node.args) cs.args.push_back(cloneCallArg(a, subst));
                return makeStmt(sp, std::move(cs));
            } else if constexpr (std::is_same_v<T, TupleUnpackStmt>) {
                TupleUnpackStmt tu;
                for (const auto& t : node.targets) {
                    TupleUnpackTarget nt;
                    nt.name = t.name;
                    if (t.type) nt.type = cloneTypeRef(*t.type, subst);
                    nt.span = t.span;
                    tu.targets.push_back(std::move(nt));
                }
                tu.initializer = cloneExpr(node.initializer.get(), subst);
                return makeStmt(sp, std::move(tu));
            } else if constexpr (std::is_same_v<T, ArenaStmt>) {
                return makeStmt(sp, ArenaStmt{cloneExpr(node.sizeExpr.get(), subst), cloneStmt(node.body.get(), subst)});
            } else if constexpr (std::is_same_v<T, ProvideStmt>) {
                ProvideStmt ps;
                for (const auto& e : node.entries) {
                    ps.entries.push_back(ProvideEntry{e.path, cloneExpr(e.value.get(), subst), e.span});
                }
                ps.body = cloneStmt(node.body.get(), subst);
                return makeStmt(sp, std::move(ps));
            }
        }, src->node);
        for (const auto& m : src->marks) res->marks.push_back(cloneMark(m, subst));
        return res;
    }

    static std::unique_ptr<ClassDecl> cloneClassDecl(const ClassDecl& src,
                                                     std::string_view newName,
                                                     const TypeSubstMap& subst) {
        auto out = std::make_unique<ClassDecl>();
        for (const auto& m : src.marks) out->marks.push_back(cloneMark(m, subst));
        out->accessModifier = src.accessModifier;
        out->memoryColor = src.memoryColor;
        out->isFrame = src.isFrame;
        out->isContract = src.isContract;
        out->isLambdaContract = src.isLambdaContract;
        out->isTemplate = src.isTemplate;
        out->isEnum = src.isEnum;
        out->isMark = src.isMark;
        out->isMarkProcessor = src.isMarkProcessor;
        out->isProps = src.isProps;
        out->isSealed = src.isSealed;
        out->isLock = src.isLock;
        out->isSharedPhase = src.isSharedPhase;
        out->phases = src.phases;
        out->name = newName;
        out->frameBase = src.frameBase;
        out->frameOps = src.frameOps;

        for (const auto& inh : src.inheritances) {
            InheritanceDecl ni;
            ni.span = inh.span;
            ni.kind = inh.kind;
            ni.target = inh.target;
            ni.accessModifier = inh.accessModifier;
            for (const auto& b : inh.bases) ni.bases.push_back(cloneTypeRef(b, subst));
            out->inheritances.push_back(std::move(ni));
        }

        for (const auto& f : src.fields) {
            FieldDecl nf;
            for (const auto& m : f.marks) nf.marks.push_back(cloneMark(m, subst));
            nf.accessModifier = f.accessModifier;
            nf.isClassManage = f.isClassManage;
            nf.isLock = f.isLock;
            nf.isEmbody = f.isEmbody;
            nf.isChain = f.isChain;
            nf.memoryColor = f.memoryColor;
            nf.name = f.name;
            if (f.type) nf.type = cloneTypeRef(*f.type, subst);
            nf.initializer = cloneExpr(f.initializer.get(), subst);
            out->fields.push_back(std::move(nf));
        }

        for (const auto& m : src.methods) {
            out->methods.push_back(cloneMethodDecl(m, subst));
        }

        return out;
    }

    static MethodDecl cloneMethodDecl(const MethodDecl& m, const TypeSubstMap& subst, bool keepGenericParams = true) {
        MethodDecl nm;
        for (const auto& mk : m.marks) nm.marks.push_back(cloneMark(mk, subst));
        nm.accessModifier = m.accessModifier;
        nm.isClassManage = m.isClassManage;
        nm.isLock = m.isLock;
        nm.isOverride = m.isOverride;
        nm.isEmbody = m.isEmbody;
        nm.isAsync = m.isAsync;
        nm.isLazy = m.isLazy;
        nm.isProp = m.isProp;
        nm.isExtern = m.isExtern;
        nm.isConstructor = m.isConstructor;
        nm.isDestructor = m.isDestructor;
        nm.externLib = m.externLib;
        nm.requiredPhases = m.requiredPhases;
        nm.overrideQualifier = m.overrideQualifier;
        if (m.extensionTargetType) nm.extensionTargetType = cloneTypeRef(*m.extensionTargetType, subst);
        nm.name = m.name;
        if (keepGenericParams) {
            for (const auto& gp : m.genericParams) {
                GenericParam ngp;
                ngp.span = gp.span;
                for (const auto& mk : gp.marks) ngp.marks.push_back(cloneMark(mk, subst));
                ngp.name = gp.name;
                nm.genericParams.push_back(std::move(ngp));
            }
        }
        nm.unifier = m.unifier;
        for (const auto& rt : m.returnTypes) nm.returnTypes.push_back(cloneTypeRef(rt, subst));
        for (const auto& p : m.params) {
            ParamDecl np;
            np.span = p.span;
            for (const auto& mk : p.marks) np.marks.push_back(cloneMark(mk, subst));
            np.name = p.name;
            np.type = cloneTypeRef(p.type, subst);
            np.defaultValue = cloneExpr(p.defaultValue.get(), subst);
            np.isLock = p.isLock;
            np.isLink = p.isLink;
            np.isCopy = p.isCopy;
            np.isProvided = p.isProvided;
            np.memoryColor = p.memoryColor;
            nm.params.push_back(std::move(np));
        }
        for (const auto& gc : m.genericConstraints) {
            InheritanceDecl ng;
            ng.span = gc.span;
            ng.kind = gc.kind;
            ng.target = gc.target;
            ng.accessModifier = gc.accessModifier;
            for (const auto& b : gc.bases) ng.bases.push_back(cloneTypeRef(b, subst));
            nm.genericConstraints.push_back(std::move(ng));
        }
        for (const auto& req : m.requireExprs) nm.requireExprs.push_back(cloneExpr(req.get(), subst));
        nm.body = cloneStmt(m.body.get(), subst);
        return nm;
    }
};

}
