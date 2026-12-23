#include "kinet/sema/TypeChecker.hpp"
#include "kinet/core/Diagnostics.hpp"
#include "kinet/frontend/AstCloner.hpp"
#include "kinet/frontend/CHeaderParser.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>
#include <utility>
#include <variant>

namespace kinet::sema {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

bool isCompoundAssign(frontend::TokenKind op) noexcept {
    switch (op) {
        case frontend::TokenKind::PlusEq:
        case frontend::TokenKind::MinusEq:
        case frontend::TokenKind::StarEq:
        case frontend::TokenKind::SlashEq:
        case frontend::TokenKind::PercentEq:
        case frontend::TokenKind::ShlEq:
        case frontend::TokenKind::ShrEq:
        case frontend::TokenKind::QuestionEq:
            return true;
        default:
            return false;
    }
}

bool isNegativeIntLiteral(const frontend::Expr& expr) noexcept {
    const auto* unary = std::get_if<frontend::UnaryExpr>(&expr.node);
    if (!unary || unary->isPostfix || unary->op != frontend::TokenKind::Minus) return false;
    const auto* lit = std::get_if<frontend::LiteralExpr>(&unary->operand->node);
    return lit && lit->kind == frontend::TokenKind::IntLiteral;
}

bool isDefaultArgPlaceholder(const frontend::Expr& expr) noexcept {
    const auto* lit = std::get_if<frontend::LiteralExpr>(&expr.node);
    return lit && lit->kind == frontend::TokenKind::KwAny;
}

bool stmtAlwaysExits(const frontend::Stmt& stmt) noexcept {
    return std::visit(Overloaded{
        [](const frontend::ReturnStmt&)      { return true; },
        [](const frontend::LoopControlStmt&) { return true; },
        [](const frontend::BlockStmt& b) {
            for (const auto& s : b.statements) {
                if (stmtAlwaysExits(*s)) return true;
            }
            return false;
        },
        [](const auto&) { return false; }
    }, stmt.node);
}

void collectExprIdents(const frontend::Expr& expr,
                       std::unordered_set<std::string_view>& idents,
                       bool& hasCallOrMember) {
    std::visit(Overloaded{
        [&](const frontend::IdentExpr& e)    { idents.insert(e.name); },
        [&](const frontend::GroupingExpr& e) { collectExprIdents(*e.inner, idents, hasCallOrMember); },
        [&](const frontend::UnaryExpr& e)    { collectExprIdents(*e.operand, idents, hasCallOrMember); },
        [&](const frontend::BinaryExpr& e) {
            collectExprIdents(*e.left, idents, hasCallOrMember);
            collectExprIdents(*e.right, idents, hasCallOrMember);
        },
        [&](const frontend::TernaryExpr& e) {
            collectExprIdents(*e.condition, idents, hasCallOrMember);
            collectExprIdents(*e.thenExpr, idents, hasCallOrMember);
            collectExprIdents(*e.elseExpr, idents, hasCallOrMember);
        },
        [&](const frontend::CastExpr& e) { collectExprIdents(*e.expr, idents, hasCallOrMember); },
        [&](const frontend::MemberExpr&) { hasCallOrMember = true; },
        [&](const frontend::CallExpr&)   { hasCallOrMember = true; },
        [&](const frontend::FunExpr&)    { hasCallOrMember = true; },
        [&](const auto&) {}
    }, expr.node);
}

struct DeltaTrack {
    bool hasNonAdditive = false;
    bool hasPositive = false;
    bool hasNegative = false;
    bool hasZero = false;
    std::optional<int64_t> singleConstDelta{};
    bool multipleDistinctDeltas = false;

    void addConstDelta(int64_t d) {
        if (d > 0) hasPositive = true;
        else if (d < 0) hasNegative = true;
        else hasZero = true;
        if (!singleConstDelta) {
            singleConstDelta = d;
        } else if (*singleConstDelta != d) {
            multipleDistinctDeltas = true;
        }
    }
};

struct LoopScanInfo {
    bool hasExit = false;
    bool hasCall = false;
    bool hasLambda = false;
    std::unordered_set<std::string_view> mutated;
    std::unordered_set<std::string_view> passedToCall;
    std::unordered_map<std::string_view, DeltaTrack> deltas;
};

const frontend::Expr* unwrapGrouping(const frontend::Expr* e) noexcept {
    while (e) {
        if (const auto* g = std::get_if<frontend::GroupingExpr>(&e->node)) {
            e = g->inner.get();
        } else {
            break;
        }
    }
    return e;
}

std::optional<int64_t> evalConstIntExpr(const frontend::Expr& expr) noexcept {
    const frontend::Expr* e = unwrapGrouping(&expr);
    if (!e) return std::nullopt;
    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&e->node)) {
        if (lit->kind == frontend::TokenKind::IntLiteral) {
            int64_t v = 0;
            const auto [ptr, ec] = std::from_chars(lit->value.data(), lit->value.data() + lit->value.size(), v);
            if (ec == std::errc{} && ptr == lit->value.data() + lit->value.size()) return v;
        }
        return std::nullopt;
    }
    if (const auto* un = std::get_if<frontend::UnaryExpr>(&e->node)) {
        if (auto v = evalConstIntExpr(*un->operand)) {
            if (un->op == frontend::TokenKind::Minus) return -(*v);
            if (un->op == frontend::TokenKind::Plus)  return *v;
        }
        return std::nullopt;
    }
    if (const auto* bin = std::get_if<frontend::BinaryExpr>(&e->node)) {
        auto l = evalConstIntExpr(*bin->left);
        auto r = evalConstIntExpr(*bin->right);
        if (!l || !r) return std::nullopt;
        switch (bin->op) {
            case frontend::TokenKind::Plus:    return *l + *r;
            case frontend::TokenKind::Minus:   return *l - *r;
            case frontend::TokenKind::Star:    return *l * *r;
            case frontend::TokenKind::Slash:   return (*r != 0) ? std::optional<int64_t>(*l / *r) : std::nullopt;
            case frontend::TokenKind::Percent: return (*r != 0) ? std::optional<int64_t>(*l % *r) : std::nullopt;
            case frontend::TokenKind::Shl:     return (*r >= 0 && *r < 64) ? std::optional<int64_t>(*l << *r) : std::nullopt;
            case frontend::TokenKind::Shr:     return (*r >= 0 && *r < 64) ? std::optional<int64_t>(*l >> *r) : std::nullopt;
            case frontend::TokenKind::Amp:     return *l & *r;
            case frontend::TokenKind::Pipe:    return *l | *r;
            default: break;
        }
    }
    return std::nullopt;
}

bool isSamePureIdent(const frontend::Expr& a, const frontend::Expr& b) noexcept {
    const frontend::Expr* ua = unwrapGrouping(&a);
    const frontend::Expr* ub = unwrapGrouping(&b);
    if (!ua || !ub) return false;
    const auto* ia = std::get_if<frontend::IdentExpr>(&ua->node);
    const auto* ib = std::get_if<frontend::IdentExpr>(&ub->node);
    return ia && ib && ia->name == ib->name;
}

void scanExprForMutations(const frontend::Expr& expr, LoopScanInfo& info) {
    std::visit(Overloaded{
        [&](const frontend::GroupingExpr& e) { scanExprForMutations(*e.inner, info); },
        [&](const frontend::UnaryExpr& e) {
            if (e.op == frontend::TokenKind::PlusPlus || e.op == frontend::TokenKind::MinusMinus) {
                if (const auto* id = std::get_if<frontend::IdentExpr>(&e.operand->node)) {
                    info.mutated.insert(id->name);
                    info.deltas[id->name].addConstDelta(e.op == frontend::TokenKind::PlusPlus ? 1 : -1);
                }
            }
            scanExprForMutations(*e.operand, info);
        },
        [&](const frontend::BinaryExpr& e) {
            if (e.op == frontend::TokenKind::Assign || isCompoundAssign(e.op)) {
                if (const auto* id = std::get_if<frontend::IdentExpr>(&e.left->node)) {
                    const std::string_view v = id->name;
                    const auto rhsInt = evalConstIntExpr(*e.right);
                    bool isNoOp = false;
                    if (e.op == frontend::TokenKind::Assign) {
                        if (isSamePureIdent(*e.left, *e.right)) {
                            isNoOp = true;
                        } else if (const auto* rBin = std::get_if<frontend::BinaryExpr>(&unwrapGrouping(e.right.get())->node)) {
                            const bool leftIsV = isSamePureIdent(*e.left, *rBin->left);
                            const bool rightIsV = isSamePureIdent(*e.left, *rBin->right);
                            const auto cR = evalConstIntExpr(*rBin->right);
                            const auto cL = evalConstIntExpr(*rBin->left);
                            if (leftIsV && cR) {
                                if ((rBin->op == frontend::TokenKind::Plus || rBin->op == frontend::TokenKind::Minus) && *cR == 0) {
                                    isNoOp = true;
                                } else if ((rBin->op == frontend::TokenKind::Star || rBin->op == frontend::TokenKind::Slash) && *cR == 1) {
                                    isNoOp = true;
                                } else if (rBin->op == frontend::TokenKind::Plus) {
                                    info.deltas[v].addConstDelta(*cR);
                                } else if (rBin->op == frontend::TokenKind::Minus) {
                                    info.deltas[v].addConstDelta(-(*cR));
                                } else {
                                    info.deltas[v].hasNonAdditive = true;
                                }
                            } else if (rightIsV && cL && rBin->op == frontend::TokenKind::Plus) {
                                if (*cL == 0) isNoOp = true;
                                else info.deltas[v].addConstDelta(*cL);
                            } else {
                                info.deltas[v].hasNonAdditive = true;
                            }
                        } else {
                            info.deltas[v].hasNonAdditive = true;
                        }
                    } else if (e.op == frontend::TokenKind::PlusEq) {
                        if (rhsInt && *rhsInt == 0) isNoOp = true;
                        else if (rhsInt) info.deltas[v].addConstDelta(*rhsInt);
                        else info.deltas[v].hasNonAdditive = true;
                    } else if (e.op == frontend::TokenKind::MinusEq) {
                        if (rhsInt && *rhsInt == 0) isNoOp = true;
                        else if (rhsInt) info.deltas[v].addConstDelta(-(*rhsInt));
                        else info.deltas[v].hasNonAdditive = true;
                    } else if (e.op == frontend::TokenKind::StarEq || e.op == frontend::TokenKind::SlashEq) {
                        if (rhsInt && *rhsInt == 1) isNoOp = true;
                        else info.deltas[v].hasNonAdditive = true;
                    } else {
                        info.deltas[v].hasNonAdditive = true;
                    }
                    if (!isNoOp) {
                        info.mutated.insert(v);
                    }
                }
            }
            scanExprForMutations(*e.left, info);
            scanExprForMutations(*e.right, info);
        },
        [&](const frontend::CallExpr& e) {
            info.hasCall = true;
            scanExprForMutations(*e.callee, info);
            for (const auto& arg : e.args) {
                if (arg.value) {
                    if (const auto* id = std::get_if<frontend::IdentExpr>(&unwrapGrouping(arg.value.get())->node)) {
                        info.passedToCall.insert(id->name);
                    }
                    scanExprForMutations(*arg.value, info);
                }
            }
        },
        [&](const frontend::FunExpr& e) {
            info.hasCall = true;
            if (e.target) scanExprForMutations(*e.target, info);
        },
        [&](const frontend::MemberExpr& e) {
            if (e.member == "throw") {
                info.hasExit = true;
            }
            info.hasCall = true;
            scanExprForMutations(*e.object, info);
        },
        [&](const frontend::CascadeExpr& e) {
            info.hasCall = true;
            if (e.target) scanExprForMutations(*e.target, info);
            if (e.assignRhs) scanExprForMutations(*e.assignRhs, info);
            for (const auto& arg : e.args) {
                if (arg.value) scanExprForMutations(*arg.value, info);
            }
        },
        [&](const frontend::NewExpr& e) {
            info.hasCall = true;
            if (e.arraySize) scanExprForMutations(*e.arraySize, info);
            for (const auto& fi : e.fieldInits) {
                if (fi.value) scanExprForMutations(*fi.value, info);
            }
        },
        [&](const frontend::TernaryExpr& e) {
            scanExprForMutations(*e.condition, info);
            scanExprForMutations(*e.thenExpr, info);
            scanExprForMutations(*e.elseExpr, info);
        },
        [&](const frontend::IndexExpr& e) {
            scanExprForMutations(*e.object, info);
            scanExprForMutations(*e.index, info);
        },
        [&](const frontend::CastExpr& e) {
            if (e.expr) scanExprForMutations(*e.expr, info);
        },
        [&](const frontend::LambdaExpr&) {
            info.hasCall = true;
            info.hasLambda = true;
        },
        [&](const auto&) {}
    }, expr.node);
}

std::optional<bool> evalConstBoolExpr(const frontend::Expr& expr) noexcept {
    if (const auto* grp = std::get_if<frontend::GroupingExpr>(&expr.node)) {
        return evalConstBoolExpr(*grp->inner);
    }
    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&expr.node)) {
        if (lit->kind == frontend::TokenKind::KwTrue)  return true;
        if (lit->kind == frontend::TokenKind::KwFalse) return false;
        return std::nullopt;
    }
    if (const auto* un = std::get_if<frontend::UnaryExpr>(&expr.node)) {
        if (un->op == frontend::TokenKind::Bang) {
            if (auto b = evalConstBoolExpr(*un->operand)) return !(*b);
        }
        return std::nullopt;
    }
    if (const auto* bin = std::get_if<frontend::BinaryExpr>(&expr.node)) {
        if (bin->op == frontend::TokenKind::AndAnd) {
            auto l = evalConstBoolExpr(*bin->left);
            auto r = evalConstBoolExpr(*bin->right);
            if (l == false || r == false) return false;
            if (l == true && r == true) return true;
            return std::nullopt;
        }
        if (bin->op == frontend::TokenKind::OrOr) {
            auto l = evalConstBoolExpr(*bin->left);
            auto r = evalConstBoolExpr(*bin->right);
            if (l == true || r == true) return true;
            if (l == false && r == false) return false;
            return std::nullopt;
        }
        if (bin->op == frontend::TokenKind::EqEq || bin->op == frontend::TokenKind::BangEq) {
            if (isSamePureIdent(*bin->left, *bin->right)) {
                return (bin->op == frontend::TokenKind::EqEq);
            }
            if (auto l = evalConstBoolExpr(*bin->left), r = evalConstBoolExpr(*bin->right); l && r) {
                return (bin->op == frontend::TokenKind::EqEq) ? (*l == *r) : (*l != *r);
            }
            if (auto l = evalConstIntExpr(*bin->left), r = evalConstIntExpr(*bin->right); l && r) {
                return (bin->op == frontend::TokenKind::EqEq) ? (*l == *r) : (*l != *r);
            }
        }
        if (bin->op == frontend::TokenKind::Less || bin->op == frontend::TokenKind::LessEq ||
            bin->op == frontend::TokenKind::Greater || bin->op == frontend::TokenKind::GreaterEq) {
            if (auto l = evalConstIntExpr(*bin->left), r = evalConstIntExpr(*bin->right); l && r) {
                switch (bin->op) {
                    case frontend::TokenKind::Less:      return *l < *r;
                    case frontend::TokenKind::LessEq:    return *l <= *r;
                    case frontend::TokenKind::Greater:   return *l > *r;
                    case frontend::TokenKind::GreaterEq: return *l >= *r;
                    default: break;
                }
            }
        }
    }
    return std::nullopt;
}

bool stmtAbortsFlow(const frontend::Stmt& stmt) noexcept {
    if (std::holds_alternative<frontend::ReturnStmt>(stmt.node) ||
        std::holds_alternative<frontend::LoopControlStmt>(stmt.node)) {
        return true;
    }
    if (const auto* es = std::get_if<frontend::ExprStmt>(&stmt.node)) {
        if (const auto* mem = std::get_if<frontend::MemberExpr>(&unwrapGrouping(es->expr.get())->node)) {
            if (mem->member == "throw") return true;
        }
        return false;
    }
    if (const auto* blk = std::get_if<frontend::BlockStmt>(&stmt.node)) {
        for (const auto& s : blk->statements) {
            if (stmtAbortsFlow(*s)) return true;
        }
        return false;
    }
    if (const auto* ifs = std::get_if<frontend::IfStmt>(&stmt.node)) {
        bool hasTrueBranch = false;
        for (const auto& br : ifs->branches) {
            const auto cb = evalConstBoolExpr(*br.condition);
            if (cb == false) continue;
            if (!stmtAbortsFlow(*br.body)) return false;
            if (cb == true) { hasTrueBranch = true; break; }
        }
        if (hasTrueBranch) return true;
        return ifs->elseBranch && stmtAbortsFlow(*ifs->elseBranch);
    }
    return false;
}

void scanStmtForLoopExit(const frontend::Stmt& stmt,
                         LoopScanInfo& info,
                         uint32_t targetLoopAbsDepth,
                         uint32_t relDepth) {
    std::visit(Overloaded{
        [&](const frontend::ReturnStmt&) { info.hasExit = true; },
        [&](const frontend::LoopControlStmt& s) {
            if (s.kind == frontend::TokenKind::KwBreak) {
                if (s.loopIndex) {
                    uint32_t idx = 0;
                    const std::string_view sv = *s.loopIndex;
                    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), idx);
                    if (ec == std::errc{} && ptr == sv.data() + sv.size() && idx <= targetLoopAbsDepth) {
                        info.hasExit = true;
                    }
                } else if (relDepth == 0) {
                    info.hasExit = true;
                }
            } else if (s.kind == frontend::TokenKind::KwProceed && s.loopIndex) {
                uint32_t idx = 0;
                const std::string_view sv = *s.loopIndex;
                auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), idx);
                if (ec == std::errc{} && ptr == sv.data() + sv.size() && idx < targetLoopAbsDepth) {
                    info.hasExit = true;
                }
            }
        },
        [&](const frontend::ExprStmt& s) { scanExprForMutations(*s.expr, info); },
        [&](const frontend::VarDeclStmt& s) {
            if (s.initializer) scanExprForMutations(*s.initializer, info);
        },
        [&](const frontend::BlockStmt& b) {
            for (const auto& st : b.statements) {
                scanStmtForLoopExit(*st, info, targetLoopAbsDepth, relDepth);
                if (stmtAbortsFlow(*st)) break;
            }
        },
        [&](const frontend::ArenaStmt& s) {
            if (s.body) scanStmtForLoopExit(*s.body, info, targetLoopAbsDepth, relDepth);
        },
        [&](const frontend::ProvideStmt& s) {
            if (s.body) scanStmtForLoopExit(*s.body, info, targetLoopAbsDepth, relDepth);
        },
        [&](const frontend::DeferStmt& s) {
            if (s.body) scanStmtForLoopExit(*s.body, info, targetLoopAbsDepth, relDepth);
        },
        [&](const frontend::IfStmt& s) {
            bool reachableElse = true;
            for (const auto& br : s.branches) {
                scanExprForMutations(*br.condition, info);
                const auto cb = evalConstBoolExpr(*br.condition);
                if (cb == false) continue;
                scanStmtForLoopExit(*br.body, info, targetLoopAbsDepth, relDepth);
                if (cb == true) {
                    reachableElse = false;
                    break;
                }
            }
            if (reachableElse && s.elseBranch) scanStmtForLoopExit(*s.elseBranch, info, targetLoopAbsDepth, relDepth);
            if (s.afterBranch) scanStmtForLoopExit(*s.afterBranch, info, targetLoopAbsDepth, relDepth);
        },
        [&](const frontend::WhileStmt& s) {
            scanExprForMutations(*s.condition, info);
            if (evalConstBoolExpr(*s.condition) != false) {
                scanStmtForLoopExit(*s.body, info, targetLoopAbsDepth, relDepth + 1);
            }
            if (s.elseBranch)  scanStmtForLoopExit(*s.elseBranch, info, targetLoopAbsDepth, relDepth);
            if (s.afterBranch) scanStmtForLoopExit(*s.afterBranch, info, targetLoopAbsDepth, relDepth);
        },
        [&](const frontend::DoWhileStmt& s) {
            scanStmtForLoopExit(*s.body, info, targetLoopAbsDepth, relDepth + 1);
            scanExprForMutations(*s.condition, info);
            if (s.afterBranch) scanStmtForLoopExit(*s.afterBranch, info, targetLoopAbsDepth, relDepth);
        },
        [&](const frontend::ForCStmt& s) {
            if (s.init) scanStmtForLoopExit(*s.init, info, targetLoopAbsDepth, relDepth);
            if (s.condition) scanExprForMutations(*s.condition, info);
            if (!s.condition || evalConstBoolExpr(*s.condition) != false) {
                if (s.step) scanExprForMutations(*s.step, info);
                scanStmtForLoopExit(*s.body, info, targetLoopAbsDepth, relDepth + 1);
            }
            if (s.elseBranch)  scanStmtForLoopExit(*s.elseBranch, info, targetLoopAbsDepth, relDepth);
            if (s.afterBranch) scanStmtForLoopExit(*s.afterBranch, info, targetLoopAbsDepth, relDepth);
        },
        [&](const frontend::ForInStmt& s) {
            scanStmtForLoopExit(*s.body, info, targetLoopAbsDepth, relDepth + 1);
            if (s.elseBranch)  scanStmtForLoopExit(*s.elseBranch, info, targetLoopAbsDepth, relDepth);
            if (s.afterBranch) scanStmtForLoopExit(*s.afterBranch, info, targetLoopAbsDepth, relDepth);
        },
        [&](const frontend::WhenStmt& s) {
            scanExprForMutations(*s.subject, info);
            for (const auto& br : s.branches) {
                if (br.guard) scanExprForMutations(*br.guard, info);
                if (br.exprBody) scanExprForMutations(*br.exprBody, info);
                if (br.body) scanStmtForLoopExit(*br.body, info, targetLoopAbsDepth, relDepth);
            }
        },
        [&](const frontend::TryStmt& s) {
            scanStmtForLoopExit(*s.body, info, targetLoopAbsDepth, relDepth);
            for (const auto& cb : s.catches) {
                if (cb.condition) scanExprForMutations(*cb.condition, info);
                if (cb.body) scanStmtForLoopExit(*cb.body, info, targetLoopAbsDepth, relDepth);
            }
            if (s.elseBranch)  scanStmtForLoopExit(*s.elseBranch, info, targetLoopAbsDepth, relDepth);
            if (s.afterBranch) scanStmtForLoopExit(*s.afterBranch, info, targetLoopAbsDepth, relDepth);
        },
        [&](const auto&) {}
    }, stmt.node);
}

}

std::string TypeChecker::joinPath(const std::vector<std::string_view>& parts) {
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out.push_back('.');
        out.append(parts[i]);
    }
    return out;
}

void TypeChecker::buildImportScopes(const std::vector<const frontend::Program*>& programs) {
    importScopes_.clear();
    auto fileStemOf = [](const std::string& path) -> std::string_view {
        if (path.empty()) return {};
        const size_t slash = path.find_last_of("/\\");
        std::string_view base = (slash == std::string::npos) ? std::string_view(path) : std::string_view(path).substr(slash + 1);
        const size_t dot = base.rfind('.');
        return (dot == std::string_view::npos) ? base : base.substr(0, dot);
    };
    for (const frontend::Program* prog : programs) {
        if (!prog) continue;
        ProgramImportScope scope;
        scope.namespaceName = joinPath(prog->namespacePath);

        for (const auto& imp : prog->imports) {
            if (imp.isForeign) {
                auto resolveForeignPath = [&](const std::string& raw) -> std::string {
                    if (raw.empty()) return raw;
                    std::error_code ec;
                    std::filesystem::path p(raw);
                    if (p.is_absolute() || std::filesystem::exists(p, ec)) return raw;
                    if (!prog->sourcePath.empty()) {
                        std::filesystem::path cur = std::filesystem::path(prog->sourcePath).parent_path();
                        for (int up = 0; up < 8 && !cur.empty(); ++up) {
                            const auto cand = cur / p;
                            if (std::filesystem::exists(cand, ec)) {
                                return std::filesystem::weakly_canonical(cand, ec).string();
                            }
                            if (!cur.has_parent_path() || cur.parent_path() == cur) break;
                            cur = cur.parent_path();
                        }
                    }
                    return raw;
                };
                const std::string resolvedHeader = resolveForeignPath(imp.foreignHeader);
                const std::string resolvedLib = resolveForeignPath(imp.foreignLib);
                std::string hdrSrc;
                std::ifstream ifs(resolvedHeader);
                if (ifs) {
                    std::ostringstream ss;
                    ss << ifs.rdbuf();
                    hdrSrc = ss.str();
                } else {
                    reportError("Cannot open foreign header '" + imp.foreignHeader + "'", core::Span{});
                    continue;
                }
                auto resolveCMapType = [&](const std::string& tn) -> TypeID {
                    if (tn.rfind("RawPointer<", 0) == 0 && tn.back() == '>') {
                        std::string innerStr = tn.substr(11, tn.size() - 12);
                        TypeID inner = kUbyteType;
                        if (innerStr.rfind("RawPointer<", 0) == 0) {
                            inner = ctx_.types.getOrCreateRawPointer(kUbyteType);
                        } else if (auto it = ctx_.types.lookupByName(innerStr)) {
                            inner = *it;
                        }
                        return ctx_.types.getOrCreateRawPointer(inner);
                    }
                    if (auto it = ctx_.types.lookupByName(tn)) return *it;
                    return kErrorType;
                };
                for (const auto& proto : frontend::CHeaderParser::parse(hdrSrc)) {
                    ExternFuncSig ext;
                    ext.name = proto.name;
                    ext.libPath = resolvedLib;
                    ext.returnType = resolveCMapType(proto.retType);
                    for (const auto& pt : proto.paramTypes) {
                        ext.paramTypes.push_back(resolveCMapType(pt));
                    }
                    ctx_.externFuncs[proto.name] = std::move(ext);
                }
                continue;
            }
            if (imp.isRecursiveWildcard) {
                if (imp.path.empty()) {
                    scope.globalWildcard = true;
                } else {
                    scope.recursiveWildcardNamespaces.push_back(joinPath(imp.path));
                }
                continue;
            }
            if (imp.isWildcard && !imp.path.empty()) {
                scope.wildcardNamespaces.push_back(joinPath(imp.path));
                continue;
            }
            if (imp.isWildcard) {
                scope.globalWildcard = true;
                continue;
            }
            if (imp.path.empty()) continue;

            std::string pkgOnly;
            for (size_t i = 0; i + 1 < imp.path.size(); ++i) {
                if (i > 0) pkgOnly.push_back('.');
                pkgOnly.append(imp.path[i]);
            }
            const std::string_view fileStem = imp.path.back();

            if (imp.symbol) {
                const std::string fqnFull = joinPath(imp.path) + "." + std::string(*imp.symbol);
                const std::string fqnInPkg = pkgOnly.empty()
                    ? std::string(*imp.symbol)
                    : (pkgOnly + "." + std::string(*imp.symbol));

                std::string matchedFqn;
                for (const auto& [cfqn, csym] : ctx_.classes) {
                    if (!csym.decl || csym.decl->name != *imp.symbol || !csym.program) continue;
                    if (csym.program->sourcePath.empty()) continue;
                    if (fileStemOf(csym.program->sourcePath) != fileStem) continue;
                    if (csym.namespaceName == pkgOnly || csym.namespaceName == joinPath(imp.path) ||
                        (pkgOnly.empty() && csym.namespaceName.empty())) {
                        matchedFqn = cfqn;
                        break;
                    }
                }
                if (!matchedFqn.empty()) {
                    scope.explicitTypes[std::string(*imp.symbol)] = matchedFqn;
                } else if (ctx_.classes.contains(fqnFull)) {
                    scope.explicitTypes[std::string(*imp.symbol)] = fqnFull;
                } else if (ctx_.classes.contains(fqnInPkg)) {
                    scope.explicitTypes[std::string(*imp.symbol)] = fqnInPkg;
                } else {
                    reportError("Cannot resolve imported symbol '" + std::string(*imp.symbol) + "'", core::Span{});
                }
            } else {
                const std::string fqn = joinPath(imp.path);
                if (ctx_.classes.contains(fqn)) {
                    scope.explicitTypes[std::string(imp.path.back())] = fqn;
                } else {
                    bool matchedFile = false;
                    for (const frontend::Program* candProg : programs) {
                        if (!candProg || candProg->sourcePath.empty()) continue;
                        if (fileStemOf(candProg->sourcePath) != fileStem) continue;
                        const std::string candNs = joinPath(candProg->namespacePath);
                        if (candNs == pkgOnly || candNs == fqn || (pkgOnly.empty() && candNs.empty())) {
                            matchedFile = true;
                            for (const auto& [cfqn, csym] : ctx_.classes) {
                                if (csym.program == candProg && csym.decl) {
                                    scope.explicitTypes[std::string(csym.decl->name)] = cfqn;
                                }
                            }
                        }
                    }
                    if (!matchedFile) {
                        scope.wildcardNamespaces.push_back(fqn);
                        if (!pkgOnly.empty()) {
                            scope.wildcardNamespaces.push_back(std::move(pkgOnly));
                        }
                    }
                }
            }
        }
        importScopes_.emplace(prog, std::move(scope));
    }
}

TypeID TypeChecker::resolveNamedType(std::string_view name, core::Span span) {
    if ((name == "Platform" || name == "TargetOS" || name == "TargetArch") &&
        currentProgram_ && !joinPath(currentProgram_->namespacePath).starts_with("kinet.")) {
        ctx_.userUsesPlatform = true;
    }
    if (auto builtin = ctx_.types.lookupByName(name)) {
        const TypeInfo& info = ctx_.types.get(*builtin);
        if (info.kind == TypeKind::Primitive || *builtin == kStringType) {
            return *builtin;
        }
    }

    auto findInScope = [&](const ProgramImportScope& sc) -> std::optional<TypeID> {
        if (auto eit = sc.explicitTypes.find(name); eit != sc.explicitTypes.end()) {
            return ctx_.types.lookupByFqn(eit->second);
        }

        const std::string localFqn = sc.namespaceName.empty()
            ? std::string(name)
            : (sc.namespaceName + "." + std::string(name));
        if (auto tid = ctx_.types.lookupByFqn(localFqn)) {
            return tid;
        }

        std::vector<TypeID> matches;
        for (const auto& wns : sc.wildcardNamespaces) {
            const std::string cand = wns.empty() ? std::string(name) : (wns + "." + std::string(name));
            if (auto tid = ctx_.types.lookupByFqn(cand)) {
                if (std::find(matches.begin(), matches.end(), *tid) == matches.end()) {
                    matches.push_back(*tid);
                }
            }
        }
        for (const auto& rns : sc.recursiveWildcardNamespaces) {
            for (const auto& [fqn, sym] : ctx_.classes) {
                if (!sym.decl || sym.decl->name != name) continue;
                if (sym.namespaceName == rns || sym.namespaceName.starts_with(rns + ".")) {
                    if (std::find(matches.begin(), matches.end(), sym.typeId) == matches.end()) {
                        matches.push_back(sym.typeId);
                    }
                }
            }
        }
        if (sc.globalWildcard) {
            for (const auto& [fqn, sym] : ctx_.classes) {
                if (sym.decl && sym.decl->name == name) {
                    if (std::find(matches.begin(), matches.end(), sym.typeId) == matches.end()) {
                        matches.push_back(sym.typeId);
                    }
                }
            }
        }
        if (matches.size() == 1) return matches.front();
        if (matches.size() > 1) {
            reportError("Ambiguous type '" + std::string(name) + "'; use explicit import with '#'", span);
            return kErrorType;
        }

        if (auto preludeTid = ctx_.types.lookupByFqn("kinet.core." + std::string(name))) {
            return preludeTid;
        }
        return std::nullopt;
    };

    if (currentClass_) {
        if (auto bit = currentClass_->genericTypeBindings.find(name); bit != currentClass_->genericTypeBindings.end()) {
            return bit->second;
        }
    }

    if (currentProgram_) {
        if (auto sit = importScopes_.find(currentProgram_); sit != importScopes_.end()) {
            if (auto resolved = findInScope(sit->second)) {
                return *resolved;
            }
        }
    }
    if (currentClass_ && !currentClass_->namespaceName.empty()) {
        if (auto tid = ctx_.types.lookupByFqn(currentClass_->namespaceName + "." + std::string(name))) {
            return *tid;
        }
    }

    if (auto preludeTid = ctx_.types.lookupByFqn("kinet.core." + std::string(name))) {
        return *preludeTid;
    }

    if (auto fallback = ctx_.types.lookupByFqn(name)) return *fallback;
    return kErrorType;
}

SemaContext TypeChecker::analyze(const frontend::Program& program) {
    return analyze(std::vector<const frontend::Program*>{&program});
}

static void extractPropsFromPrograms(const std::vector<const frontend::Program*>& programs,
                                     core::ProjectProps& props) {
    auto unquote = [](std::string_view sv) -> std::string {
        if (sv.size() >= 2 && sv.front() == '"' && sv.back() == '"') {
            return std::string(sv.substr(1, sv.size() - 2));
        }
        return std::string(sv);
    };
    auto appendStrOrArr = [&](const frontend::Expr& expr, std::vector<std::string>& out) {
        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&expr.node);
            lit && lit->kind == frontend::TokenKind::StringLiteral) {
            out.push_back(unquote(lit->value));
        } else if (const auto* arr = std::get_if<frontend::ArrayLiteralExpr>(&expr.node)) {
            for (const auto& el : arr->elements) {
                if (const auto* elLit = std::get_if<frontend::LiteralExpr>(&el->node);
                    elLit && elLit->kind == frontend::TokenKind::StringLiteral) {
                    out.push_back(unquote(elLit->value));
                }
            }
        }
    };
    auto parseScopeExpr = [&](const frontend::Expr& e, core::DependencyScope& outScope) {
        std::string w;
        if (const auto* id = std::get_if<frontend::IdentExpr>(&e.node)) w = std::string(id->name);
        else if (const auto* mem = std::get_if<frontend::MemberExpr>(&e.node)) w = std::string(mem->member);
        else if (const auto* lit = std::get_if<frontend::LiteralExpr>(&e.node);
                 lit && lit->kind == frontend::TokenKind::StringLiteral) w = unquote(lit->value);
        for (char& c : w) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (w == "SHADE") outScope = core::DependencyScope::Shade;
        else if (w == "COMPILE_ONLY" || w == "COMPILEONLY") outScope = core::DependencyScope::CompileOnly;
        else if (w == "RUNTIME_ONLY" || w == "RUNTIMEONLY") outScope = core::DependencyScope::RuntimeOnly;
        else if (w == "TEST") outScope = core::DependencyScope::Test;
        else if (w == "PLUGIN") outScope = core::DependencyScope::Plugin;
        else if (w == "COMPILE") outScope = core::DependencyScope::Compile;
    };
    auto parseDepItem = [&](const frontend::Expr& item, core::DependencyScope defaultScope, core::DependencyEntry& out) -> bool {
        out = core::DependencyEntry{};
        out.scope = defaultScope;
        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&item.node);
            lit && lit->kind == frontend::TokenKind::StringLiteral) {
            out.path = unquote(lit->value);
            return !out.path.empty();
        }
        const frontend::NewExpr* ne = std::get_if<frontend::NewExpr>(&item.node);
        const std::vector<frontend::CallArg>* callArgs = nullptr;
        if (!ne) {
            if (const auto* call = std::get_if<frontend::CallExpr>(&item.node); call && call->callee) {
                ne = std::get_if<frontend::NewExpr>(&call->callee->node);
                callArgs = &call->args;
            }
        }
        if (ne && (ne->type.name == "Dependency" || ne->type.name == "Plugin")) {
            std::string urlVal;
            std::string refVal;
            std::string subpathVal;
            bool enabledVal = true;
            if (ne->type.name == "Plugin") out.scope = core::DependencyScope::Plugin;
            for (const auto& fi : ne->fieldInits) {
                if (!fi.name || !fi.value) continue;
                if (*fi.name == "path") {
                    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&fi.value->node);
                        lit && lit->kind == frontend::TokenKind::StringLiteral) {
                        out.path = unquote(lit->value);
                    }
                } else if (*fi.name == "url") {
                    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&fi.value->node);
                        lit && lit->kind == frontend::TokenKind::StringLiteral) {
                        urlVal = unquote(lit->value);
                    }
                } else if (*fi.name == "ref") {
                    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&fi.value->node);
                        lit && lit->kind == frontend::TokenKind::StringLiteral) {
                        refVal = unquote(lit->value);
                    }
                } else if (*fi.name == "subpath") {
                    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&fi.value->node);
                        lit && lit->kind == frontend::TokenKind::StringLiteral) {
                        subpathVal = unquote(lit->value);
                    }
                } else if (*fi.name == "scope") {
                    parseScopeExpr(*fi.value, out.scope);
                } else if (*fi.name == "transitive") {
                    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&fi.value->node)) {
                        out.transitive = (lit->kind == frontend::TokenKind::KwTrue);
                    }
                } else if (*fi.name == "optional") {
                    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&fi.value->node)) {
                        out.optional = (lit->kind == frontend::TokenKind::KwTrue);
                    }
                } else if (*fi.name == "enabled") {
                    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&fi.value->node)) {
                        enabledVal = (lit->kind == frontend::TokenKind::KwTrue);
                    }
                } else if (*fi.name == "version") {
                    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&fi.value->node);
                        lit && lit->kind == frontend::TokenKind::StringLiteral) {
                        out.version = unquote(lit->value);
                    }
                }
            }
            if (!enabledVal) return false;
            if (callArgs) {
                for (size_t ai = 0; ai < callArgs->size(); ++ai) {
                    const auto& ca = (*callArgs)[ai];
                    if (!ca.value) continue;
                    const std::string_view fname = ca.name ? *ca.name
                        : (ai == 0 ? std::string_view("path")
                          : ai == 1 ? std::string_view("scope")
                          : ai == 2 ? std::string_view("transitive")
                          : ai == 3 ? std::string_view("optional")
                          : std::string_view("version"));
                    if (fname == "path") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&ca.value->node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            out.path = unquote(lit->value);
                        }
                    } else if (fname == "url") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&ca.value->node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            urlVal = unquote(lit->value);
                        }
                    } else if (fname == "ref") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&ca.value->node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            refVal = unquote(lit->value);
                        }
                    } else if (fname == "scope") {
                        parseScopeExpr(*ca.value, out.scope);
                    } else if (fname == "transitive") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&ca.value->node)) {
                            out.transitive = (lit->kind == frontend::TokenKind::KwTrue);
                        }
                    } else if (fname == "optional") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&ca.value->node)) {
                            out.optional = (lit->kind == frontend::TokenKind::KwTrue);
                        }
                    } else if (fname == "version") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&ca.value->node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            out.version = unquote(lit->value);
                        }
                    }
                }
            }
            if (out.path.empty() && !urlVal.empty()) {
                out.path = urlVal;
                if (!refVal.empty()) out.path += "@" + refVal;
                else if (!out.version.empty()) out.path += "@" + out.version;
                if (!subpathVal.empty()) out.path += "::" + subpathVal;
            } else if (!out.path.empty() && !out.version.empty() &&
                       out.path.find('@') == std::string::npos &&
                       !out.path.starts_with(".") && !out.path.starts_with("/")) {
                out.path += "@" + out.version;
            }
            return !out.path.empty();
        }
        return false;
    };
    auto appendDeps = [&](const frontend::Expr& expr, core::DependencyScope defaultScope) {
        auto pushEntry = [&](const core::DependencyEntry& e) {
            props.dependencyEntries.push_back(e);
            if (e.scope == core::DependencyScope::Shade) props.shade.push_back(e.path);
            else if (e.scope == core::DependencyScope::CompileOnly) props.compileOnly.push_back(e.path);
            else if (e.scope == core::DependencyScope::RuntimeOnly) props.runtimeOnly.push_back(e.path);
            else if (e.scope == core::DependencyScope::Test) props.testDepends.push_back(e.path);
            else if (e.scope == core::DependencyScope::Plugin) props.plugins.push_back(e.path);
            else props.depends.push_back(e.path);
        };
        core::DependencyEntry single;
        if (const auto* arr = std::get_if<frontend::ArrayLiteralExpr>(&expr.node)) {
            for (const auto& el : arr->elements) {
                if (el && parseDepItem(*el, defaultScope, single)) pushEntry(single);
            }
        } else if (parseDepItem(expr, defaultScope, single)) {
            pushEntry(single);
        }
    };
    auto appendRepositories = [&](const frontend::Expr& expr) {
        auto extractRepo = [&](const frontend::Expr& item) {
            if (const auto* lit = std::get_if<frontend::LiteralExpr>(&item.node);
                lit && lit->kind == frontend::TokenKind::StringLiteral) {
                props.repositories.push_back(unquote(lit->value));
                return;
            }
            if (const auto* ne = std::get_if<frontend::NewExpr>(&item.node); ne && ne->type.name == "Repository") {
                for (const auto& fi : ne->fieldInits) {
                    if (fi.name && *fi.name == "url" && fi.value) {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&fi.value->node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            props.repositories.push_back(unquote(lit->value));
                        }
                    }
                }
            }
        };
        if (const auto* arr = std::get_if<frontend::ArrayLiteralExpr>(&expr.node)) {
            for (const auto& el : arr->elements) { if (el) extractRepo(*el); }
        } else {
            extractRepo(expr);
        }
    };
    auto appendNativeLibs = [&](const frontend::Expr& expr) {
        auto extractLib = [&](const frontend::Expr& item) {
            if (const auto* lit = std::get_if<frontend::LiteralExpr>(&item.node);
                lit && lit->kind == frontend::TokenKind::StringLiteral) {
                props.nativeLibs.push_back(unquote(lit->value));
                return;
            }
            if (const auto* ne = std::get_if<frontend::NewExpr>(&item.node); ne && ne->type.name == "NativeLib") {
                for (const auto& fi : ne->fieldInits) {
                    if (fi.name && *fi.name == "path" && fi.value) {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&fi.value->node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            props.nativeLibs.push_back(unquote(lit->value));
                        }
                    }
                }
            }
        };
        if (const auto* arr = std::get_if<frontend::ArrayLiteralExpr>(&expr.node)) {
            for (const auto& el : arr->elements) { if (el) extractLib(*el); }
        } else {
            extractLib(expr);
        }
    };

    for (const frontend::Program* prog : programs) {
        if (!prog) continue;
        for (const auto& decl : prog->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls || !cls->isProps) continue;
            for (const auto& m : cls->methods) {
                if (!m.isProp || !m.body) continue;
                const auto* blk = std::get_if<frontend::BlockStmt>(&m.body->node);
                if (!blk) continue;
                auto parseIntVal = [](const frontend::Expr& expr, int32_t& out) -> bool {
                    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&expr.node);
                        lit && lit->kind == frontend::TokenKind::IntLiteral) {
                        std::from_chars(lit->value.data(), lit->value.data() + lit->value.size(), out);
                        return true;
                    }
                    if (const auto* un = std::get_if<frontend::UnaryExpr>(&expr.node);
                        un && un->op == frontend::TokenKind::Minus) {
                        if (const auto* lit2 = std::get_if<frontend::LiteralExpr>(&un->operand->node);
                            lit2 && lit2->kind == frontend::TokenKind::IntLiteral) {
                            std::from_chars(lit2->value.data(), lit2->value.data() + lit2->value.size(), out);
                            out = -out;
                            return true;
                        }
                    }
                    return false;
                };
                auto extractWord = [&](const frontend::Expr& expr) -> std::string {
                    if (const auto* id = std::get_if<frontend::IdentExpr>(&expr.node)) return std::string(id->name);
                    if (const auto* mem = std::get_if<frontend::MemberExpr>(&expr.node)) return std::string(mem->member);
                    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&expr.node);
                        lit && lit->kind == frontend::TokenKind::StringLiteral) return unquote(lit->value);
                    return {};
                };
                auto applyAssign = [&](const frontend::Expr& rhs) {
                    if (m.name == "checkInfiniteLoops") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&rhs.node)) {
                            props.checkInfiniteLoops = (lit->kind == frontend::TokenKind::KwTrue);
                        }
                    } else if (m.name == "strictWarnings" || m.name == "warningsAsErrors") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&rhs.node)) {
                            props.strictWarnings = (lit->kind == frontend::TokenKind::KwTrue);
                        }
                    } else if (m.name == "strictUnknownMarks") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&rhs.node)) {
                            props.strictUnknownMarks = (lit->kind == frontend::TokenKind::KwTrue);
                        }
                    } else if (m.name == "noGcLint") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&rhs.node)) {
                            props.noGcLint = (lit->kind == frontend::TokenKind::KwTrue);
                        }
                    } else if (m.name == "name") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&rhs.node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            props.name = unquote(lit->value);
                        }
                    } else if (m.name == "version") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&rhs.node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            props.version = unquote(lit->value);
                        }
                    } else if (m.name == "kinetVersion") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&rhs.node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            props.kinetVersion = unquote(lit->value);
                        }
                    } else if (m.name == "kind") {
                        std::string kName = extractWord(rhs);
                        for (char& c : kName) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        if (kName == "library" || kName == "lib") props.kind = core::ProjectKind::Library;
                        else if (kName == "plugin") props.kind = core::ProjectKind::Plugin;
                        else if (kName == "app" || kName == "application") props.kind = core::ProjectKind::App;
                    } else if (m.name == "entry") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&rhs.node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            props.entry = unquote(lit->value);
                        }
                    } else if (m.name == "output") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&rhs.node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            props.output = unquote(lit->value);
                        }
                    } else if (m.name == "depends") {
                        appendDeps(rhs, core::DependencyScope::Compile);
                    } else if (m.name == "shade") {
                        appendDeps(rhs, core::DependencyScope::Shade);
                    } else if (m.name == "compileOnly") {
                        appendDeps(rhs, core::DependencyScope::CompileOnly);
                    } else if (m.name == "runtimeOnly") {
                        appendDeps(rhs, core::DependencyScope::RuntimeOnly);
                    } else if (m.name == "testDepends") {
                        appendDeps(rhs, core::DependencyScope::Test);
                    } else if (m.name == "plugins") {
                        appendDeps(rhs, core::DependencyScope::Plugin);
                    } else if (m.name == "repositories") {
                        appendRepositories(rhs);
                    } else if (m.name == "resources") {
                        appendStrOrArr(rhs, props.resources);
                    } else if (m.name == "nativeLibs") {
                        appendNativeLibs(rhs);
                    } else if (m.name == "target") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&rhs.node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            props.target = unquote(lit->value);
                        } else {
                            props.target = extractWord(rhs);
                        }
                    } else if (m.name == "targets") {
                        appendStrOrArr(rhs, props.targets);
                    } else if (m.name == "sysroot") {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&rhs.node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            props.sysroot = unquote(lit->value);
                        }
                    } else if (m.name == "targetMode") {
                        const std::string modeName = extractWord(rhs);
                        if (modeName == "JIT" || modeName == "jit") props.targetMode = core::TargetMode::JIT;
                        else if (modeName == "AOT" || modeName == "aot") props.targetMode = core::TargetMode::AOT;
                        else if (modeName == "VM" || modeName == "vm") props.targetMode = core::TargetMode::VM;
                    } else if (m.name == "maxStructuresPerFile") {
                        int32_t val = -1;
                        if (parseIntVal(rhs, val)) props.maxStructuresPerFile = val;
                    } else if (m.name == "optLevel") {
                        int32_t val = 2;
                        if (parseIntVal(rhs, val)) props.optLevel = std::clamp(val, 0, 3);
                    } else if (m.name == "gcThreshold") {
                        int32_t val = 64;
                        if (parseIntVal(rhs, val)) props.gcThreshold = std::max(16, val);
                    }
                };
                for (const auto& st : blk->statements) {
                    if (const auto* vd = std::get_if<frontend::VarDeclStmt>(&st->node); vd && vd->initializer) {
                        applyAssign(*vd->initializer);
                        continue;
                    }
                    if (const auto* ret = std::get_if<frontend::ReturnStmt>(&st->node);
                        ret && !ret->values.empty() && ret->values.front()) {
                        applyAssign(*ret->values.front());
                        continue;
                    }
                    const auto* es = std::get_if<frontend::ExprStmt>(&st->node);
                    if (!es) continue;
                    if (const auto* call = std::get_if<frontend::CallExpr>(&es->expr->node);
                        call && (m.name == "depends" || m.name == "shade" || m.name == "compileOnly" ||
                                 m.name == "runtimeOnly" || m.name == "testDepends" ||
                                 m.name == "plugins" || m.name == "repositories" ||
                                 m.name == "resources" || m.name == "nativeLibs" || m.name == "targets")) {
                        for (const auto& a : call->args) {
                            if (!a.value) continue;
                            if (m.name == "depends") appendDeps(*a.value, core::DependencyScope::Compile);
                            else if (m.name == "shade") appendDeps(*a.value, core::DependencyScope::Shade);
                            else if (m.name == "compileOnly") appendDeps(*a.value, core::DependencyScope::CompileOnly);
                            else if (m.name == "runtimeOnly") appendDeps(*a.value, core::DependencyScope::RuntimeOnly);
                            else if (m.name == "testDepends") appendDeps(*a.value, core::DependencyScope::Test);
                            else if (m.name == "plugins") appendDeps(*a.value, core::DependencyScope::Plugin);
                            else if (m.name == "nativeLibs") appendNativeLibs(*a.value);
                            else if (m.name == "repositories") appendRepositories(*a.value);
                            else if (m.name == "resources") appendStrOrArr(*a.value, props.resources);
                            else if (m.name == "targets") appendStrOrArr(*a.value, props.targets);
                        }
                        continue;
                    }
                    if (const auto* bin = std::get_if<frontend::BinaryExpr>(&es->expr->node);
                        bin && bin->op == frontend::TokenKind::Assign) {
                        applyAssign(*bin->right);
                    }
                }
            }
        }
    }
}

core::ProjectProps TypeChecker::parseProps(const std::vector<const frontend::Program*>& programs) {
    core::ProjectProps props;
    extractPropsFromPrograms(programs, props);
    return props;
}

void TypeChecker::extractProjectProps(const std::vector<const frontend::Program*>& programs) {
    extractPropsFromPrograms(programs, ctx_.props);
    checkInfiniteLoops_ = ctx_.props.checkInfiniteLoops;
    if (!targetExplicitlySet_ && !ctx_.props.target.empty()) {
        if (auto parsedTarget = core::TargetSpec::parse(ctx_.props.target)) {
            targetSpec_ = *parsedTarget;
        }
    }
    marks_.setStrictUnknownMarks(ctx_.props.strictUnknownMarks);
    ctx_.applyDynamicMark = [this](const frontend::Mark& m,
                                   MarkTarget target,
                                   ClassSymbol* cls,
                                   FieldSig* field,
                                   MethodSig* method,
                                   ParamSig* param) {
        if (ctx_.dynamicMarkDepth >= 16) return;
        ++ctx_.dynamicMarkDepth;
        applyMarkRange(&m, 1, target, cls, field, method, param);
        --ctx_.dynamicMarkDepth;
    };

    auto isValidAccess = [](std::string_view acc) noexcept {
        return acc.empty() || acc == "public" || acc == "private" || acc == "protected" ||
               acc == "package-protected" || acc == "project-protected" || acc == "api-protected";
    };

    for (const frontend::Program* prog : programs) {
        if (!prog) continue;
        const std::string ns = joinPath(prog->namespacePath);
        if (ns == "kinet" || ns.starts_with("kinet.")) continue;
        int32_t count = 0;
        bool hasPropsInFile = false;
        core::Span firstDeclSpan{};
        for (const auto& decl : prog->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls) continue;
            if (cls->isProps) {
                hasPropsInFile = true;
                continue;
            }
            if (count == 0) firstDeclSpan = decl->span;
            ++count;
            if (!isValidAccess(cls->accessModifier)) {
                reportError("Unknown access modifier '" + std::string(cls->accessModifier) + "'", decl->span);
            }
            for (const auto& f : cls->fields) {
                if (!isValidAccess(f.accessModifier)) {
                    reportError("Unknown access modifier '" + std::string(f.accessModifier) + "'", decl->span);
                }
            }
            for (const auto& m : cls->methods) {
                if (!isValidAccess(m.accessModifier)) {
                    reportError("Unknown access modifier '" + std::string(m.accessModifier) + "'", decl->span);
                }
            }
        }
        if (hasPropsInFile && count > 0) {
            reportError("Files containing 'props' cannot declare other classes, frames, contracts, or types", firstDeclSpan);
        }
        if (ctx_.props.maxStructuresPerFile >= 0 && count > ctx_.props.maxStructuresPerFile) {
            reportError("File declares " + std::to_string(count) +
                        " structures, exceeding props.maxStructuresPerFile limit (" +
                        std::to_string(ctx_.props.maxStructuresPerFile) + ")", firstDeclSpan);
        }
    }
}

SemaContext TypeChecker::analyze(const std::vector<const frontend::Program*>& programs) {
    ctx_ = SemaContext{};
    extractProjectProps(programs);
    collectDeclarations(programs);

    auto isStdlibNs = [](std::string_view ns) noexcept {
        return ns == "kinet" || ns.starts_with("kinet.");
    };
    bool hasUserProgram = false;
    std::unordered_set<std::string> activeStdlibNs{"kinet.core", "kinet.io"};
    bool activeAllStdlib = false;
    for (const frontend::Program* p : programs) {
        if (!p) continue;
        const std::string ns = joinPath(p->namespacePath);
        if (!isStdlibNs(ns)) {
            hasUserProgram = true;
        }
    }
    if (hasUserProgram) {
        std::vector<std::string> work{"kinet.core", "kinet.io"};
        auto addNsFromImport = [&](const frontend::ImportDecl& imp) {
            if (imp.isForeign) return;
            if ((imp.isWildcard || imp.isRecursiveWildcard) && imp.path.empty()) {
                activeAllStdlib = true;
                return;
            }
            if (imp.path.empty()) return;
            const std::string pathStr = joinPath(imp.path);
            if (!isStdlibNs(pathStr)) return;
            if (imp.isRecursiveWildcard) {
                for (const frontend::Program* p : programs) {
                    if (!p) continue;
                    const std::string pns = joinPath(p->namespacePath);
                    if ((pns == pathStr || pns.starts_with(pathStr + ".")) &&
                        activeStdlibNs.insert(pns).second) {
                        work.push_back(pns);
                    }
                }
                return;
            }
            if (imp.isWildcard) {
                if (activeStdlibNs.insert(pathStr).second) work.push_back(pathStr);
                return;
            }
            if (imp.symbol) {
                if (activeStdlibNs.insert(pathStr).second) work.push_back(pathStr);
            } else if (imp.path.size() >= 2) {
                std::vector<std::string_view> parent(imp.path.begin(), imp.path.end() - 1);
                const std::string parentNs = joinPath(parent);
                if (activeStdlibNs.insert(parentNs).second) work.push_back(parentNs);
                if (activeStdlibNs.insert(pathStr).second) work.push_back(pathStr);
            }
        };
        for (const frontend::Program* p : programs) {
            if (!p) continue;
            const std::string ns = joinPath(p->namespacePath);
            if (!isStdlibNs(ns)) {
                for (const auto& imp : p->imports) addNsFromImport(imp);
            }
        }
        size_t wi = 0;
        while (wi < work.size() && !activeAllStdlib) {
            const std::string curNs = work[wi++];
            for (const frontend::Program* p : programs) {
                if (!p) continue;
                if (joinPath(p->namespacePath) == curNs) {
                    for (const auto& imp : p->imports) addNsFromImport(imp);
                }
            }
        }
    }
    auto shouldCheckClass = [&](const ClassSymbol& sym) -> bool {
        if (!hasUserProgram || activeAllStdlib) return true;
        if (!isStdlibNs(sym.namespaceName)) return true;
        return activeStdlibNs.contains(sym.namespaceName);
    };

    auto inferClassMethods = [&](ClassSymbol& sym) {
        currentClass_ = &sym;
        currentProgram_ = sym.program;
        for (auto& sig : sym.methods) {
            if (!sig.inferReturnType || !sig.decl) continue;
            inferredReturns_.clear();
            isInferringReturn_ = true;
            sig.returnType = kAnyType;
            const size_t savedDiags = ctx_.diagnostics.size();
            checkMethod(sym, sig);
            ctx_.diagnostics.resize(savedDiags);
            isInferringReturn_ = false;
            sig.inferReturnType = false;

            bool hasNull = false;
            std::vector<TypeID> nonNulls;
            for (const TypeID rt : inferredReturns_) {
                if (rt == kErrorType) continue;
                if (rt == kNullType) {
                    hasNull = true;
                    continue;
                }
                const TypeID mat = ctx_.types.materialize(rt);
                if (std::find(nonNulls.begin(), nonNulls.end(), mat) == nonNulls.end()) {
                    nonNulls.push_back(mat);
                }
            }
            if (nonNulls.empty()) {
                sig.returnType = hasNull ? ctx_.types.getOrCreateNullable(kAnyType) : kNoneType;
            } else if (nonNulls.size() == 1) {
                sig.returnType = hasNull ? ctx_.types.getOrCreateNullable(nonNulls[0]) : nonNulls[0];
            } else {
                const TypeID u = ctx_.types.getOrCreateUnion(std::move(nonNulls));
                sig.returnType = hasNull ? ctx_.types.getOrCreateNullable(u) : u;
            }
            if (sig.isLazy && sig.returnType != kNoneType && sig.returnType != kErrorType) {
                sig.returnType = ctx_.types.getOrCreateLazy(sig.returnType);
            }
            if (sig.isAsync && sig.returnType != kErrorType) {
                sig.returnType = ctx_.types.getOrCreateIncoming(sig.returnType);
            }
        }
        currentProgram_ = nullptr;
        currentClass_ = nullptr;
    };
    for (auto& [fqn, sym] : ctx_.classes) {
        if (!sym.isMark && !sym.isMarkProcessor && !(sym.decl && !sym.decl->genericParams.empty())) {
            if (shouldCheckClass(sym)) inferClassMethods(sym);
        }
    }

    for (const frontend::Program* program : programs) {
        if (!program) continue;
        currentProgram_ = program;
        for (const auto& decl : program->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls || cls->isMark || cls->isMarkProcessor || cls->isProps || !cls->genericParams.empty()) continue;
            if (ClassSymbol* sym = ctx_.findClassByDecl(cls)) {
                if (!shouldCheckClass(*sym)) continue;
                currentClass_ = sym;
                for (auto& sig : sym->methods) {
                    if (!sig.decl || !sig.isAutoProviding || checkedMethods_.contains(&sig)) continue;
                    checkMethod(*sym, sig);
                    checkedMethods_.insert(&sig);
                }
                currentClass_ = nullptr;
            }
        }
    }

    for (const frontend::Program* program : programs) {
        if (!program) continue;
        currentProgram_ = program;
        for (const auto& decl : program->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls || cls->isMark || cls->isMarkProcessor || cls->isProps || !cls->genericParams.empty()) continue;
            if (ClassSymbol* sym = ctx_.findClassByDecl(cls)) {
                if (!shouldCheckClass(*sym)) continue;
                checkClass(*sym);
            }
        }
    }
    for (const frontend::Program* program : programs) {
        if (!program) continue;
        currentProgram_ = program;
        for (const auto& decl : program->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls || !cls->isMarkProcessor) continue;
            if (ClassSymbol* sym = ctx_.findClassByDecl(cls)) {
                currentClass_ = sym;
                for (auto& sig : sym->methods) {
                    if (!sig.decl || sig.name != "runtimeExecute") continue;
                    validateRuntimeExecute(*sym, sig);
                    checkMethod(*sym, sig);
                }
            }
        }
    }
    currentClass_ = nullptr;
    currentProgram_ = nullptr;
    for (size_t gi = 0; gi < ctx_.generatedClasses.size(); ++gi) {
        ClassSymbol* genCls = ctx_.generatedClasses[gi];
        if (!genCls) continue;
        if (hasUserProgram && isStdlibNs(genCls->namespaceName) &&
            activeStdlibNs.insert(genCls->namespaceName).second) {
            const std::string genNs = genCls->namespaceName;
            for (const frontend::Program* program : programs) {
                if (!program || joinPath(program->namespacePath) != genNs) continue;
                currentProgram_ = program;
                for (const auto& decl : program->declarations) {
                    const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
                    if (!cls || cls->isMark || cls->isMarkProcessor || cls->isProps || !cls->genericParams.empty()) continue;
                    if (ClassSymbol* sym = ctx_.findClassByDecl(cls)) {
                        inferClassMethods(*sym);
                        checkClass(*sym);
                    }
                }
            }
        }
        currentProgram_ = genCls->program;
        inferClassMethods(*genCls);
        checkClass(*genCls);
    }
    currentProgram_ = nullptr;
    return std::move(ctx_);
}

void TypeChecker::collectClassMembers(const frontend::ClassDecl& cls,
                                      ClassSymbol& sym,
                                      core::Span declSpan,
                                      bool runMarks) {
    struct ClassScopeGuard {
        ClassSymbol*& cur;
        ClassSymbol* prev;
        ~ClassScopeGuard() { cur = prev; }
    } classGuard{currentClass_, currentClass_};
    currentClass_ = &sym;

    if (cls.isEnum && !sym.fields.contains("ordinal")) {
        sym.fields.emplace("ordinal", FieldSig{
            .decl = nullptr, .name = "ordinal", .type = kIntType,
            .isLock = true, .isEmbody = false, .isClassManage = false
        });
        sym.fields.emplace("name", FieldSig{
            .decl = nullptr, .name = "name", .type = kStringType,
            .isLock = true, .isEmbody = false, .isClassManage = false
        });
        sym.fieldOrder.push_back("ordinal");
        sym.fieldOrder.push_back("name");
        for (const auto& entry : cls.enumEntries) {
            if (sym.fields.contains(entry.name)) {
                reportError("Duplicate enum entry '" + std::string(entry.name) + "'", entry.span);
                continue;
            }
            sym.fields.emplace(entry.name, FieldSig{
                .decl = nullptr, .name = entry.name, .type = sym.typeId,
                .isLock = true, .isEmbody = false, .isClassManage = true
            });
        }
    }

    for (const auto& inh : cls.inheritances) {
        if (inh.target != "this") {
            bool isGp = false;
            for (const auto& gp : cls.genericParams) {
                if (gp.name == inh.target) { isGp = true; break; }
            }
            if (isGp) {
                auto& bvec = sym.genericParamBounds[inh.target];
                for (const auto& baseRef : inh.bases) {
                    bvec.push_back(baseRef);
                }
                continue;
            }
            if (sym.genericOrigin != kErrorType) {
                continue;
            }
        }
        for (const auto& baseRef : inh.bases) {
            const TypeID baseId = resolveTypeRef(baseRef);
            if (baseId != kErrorType) {
                if (const ClassSymbol* bSym = findClassByType(baseId)) {
                    if (inh.kind == frontend::TokenKind::KwParent && bSym->isContract) {
                        reportError("Cannot use 'parent' for contract '" + std::string(bSym->decl->name) +
                                    "'; use 'contract' or 'extend' instead", inh.span);
                    }
                    if (bSym->isLambdaContract && bSym->isLock && !cls.isLambdaContract) {
                        reportError("Cannot implement 'lock lambda-contract' '" + std::string(bSym->decl->name) +
                                    "' in class '" + std::string(cls.name) + "'; use a lambda expression instead",
                                    inh.span);
                    }
                    if (bSym->isLock && !bSym->isLambdaContract) {
                        reportError("Cannot inherit from 'lock' type '" + std::string(bSym->decl->name) + "'", inh.span);
                    }
                    if (cls.isFrame && !bSym->isContract && !bSym->isTemplate) {
                        reportError("'frame' '" + std::string(cls.name) + "' cannot inherit from class '" +
                                    std::string(bSym->decl->name) + "'; only contracts are allowed", inh.span);
                    }
                }
                sym.bases.push_back(baseId);
            }
        }
    }

    if (cls.isFrame && cls.frameBase) {
        resolveFrameAlgebra(cls, sym, declSpan);
    }

    const std::string defaultMemberAccess =
        (!cls.isContract && !cls.isFrame && !cls.isEnum && !cls.isMark && !cls.isTemplate && !cls.isLambdaContract)
            ? std::string("private")
            : std::string("public");

    for (const auto& f : cls.fields) {
        if (!matchesTargetMark(f.marks)) {
            ctx_.excludedDecls.insert(&f);
            continue;
        }
        if (sym.fields.contains(f.name)) {
            reportError("Duplicate field '" + std::string(f.name) + "'", declSpan);
            continue;
        }
        if (cls.isLambdaContract) {
            reportError("'lambda-contract' '" + std::string(cls.name) + "' cannot declare fields", declSpan);
            continue;
        }
        if (f.isEmbody) {
            if (!sym.isContract) {
                reportError("'embody' field '" + std::string(f.name) + "' can only be declared in a 'contract'", declSpan);
            } else {
                const_cast<ClassSymbol&>(sym).isAbstract = true;
            }
        }
        if (f.isChain) {
            const auto* mem = f.initializer ? std::get_if<frontend::MemberExpr>(&f.initializer->node) : nullptr;
            const auto* baseIdent = mem ? std::get_if<frontend::IdentExpr>(&mem->object->node) : nullptr;
            if (!mem || !baseIdent) {
                reportError("'chain field' '" + std::string(f.name) + "' must alias a base field like `Base.field`", declSpan);
                continue;
            }
            const TypeID baseTid = resolveNamedType(baseIdent->name, mem->object->span);
            const FieldSig* targetF = findFieldInHierarchy(baseTid, mem->member);
            if (!targetF || !isSubtypeOf(sym.typeId, baseTid)) {
                reportError("'chain field' target '" + std::string(baseIdent->name) + "." +
                            std::string(mem->member) + "' not found in base classes", mem->object->span);
                continue;
            }
            TypeID explicitType = f.type ? resolveTypeRef(*f.type) : targetF->type;
            if (f.type && explicitType != targetF->type) {
                reportError("'chain field' '" + std::string(f.name) + "' type '" + ctx_.types.get(explicitType).name +
                            "' must match target field type '" + ctx_.types.get(targetF->type).name + "'", declSpan);
            }
            if (f.isLock != targetF->isLock) {
                reportError("'chain field' '" + std::string(f.name) + "' lock modifier must match target field", declSpan);
            }
            sym.fields.emplace(f.name, FieldSig{
                .decl = &f,
                .name = f.name,
                .type = targetF->type,
                .memoryColor = targetF->memoryColor,
                .isLock = targetF->isLock,
                .isEmbody = false,
                .isClassManage = false,
                .isChain = true,
                .chainTargetBase = baseIdent->name,
                .chainTargetField = mem->member
            });
            sym.fieldOrder.push_back(f.name);
            continue;
        }
        TypeID fieldType = kErrorType;
        if (f.type) {
            const bool savedInSig = inSignatureType_;
            inSignatureType_ = true;
            fieldType = resolveTypeRef(*f.type);
            inSignatureType_ = savedInSig;
        }
        if (!f.type && f.initializer) {
            const TypeID inf = ctx_.types.materialize(checkExpr(*f.initializer));
            if (inf != kErrorType && inf != kNoneType && inf != kNullType) {
                fieldType = inf;
            }
        }
        std::optional<MemoryColor> fColor;
        if (f.memoryColor) {
            if (*f.memoryColor == frontend::TokenKind::KwScoped)      fColor = MemoryColor::Scoped;
            else if (*f.memoryColor == frontend::TokenKind::KwManual) fColor = MemoryColor::Manual;
            else if (*f.memoryColor == frontend::TokenKind::KwSafe)   fColor = MemoryColor::Safe;
        }
        const auto fieldClsColor = effectiveClassColor(fieldType);
        if (fColor && *fColor == MemoryColor::Safe && fieldClsColor == MemoryColor::Scoped) {
            reportError("Cannot declare 'safe' field '" + std::string(f.name) +
                        "' of 'scoped class' type '" + ctx_.types.get(fieldType).name + "'", declSpan);
        }
        if (fColor && *fColor == MemoryColor::Safe && fieldClsColor == MemoryColor::Manual) {
            reportError("Cannot declare 'safe' field '" + std::string(f.name) +
                        "' of 'manual class' type '" + ctx_.types.get(fieldType).name + "'", declSpan);
        }
        if (fColor && (*fColor == MemoryColor::Scoped || *fColor == MemoryColor::Manual) &&
            fieldClsColor == MemoryColor::Safe) {
            reportError("Cannot declare 'scoped'/'manual' field '" + std::string(f.name) +
                        "' of 'safe class' type '" + ctx_.types.get(fieldType).name + "'", declSpan);
        }
        if (!fColor && fieldClsColor) {
            fColor = *fieldClsColor;
        }
        ctx_.resolvedFields[&f] = SemaContext::ResolvedVarInfo{
            .type = fieldType,
            .color = fColor.value_or(MemoryColor::Safe),
            .explicitType = f.type.has_value(),
            .isLock = f.isLock
        };
        sym.fields.emplace(f.name, FieldSig{
            .decl = &f,
            .name = f.name,
            .type = fieldType,
            .accessModifier = f.accessModifier.empty() ? defaultMemberAccess : std::string(f.accessModifier),
            .memoryColor = fColor,
            .isLock = f.isLock,
            .isEmbody = f.isEmbody,
            .isClassManage = f.isClassManage,
            .ownerTypeId = sym.typeId
        });
        sym.fieldOrder.push_back(f.name);
    }

    for (const auto& m : cls.methods) {
        if (!matchesTargetMark(m.marks)) {
            ctx_.excludedDecls.insert(&m);
            continue;
        }
        if (m.isEmbody) sym.isAbstract = true;

        MethodSig sig;
        sig.uniqueId = ctx_.nextMethodUid++;
        sig.decl = &m;
        sig.ownerClass = cls.name;
        sig.name = m.name;
        const bool isLifecycle = (m.name == "constructor" || m.name == "destructor");
        sig.accessModifier = m.accessModifier.empty()
            ? (isLifecycle ? std::string("public") : defaultMemberAccess)
            : std::string(m.accessModifier);
        sig.ownerTypeId = sym.typeId;
        sig.unifier = m.unifier.value_or("0");
        sig.isLock = m.isLock;
        sig.isEmbody = m.isEmbody;
        sig.isNoGc = sym.isNoGc;
        sig.isClassManage = m.isClassManage;
        sig.isLazy = m.isLazy;
        sig.isAsync = m.isAsync;
        sig.isExtern = m.isExtern;
        sig.externLib = m.externLib;
        if (m.isExtern && sig.externLib.empty() && !m.externLibIdent.empty()) {
            bool resolvedConst = false;
            if (sym.decl) {
                for (const auto& f : sym.decl->fields) {
                    if (f.name == m.externLibIdent && f.isLock && f.initializer) {
                        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&f.initializer->node);
                            lit && lit->kind == frontend::TokenKind::StringLiteral) {
                            std::string_view sv = lit->value;
                            if (sv.size() >= 2 && sv.front() == '"' && sv.back() == '"') {
                                sv = sv.substr(1, sv.size() - 2);
                            }
                            sig.externLib = std::string(sv);
                            resolvedConst = true;
                            break;
                        }
                    }
                }
            }
            if (!resolvedConst) {
                reportError("extern \"C\" library constant '" + std::string(m.externLibIdent) +
                            "' must be a 'lock' field initialized with a string literal in '" +
                            std::string(cls.name) + "'", declSpan);
            }
        }
        sig.overrideQualifier = m.overrideQualifier;
        if (m.extensionTargetType) {
            sig.extensionTargetTypeId = resolveTypeRef(*m.extensionTargetType);
        }
        const auto savedMethodGenParams = activeMethodGenericParams_;
        activeMethodGenericParams_.clear();
        for (const auto& gp : m.genericParams) {
            activeMethodGenericParams_.push_back(gp.name);
        }
        if (!m.requiredPhases.empty()) {
            uint32_t mask = 0;
            for (const std::string_view pName : m.requiredPhases) {
                const int idx = sym.findPhaseIndex(pName);
                if (idx < 0) {
                    reportError("Unknown phase '" + std::string(pName) + "' in method '" +
                                std::string(m.name) + "' of '" + std::string(cls.name) + "'", declSpan);
                } else {
                    mask |= (1u << static_cast<uint32_t>(idx));
                }
            }
            if (mask != 0) sig.requiredPhaseMask = mask;
        }

        {
            const bool savedInSig = inSignatureType_;
            inSignatureType_ = true;
            if (m.returnTypes.empty()) {
                sig.returnType = kNoneType;
            } else if (m.returnTypes.size() == 1) {
                sig.returnType = resolveTypeRef(m.returnTypes[0]);
            } else {
                std::vector<TypeID> elems;
                elems.reserve(m.returnTypes.size());
                for (const auto& rt : m.returnTypes) elems.push_back(resolveTypeRef(rt));
                sig.returnType = ctx_.types.getOrCreateTuple(std::move(elems));
            }
            if (m.isLazy && sig.returnType != kNoneType && sig.returnType != kErrorType) {
                sig.returnType = ctx_.types.getOrCreateLazy(sig.returnType);
            }
            if (m.isAsync && sig.returnType != kErrorType) {
                sig.returnType = ctx_.types.getOrCreateIncoming(sig.returnType);
            }

            for (const auto& p : m.params) {
                const TypeID pType = resolveTypeRef(p.type);
                ParamMode mode = ParamMode::Safe;
                if (p.isLink) {
                    mode = ParamMode::BorrowLink;
                } else if (p.isCopy) {
                    mode = ParamMode::Copy;
                } else if (p.memoryColor) {
                    switch (*p.memoryColor) {
                        case frontend::TokenKind::KwScoped: mode = ParamMode::MoveScoped; break;
                        case frontend::TokenKind::KwManual: mode = ParamMode::Manual; break;
                        default:                            mode = ParamMode::Safe; break;
                    }
                } else if (ctx_.types.isValueType(pType)) {
                    mode = ParamMode::Value;
                } else {
                    mode = (sig.isNoGc || effectiveClassColor(pType) == MemoryColor::Scoped) ? ParamMode::BorrowLink : ParamMode::Safe;
                }

                MemoryColor pColor = MemoryColor::Safe;
                if (mode == ParamMode::MoveScoped) pColor = MemoryColor::Scoped;
                else if (mode == ParamMode::Manual) pColor = MemoryColor::Manual;
                else if (mode == ParamMode::BorrowLink) pColor = MemoryColor::BorrowLink;
                else if (mode == ParamMode::Value) pColor = MemoryColor::Value;
                ctx_.resolvedParams[&p] = SemaContext::ResolvedVarInfo{
                    .type = pType,
                    .color = pColor,
                    .explicitType = true,
                    .isLock = p.isLock
                };
                sig.params.push_back(ParamSig{
                    .name = p.name,
                    .type = pType,
                    .mode = mode,
                    .isLock = p.isLock,
                    .isProvided = p.isProvided,
                    .hasDefault = (p.defaultValue != nullptr)
                });
            }
            inSignatureType_ = savedInSig;
        }
        activeMethodGenericParams_ = savedMethodGenParams;

        sym.methods.push_back(std::move(sig));
    }
    for (const auto& ms : sym.methods) {
        if (ms.extensionTargetTypeId != kErrorType) {
            ctx_.extensionMethods[ctx_.types.get(ms.extensionTargetTypeId).name].push_back(&ms);
        }
    }

    if (!runMarks) return;

    const MarkTarget clsTarget = cls.isContract ? MarkTarget::Contract
                               : (cls.isFrame ? MarkTarget::Frame
                               : (cls.isEnum ? MarkTarget::Enum
                               : (cls.isMarkProcessor ? MarkTarget::MarkProcessor : MarkTarget::Class)));
    applyMarks(cls.marks, clsTarget, &sym);
    for (const auto& gp : cls.genericParams) {
        applyMarks(gp.marks, MarkTarget::GenericParam, &sym);
    }

    if (sym.isNoGc) {
        for (auto& sig : sym.methods) {
            sig.isNoGc = true;
            if (!sig.decl) continue;
            for (size_t i = 0; i < sig.params.size() && i < sig.decl->params.size(); ++i) {
                const auto& pDecl = sig.decl->params[i];
                if (!pDecl.isLink && !pDecl.isCopy && !pDecl.memoryColor &&
                    !ctx_.types.isValueType(sig.params[i].type)) {
                    sig.params[i].mode = ParamMode::BorrowLink;
                }
            }
        }
    }

    for (const auto& f : cls.fields) {
        if (auto fit = sym.fields.find(f.name); fit != sym.fields.end()) {
            applyMarks(f.marks, MarkTarget::Field, &sym, &fit->second);
        }
    }

    const size_t origMethodCount = sym.methods.size();
    for (size_t mi = 0; mi < origMethodCount; ++mi) {
        if (!sym.methods[mi].decl) continue;
        const bool wasNoGc = sym.methods[mi].isNoGc;
        applyMarks(sym.methods[mi].decl->marks, MarkTarget::Method, &sym, nullptr, &sym.methods[mi]);
        if (!wasNoGc && sym.methods[mi].isNoGc) {
            auto& sig = sym.methods[mi];
            for (size_t i = 0; i < sig.params.size() && i < sig.decl->params.size(); ++i) {
                const auto& pDecl = sig.decl->params[i];
                if (!pDecl.isLink && !pDecl.isCopy && !pDecl.memoryColor &&
                    !ctx_.types.isValueType(sig.params[i].type)) {
                    sig.params[i].mode = ParamMode::BorrowLink;
                }
            }
        }
        const size_t origParamCount = sym.methods[mi].params.size();
        for (size_t pi = 0; pi < origParamCount && sym.methods[mi].decl && pi < sym.methods[mi].decl->params.size(); ++pi) {
            applyMarks(sym.methods[mi].decl->params[pi].marks, MarkTarget::Param, &sym, nullptr, &sym.methods[mi], &sym.methods[mi].params[pi]);
        }
    }

    if (sym.isPacked) {
        finalizePackedFrame(sym, declSpan);
    }

    if (!sym.phases.empty()) {
        for (auto& sig : sym.methods) {
            scanMethodPhaseTransitions(sym, sig);
            if (sym.isSharedPhase && sig.hasPhaseTransition &&
                ctx_.types.get(sig.returnType).kind != TypeKind::Exceptional) {
                reportError("'shared phase' method '" + std::string(sig.name) +
                            "' with phase transition must return an exceptional type 'T~'", declSpan);
            }
        }
        uint32_t termMask = 0;
        for (size_t i = 0; i < sym.phases.size() && i < 32; ++i) {
            const uint32_t bit = 1u << static_cast<uint32_t>(i);
            bool hasOutgoing = false;
            for (const auto& m : sym.methods) {
                if ((m.requiredPhaseMask & bit) != 0 && m.hasPhaseTransition && (m.exitPhaseMask & ~bit) != 0) {
                    hasOutgoing = true;
                    break;
                }
            }
            if (!hasOutgoing) termMask |= bit;
        }
        sym.terminalPhaseMask = termMask;
    }
}

void TypeChecker::scanMethodPhaseTransitions(const ClassSymbol& cls, MethodSig& sig) {
    if (!sig.decl || !sig.decl->body) return;
    uint32_t exitMask = 0;
    auto scanStmt = [&](auto&& self, const frontend::Stmt& st) -> void {
        std::visit(Overloaded{
            [&](const frontend::BlockStmt& b) { for (const auto& s : b.statements) self(self, *s); },
            [&](const frontend::IfStmt& s) {
                for (const auto& br : s.branches) self(self, *br.body);
                if (s.elseBranch) self(self, *s.elseBranch);
                if (s.afterBranch) self(self, *s.afterBranch);
            },
            [&](const frontend::WhileStmt& s)   { self(self, *s.body); },
            [&](const frontend::DoWhileStmt& s) { self(self, *s.body); },
            [&](const frontend::ForCStmt& s)    { self(self, *s.body); },
            [&](const frontend::ForInStmt& s)   { self(self, *s.body); },
            [&](const frontend::TryStmt& s) {
                self(self, *s.body);
                for (const auto& c : s.catches) self(self, *c.body);
                if (s.elseBranch) self(self, *s.elseBranch);
                if (s.afterBranch) self(self, *s.afterBranch);
            },
            [&](const frontend::WhenStmt& s) {
                for (const auto& br : s.branches) if (br.body) self(self, *br.body);
            },
            [&](const frontend::ExprStmt& s) {
                if (const auto* bin = std::get_if<frontend::BinaryExpr>(&s.expr->node);
                    bin && bin->op == frontend::TokenKind::Assign) {
                    const auto* lhs = std::get_if<frontend::IdentExpr>(&bin->left->node);
                    const auto* rhs = std::get_if<frontend::IdentExpr>(&bin->right->node);
                    if (lhs && lhs->name == "phase" && rhs) {
                        const int idx = cls.findPhaseIndex(rhs->name);
                        if (idx >= 0) exitMask |= (1u << static_cast<uint32_t>(idx));
                    }
                }
            },
            [&](const auto&) {}
        }, st.node);
    };
    scanStmt(scanStmt, *sig.decl->body);
    if (exitMask != 0) {
        sig.hasPhaseTransition = true;
        sig.exitPhaseMask = exitMask;
    }
}

std::string TypeChecker::formatPhaseMask(const ClassSymbol& cls, uint32_t mask) const {
    std::string out;
    size_t count = 0;
    for (size_t i = 0; i < cls.phases.size() && i < 32; ++i) {
        if ((mask & (1u << static_cast<uint32_t>(i))) != 0) {
            if (count > 0) out += " || ";
            out += cls.phases[i];
            ++count;
        }
    }
    if (count > 1) return "(" + out + ")";
    return out.empty() ? std::string("<none>") : out;
}

std::unordered_map<std::string_view, uint32_t> TypeChecker::snapshotLocalPhases() const {
    std::unordered_map<std::string_view, uint32_t> snap;
    for (const auto& sc : scopes_) {
        for (const auto& [k, v] : sc) {
            if (v.currentPhaseMask != 0) snap[k] = v.currentPhaseMask;
        }
    }
    return snap;
}

void TypeChecker::restoreLocalPhases(const std::unordered_map<std::string_view, uint32_t>& snap) {
    for (auto& sc : scopes_) {
        for (auto& [k, v] : sc) {
            if (auto it = snap.find(k); it != snap.end()) v.currentPhaseMask = it->second;
        }
    }
}

void TypeChecker::checkLoopPhaseInvariants(const std::unordered_map<std::string_view, uint32_t>& before, core::Span span) {
    for (const auto& [name, entryMask] : before) {
        if (LocalSymbol* sym = resolveLocal(name)) {
            if (sym->currentPhaseMask != 0 && (sym->currentPhaseMask & ~entryMask) != 0) {
                const ClassSymbol* cls = findClassByType(sym->type);
                const std::string ent = cls ? formatPhaseMask(*cls, entryMask) : "?";
                const std::string ext = cls ? formatPhaseMask(*cls, sym->currentPhaseMask) : "?";
                reportError("Loop phase invariant violated for '" + std::string(name) +
                            "': entered loop in @" + ent + " but exited body in @" + ext, span);
            }
        }
    }
}

void TypeChecker::finalizePackedFrame(ClassSymbol& sym, core::Span declSpan) {
    if (!sym.isFrame) {
        reportError("'*packed' can only be applied to a 'frame'", declSpan);
        return;
    }
    uint32_t bitCursor = 0;
    for (const std::string_view fname : sym.fieldOrder) {
        auto fit = sym.fields.find(fname);
        if (fit == sym.fields.end() || fit->second.isClassManage) continue;
        FieldSig& f = fit->second;
        const TypeInfo& info = ctx_.types.get(f.type);
        uint8_t width = 0;
        bool isSigned = false;
        if (info.kind == TypeKind::BitInt) {
            width = info.bitWidth;
            isSigned = info.isSigned;
        } else if (f.type == kBoolType)   { width = 1;  isSigned = false; }
        else if (f.type == kByteType)     { width = 8;  isSigned = true; }
        else if (f.type == kUbyteType)    { width = 8;  isSigned = false; }
        else if (f.type == kShortType)    { width = 16; isSigned = true; }
        else if (f.type == kUshortType)   { width = 16; isSigned = false; }
        else if (f.type == kIntType)      { width = 32; isSigned = true; }
        else if (f.type == kUintType)     { width = 32; isSigned = false; }
        else if (f.type == kLongType)     { width = 64; isSigned = true; }
        else if (f.type == kUlongType)    { width = 64; isSigned = false; }
        else {
            reportError("Field '" + std::string(f.name) + "' of '*packed' frame '" +
                        std::string(sym.decl->name) + "' cannot have type '" + info.name +
                        "' (only bool, integer primitives, bit[N], and sbit[N] are allowed)", declSpan);
            continue;
        }
        f.bitOffset = static_cast<uint16_t>(bitCursor);
        f.bitWidth = width;
        f.isBitSigned = isSigned;
        bitCursor += width;
    }
    sym.packedTotalBits = bitCursor;
    sym.packedByteSize = (bitCursor + 7u) / 8u;
}

int64_t TypeChecker::computeTypeSizeBytes(TypeID tid) const noexcept {
    if (tid == kErrorType || tid == kNoneType) return 0;
    const TypeInfo& info = ctx_.types.get(ctx_.types.unwrapExact(tid));
    if (info.kind == TypeKind::BitInt) return static_cast<int64_t>((info.bitWidth + 7u) / 8u);
    if (tid == kBoolType || tid == kByteType || tid == kUbyteType) return 1;
    if (tid == kShortType || tid == kUshortType) return 2;
    if (tid == kIntType || tid == kUintType || tid == kFloatType) return 4;
    if (tid == kLongType || tid == kUlongType || tid == kDoubleType) return 8;
    if (tid == kStringType) return 24;
    if (const ClassSymbol* cls = findClassByType(tid)) {
        if (cls->isPacked) return static_cast<int64_t>(cls->packedByteSize);
        int64_t slots = 0;
        for (const std::string_view fn : cls->fieldOrder) {
            if (auto it = cls->fields.find(fn); it != cls->fields.end() && !it->second.isClassManage && !it->second.isChain) {
                slots += (it->second.type == kStringType) ? 3 : 1;
            }
        }
        return slots * 8;
    }
    return 8;
}

void TypeChecker::validateFamilyTree(const ClassSymbol& sym, core::Span declSpan) {
    {
        std::unordered_set<TypeID> visiting;
        std::unordered_set<TypeID> visited;
        auto hasCycle = [&](auto&& self, const ClassSymbol* cur) -> bool {
            if (!cur) return false;
            if (visiting.contains(cur->typeId)) return true;
            if (visited.contains(cur->typeId)) return false;
            visiting.insert(cur->typeId);
            for (const TypeID bId : cur->bases) {
                if (self(self, findClassByType(bId))) return true;
            }
            visiting.erase(cur->typeId);
            visited.insert(cur->typeId);
            return false;
        };
        if (hasCycle(hasCycle, &sym)) {
            reportError("Cyclic inheritance detected involving '" +
                        (sym.decl ? std::string(sym.decl->name) : sym.fqn) + "'", declSpan);
            return;
        }
    }

    std::vector<const ClassSymbol*> directClassBases;
    for (const TypeID bId : sym.bases) {
        if (const ClassSymbol* bSym = findClassByType(bId)) {
            if (!bSym->isContract && !bSym->isTemplate) {
                directClassBases.push_back(bSym);
            }
        }
    }

    if (directClassBases.size() >= 2) {
        auto collectClassAncestors = [&](const ClassSymbol* root) {
            std::unordered_set<TypeID> anc;
            auto dfs = [&](auto&& self, const ClassSymbol* cur) -> void {
                if (!cur || cur->isContract || cur->isTemplate) return;
                if (!anc.insert(cur->typeId).second) return;
                for (const TypeID pb : cur->bases) {
                    self(self, findClassByType(pb));
                }
            };
            dfs(dfs, root);
            return anc;
        };

        std::vector<std::unordered_set<TypeID>> ancSets;
        ancSets.reserve(directClassBases.size());
        for (const ClassSymbol* b : directClassBases) {
            ancSets.push_back(collectClassAncestors(b));
        }

        for (size_t i = 0; i < directClassBases.size(); ++i) {
            for (size_t j = i + 1; j < directClassBases.size(); ++j) {
                for (const TypeID commonTid : ancSets[i]) {
                    if (ancSets[j].contains(commonTid)) {
                        const ClassSymbol* commonCls = findClassByType(commonTid);
                        const std::string commonName = (commonCls && commonCls->decl) ? std::string(commonCls->decl->name) : "<base>";
                        reportError("Family Tree violation in '" + std::string(sym.decl->name) +
                                    "': base classes '" + std::string(directClassBases[i]->decl->name) +
                                    "' and '" + std::string(directClassBases[j]->decl->name) +
                                    "' share common class ancestor '" + commonName + "' (diamond class inheritance is forbidden)",
                                    declSpan);
                        return;
                    }
                }
            }
        }

        std::unordered_map<std::string, std::vector<std::string_view>> inheritedMethods;
        for (const ClassSymbol* b : directClassBases) {
            for (const auto& m : b->methods) {
                if (m.decl && (m.decl->isConstructor || m.decl->isDestructor)) continue;
                if (m.isClassManage || m.isEmbody) continue;
                std::string key = std::string(m.name) + "^" + std::string(m.unifier) + "#" + std::to_string(m.params.size());
                auto& owners = inheritedMethods[key];
                if (std::find(owners.begin(), owners.end(), b->decl->name) == owners.end()) {
                    owners.push_back(b->decl->name);
                }
            }
        }

        for (const auto& [key, owners] : inheritedMethods) {
            if (owners.size() < 2) continue;
            const auto caretPos = key.find('^');
            const std::string_view mName = std::string_view(key).substr(0, caretPos);
            bool hasUnqualifiedOverride = false;
            for (const auto& m : sym.methods) {
                if (m.name == mName && !m.overrideQualifier.has_value()) {
                    hasUnqualifiedOverride = true;
                    break;
                }
            }
            if (!hasUnqualifiedOverride) {
                reportError("Ambiguous inherited method '" + std::string(mName) + "' from '" +
                            std::string(owners[0]) + "' and '" + std::string(owners[1]) +
                            "'; declare explicit 'override " + std::string(mName) + "' in '" +
                            std::string(sym.decl->name) + "'", declSpan);
            }
        }
    }

    if (!sym.isContract && !sym.isTemplate && !sym.isMark && !sym.isEnum && !sym.isLambdaContract) {
        std::unordered_map<std::string, std::string_view> requiredEmbodyMethods;
        std::unordered_map<std::string_view, std::string_view> requiredEmbodyFields;
        std::unordered_set<std::string> implementedMethods;
        std::unordered_set<std::string_view> implementedFields;

        auto sigKey = [](const MethodSig& m) {
            return std::string(m.name) + "^" + std::string(m.unifier) + "#" + std::to_string(m.params.size());
        };
        std::unordered_set<TypeID> vis;
        auto collectHierarchy = [&](auto&& self, const ClassSymbol* cur) -> void {
            if (!cur || !vis.insert(cur->typeId).second) return;
            for (const auto& m : cur->methods) {
                if (m.decl && (m.decl->isConstructor || m.decl->isDestructor)) continue;
                const std::string k = sigKey(m);
                if (m.isEmbody) requiredEmbodyMethods.try_emplace(k, m.name);
                else implementedMethods.insert(k);
            }
            for (const auto& [fn, f] : cur->fields) {
                if (f.isEmbody) requiredEmbodyFields.try_emplace(fn, fn);
                else implementedFields.insert(fn);
            }
            for (const TypeID bId : cur->bases) {
                self(self, findClassByType(bId));
            }
        };
        collectHierarchy(collectHierarchy, &sym);
        for (const auto& [k, mName] : requiredEmbodyMethods) {
            if (!implementedMethods.contains(k)) {
                const_cast<ClassSymbol&>(sym).isAbstract = true;
                break;
            }
        }
        for (const auto& [fn, _] : requiredEmbodyFields) {
            if (!implementedFields.contains(fn)) {
                reportError("Class '" + (sym.decl ? std::string(sym.decl->name) : sym.fqn) +
                            "' must explicitly declare 'embody' field '" + std::string(fn) + "'", declSpan);
            }
        }
    }
}

bool TypeChecker::satisfiesTemplate(TypeID candidate, const ClassSymbol& tmpl) const noexcept {
    candidate = ctx_.types.unwrapExact(candidate);
    if (ctx_.types.get(candidate).kind == TypeKind::NonNull) {
        candidate = ctx_.types.get(candidate).inner;
    }
    const ClassSymbol* candSym = findClassByType(candidate);
    if (!candSym) {
        if (!tmpl.fields.empty()) return false;
        for (const TypeID baseTid : tmpl.bases) {
            if (const ClassSymbol* baseSym = findClassByType(baseTid)) {
                if (baseSym->isTemplate) {
                    if (!satisfiesTemplate(candidate, *baseSym)) return false;
                } else {
                    return false;
                }
            }
        }
        const TypeInfo& cInfo = ctx_.types.get(candidate);
        const bool isNum = ctx_.types.isNumeric(candidate);
        const bool isInt = ctx_.types.isInteger(candidate);
        const bool isStr = (candidate == kStringType);
        const bool isBool = (candidate == kBoolType);
        const bool isArr = (cInfo.kind == TypeKind::Array);

        auto primitiveHasMethod = [&](const MethodSig& m) -> bool {
            const std::string_view n = m.name;
            const size_t pc = m.params.size();
            if (n == "toString" && pc == 0 && m.returnType == kStringType) return true;
            if (n == "hashCode" && pc == 0 && m.returnType == kLongType) return true;

            if (isNum) {
                if (pc == 1 && (n == "$op_add" || n == "$op_sub" || n == "$op_mul" ||
                                n == "$op_div" || n == "$op_mod" || n == "$op_pow")) {
                    return typesMatchWithSelf(m.params[0].type, candidate, candidate, candidate) &&
                           typesMatchWithSelf(m.returnType, candidate, candidate, candidate);
                }
                if (pc == 0 && n == "$op_sub") {
                    return typesMatchWithSelf(m.returnType, candidate, candidate, candidate);
                }
                if (pc == 1 && (n == "$op_eq" || n == "$op_ne" || n == "$op_lt" ||
                                n == "$op_le" || n == "$op_gt" || n == "$op_ge")) {
                    return typesMatchWithSelf(m.params[0].type, candidate, candidate, candidate) &&
                           m.returnType == kBoolType;
                }
                if (isInt) {
                    if (pc == 1 && (n == "$op_bitand" || n == "$op_bitor")) {
                        return typesMatchWithSelf(m.params[0].type, candidate, candidate, candidate) &&
                               typesMatchWithSelf(m.returnType, candidate, candidate, candidate);
                    }
                    if (pc == 1 && (n == "$op_shl" || n == "$op_shr")) {
                        const TypeID p0 = m.params[0].type;
                        return (p0 == kIntType || typesMatchWithSelf(p0, candidate, candidate, candidate)) &&
                               typesMatchWithSelf(m.returnType, candidate, candidate, candidate);
                    }
                }
                return false;
            }
            if (isStr) {
                if (pc == 1 && n == "$op_add") {
                    return typesMatchWithSelf(m.params[0].type, candidate, candidate, candidate) &&
                           typesMatchWithSelf(m.returnType, candidate, candidate, candidate);
                }
                if (pc == 1 && (n == "$op_eq" || n == "$op_ne" || n == "$op_lt" ||
                                n == "$op_le" || n == "$op_gt" || n == "$op_ge")) {
                    return typesMatchWithSelf(m.params[0].type, candidate, candidate, candidate) &&
                           m.returnType == kBoolType;
                }
                return false;
            }
            if (isBool) {
                if (pc == 1 && (n == "$op_eq" || n == "$op_ne")) {
                    return typesMatchWithSelf(m.params[0].type, candidate, candidate, candidate) &&
                           m.returnType == kBoolType;
                }
                if (pc == 0 && n == "$op_not") {
                    return m.returnType == kBoolType ||
                           typesMatchWithSelf(m.returnType, candidate, candidate, candidate);
                }
                return false;
            }
            if (isArr) {
                const TypeID elem = cInfo.inner;
                if (pc == 1 && n == "$op_index") {
                    return m.params[0].type == kIntType &&
                           typesMatchWithSelf(m.returnType, candidate, elem, candidate);
                }
                if (pc == 2 && n == "$op_index_set") {
                    return m.params[0].type == kIntType &&
                           typesMatchWithSelf(m.params[1].type, candidate, elem, candidate) &&
                           m.returnType == kNoneType;
                }
                return false;
            }
            return false;
        };

        for (const auto& tMethod : tmpl.methods) {
            if (!primitiveHasMethod(tMethod)) return false;
        }
        return true;
    }
    if (candSym->typeId == tmpl.typeId) return true;

    for (const TypeID baseTid : tmpl.bases) {
        if (const ClassSymbol* baseSym = findClassByType(baseTid)) {
            if (baseSym->isTemplate) {
                if (!satisfiesTemplate(candidate, *baseSym)) return false;
            } else if (!isSubtypeOf(candidate, baseTid)) {
                return false;
            }
        }
    }

    for (const auto& [fname, tField] : tmpl.fields) {
        const FieldSig* cField = findFieldInHierarchy(candidate, fname);
        if (!cField || !typesMatchWithSelf(cField->type, candidate, tField.type, candidate)) return false;
    }

    for (const auto& tMethod : tmpl.methods) {
        const auto cands = collectMethodCandidates(candidate, tMethod.name, tMethod.unifier);
        bool matched = false;
        for (const MethodSig* cm : cands) {
            if (cm->params.size() != tMethod.params.size()) continue;
            if (!typesMatchWithSelf(cm->returnType, candidate, tMethod.returnType, candidate)) continue;
            bool paramsOk = true;
            for (size_t i = 0; i < tMethod.params.size(); ++i) {
                if (!typesMatchWithSelf(cm->params[i].type, candidate, tMethod.params[i].type, candidate)) {
                    paramsOk = false;
                    break;
                }
            }
            if (paramsOk) { matched = true; break; }
        }
        if (!matched) return false;
    }
    return true;
}

void TypeChecker::resolveFrameAlgebra(const frontend::ClassDecl& cls,
                                      ClassSymbol& sym,
                                      core::Span declSpan) {
    const TypeID baseId = resolveNamedType(*cls.frameBase, declSpan);
    if (baseId == sym.typeId) {
        reportError("Cyclic frame algebra: frame '" + std::string(cls.name) + "' cannot reference itself", declSpan);
        return;
    }
    const ClassSymbol* baseSym = findClassByType(baseId);
    if (!baseSym || !baseSym->isFrame) {
        reportError("Frame algebra base '" + std::string(*cls.frameBase) + "' must be a declared 'frame'", declSpan);
        return;
    }

    for (const std::string_view fname : baseSym->fieldOrder) {
        if (auto it = baseSym->fields.find(fname); it != baseSym->fields.end()) {
            sym.fields.emplace(fname, it->second);
            sym.fieldOrder.push_back(fname);
        }
    }

    for (const auto& op : cls.frameOps) {
        if (!op.isAdd) {
            const TypeID otherId = resolveNamedType(op.name, op.span);
            if (const ClassSymbol* otherFrame = findClassByType(otherId); otherFrame && otherFrame->isFrame) {
                for (const std::string_view fname : otherFrame->fieldOrder) {
                    auto oit = otherFrame->fields.find(fname);
                    auto sit = sym.fields.find(fname);
                    if (oit != otherFrame->fields.end() && sit != sym.fields.end()) {
                        if (sit->second.type != oit->second.type) {
                            reportError("Frame subtraction conflict on field '" + std::string(fname) +
                                        "': '" + ctx_.types.get(sit->second.type).name + "' vs '" +
                                        ctx_.types.get(oit->second.type).name + "'", op.span);
                            continue;
                        }
                        sym.fields.erase(sit);
                        sym.fieldOrder.erase(std::remove(sym.fieldOrder.begin(), sym.fieldOrder.end(), fname),
                                             sym.fieldOrder.end());
                    }
                }
            } else {
                auto sit = sym.fields.find(op.name);
                if (sit == sym.fields.end()) {
                    reportError("Cannot subtract unknown field '" + std::string(op.name) +
                                "' from frame '" + std::string(cls.name) + "'", op.span);
                } else {
                    sym.fields.erase(sit);
                    sym.fieldOrder.erase(std::remove(sym.fieldOrder.begin(), sym.fieldOrder.end(), op.name),
                                         sym.fieldOrder.end());
                }
            }
        } else {
            const TypeID otherId = resolveNamedType(op.name, op.span);
            const ClassSymbol* otherFrame = findClassByType(otherId);
            if (!otherFrame || !otherFrame->isFrame) {
                reportError("Frame addition operand '" + std::string(op.name) + "' must be a 'frame'", op.span);
                continue;
            }
            for (const std::string_view fname : otherFrame->fieldOrder) {
                auto oit = otherFrame->fields.find(fname);
                if (oit == otherFrame->fields.end()) continue;
                if (auto sit = sym.fields.find(fname); sit != sym.fields.end()) {
                    if (sit->second.type != oit->second.type) {
                        reportError("Frame addition conflict on field '" + std::string(fname) +
                                    "': '" + ctx_.types.get(sit->second.type).name + "' vs '" +
                                    ctx_.types.get(oit->second.type).name + "'", op.span);
                    }
                } else {
                    sym.fields.emplace(fname, oit->second);
                    sym.fieldOrder.push_back(fname);
                }
            }
        }
    }
}

std::optional<MemoryColor> TypeChecker::effectiveClassColor(TypeID type) const noexcept {
    if (type == kErrorType) return std::nullopt;
    const TypeInfo& info = ctx_.types.get(ctx_.types.unwrapExact(type));
    if (info.kind == TypeKind::Nullable || info.kind == TypeKind::NonNull || info.kind == TypeKind::Exceptional) {
        return effectiveClassColor(info.inner);
    }
    const ClassSymbol* cls = findClassByType(info.id);
    if (!cls) return std::nullopt;
    if (cls->classMemoryColor) return cls->classMemoryColor;
    for (const TypeID baseId : cls->bases) {
        if (auto bc = effectiveClassColor(baseId)) return bc;
    }
    return std::nullopt;
}

std::string TypeChecker::suggestClosestIdent(std::string_view name) const {
    if (name.size() < 2) return {};
    std::string best;
    size_t bestDist = 3;
    auto consider = [&](std::string_view cand) {
        if (cand == name) return;
        const size_t d = core::levenshteinDistance(name, cand);
        if (d < bestDist) { bestDist = d; best = std::string(cand); }
    };
    for (const auto& sc : scopes_) {
        for (const auto& [k, _] : sc) consider(k);
    }
    if (currentClass_) {
        for (const auto& [k, _] : currentClass_->fields) consider(k);
        for (const auto& m : currentClass_->methods) consider(m.name);
    }
    return best;
}

std::string TypeChecker::suggestClosestType(std::string_view name) const {
    if (name.size() < 2) return {};
    std::string best;
    size_t bestDist = 3;
    for (const auto& [fqn, sym] : ctx_.classes) {
        if (!sym.decl) continue;
        const std::string_view cand = sym.decl->name;
        if (cand == name) continue;
        const size_t d = core::levenshteinDistance(name, cand);
        if (d < bestDist) { bestDist = d; best = std::string(cand); }
    }
    return best;
}

void TypeChecker::collectDeclarations(const std::vector<const frontend::Program*>& programs) {
    for (const frontend::Program* program : programs) {
        if (!program) continue;
        const std::string ns = joinPath(program->namespacePath);

        for (const auto& decl : program->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls || cls->isProps) continue;
            if (!matchesTargetMark(cls->marks)) {
                ctx_.excludedDecls.insert(cls);
                continue;
            }

            const std::string fqn = ns.empty() ? std::string(cls->name) : (ns + "." + std::string(cls->name));
            if (ctx_.classes.contains(fqn)) {
                reportError("Duplicate type declaration '" + fqn + "'", decl->span);
                continue;
            }

            TypeKind kind = TypeKind::Class;
            if (cls->isTemplate)           kind = TypeKind::Template;
            else if (cls->isContract)      kind = TypeKind::Contract;
            else if (cls->isFrame)         kind = TypeKind::Frame;
            else if (cls->isEnum)          kind = TypeKind::Enum;
            else if (cls->isMark)          kind = TypeKind::Mark;
            else if (cls->isMarkProcessor) kind = TypeKind::MarkProcessor;

            const TypeID id = ctx_.types.registerNominal(cls->name, kind, cls, fqn);
            ctx_.typeIdToFqn.emplace(id, fqn);
            ctx_.declToFqn.emplace(cls, fqn);
            ctx_.classes.emplace(fqn, ClassSymbol{
                .typeId = id,
                .decl = cls,
                .program = program,
                .namespaceName = ns,
                .fqn = fqn,
                .accessModifier = cls->accessModifier.empty() ? std::string("public") : std::string(cls->accessModifier),
                .classMemoryColor = cls->memoryColor ? std::optional<MemoryColor>(
                    *cls->memoryColor == frontend::TokenKind::KwScoped ? MemoryColor::Scoped :
                    (*cls->memoryColor == frontend::TokenKind::KwManual ? MemoryColor::Manual : MemoryColor::Safe))
                    : std::nullopt,
                .isFrame = cls->isFrame,
                .isContract = cls->isContract,
                .isLambdaContract = cls->isLambdaContract,
                .isTemplate = cls->isTemplate,
                .isEnum = cls->isEnum,
                .isMark = cls->isMark,
                .isMarkProcessor = cls->isMarkProcessor,
                .isSealed = cls->isSealed,
                .isLock = cls->isLock,
                .isAbstract = cls->isContract || cls->isTemplate,
                .isNoGc = false,
                .isCheckRequired = false,
                .isSharedPhase = cls->isSharedPhase,
                .phases = cls->phases
            });
        }
    }

    buildImportScopes(programs);

    for (const frontend::Program* program : programs) {
        if (!program) continue;
        currentProgram_ = program;
        for (const auto& decl : program->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls || !cls->isMark) continue;
            if (ClassSymbol* sym = ctx_.findClassByDecl(cls)) {
                registerUserMark(*cls, *sym);
            }
        }
    }

    auto isProcessorBootstrap = [](const ClassSymbol& sym) noexcept {
        if (sym.isMarkProcessor) return true;
        if (sym.namespaceName != "kinet.core") return false;
        const std::string_view n = sym.decl ? sym.decl->name : std::string_view{};
        return n == "Access" || n == "MemoryColor" || n == "DeferKind" || n == "Mark" ||
               n == "ReflectTarget" || n == "ParamMeta" || n == "FieldMeta" || n == "MethodMeta" || n == "TypeMeta" ||
               n == "RuntimeParam" || n == "RuntimeField" || n == "RuntimeMethod" || n == "Class" || n == "Types" ||
               n == "LockableCompileTarget" || n == "ClassManageableCompileTarget" ||
               n == "NoGcCompileTarget" || n == "CheckRequireCompileTarget" || n == "AsyncThreadCompileTarget" ||
               n == "CodeBlock" || n == "CodePredicate" || n == "CodeExpr" ||
               n == "CompileTarget" || n == "CompileProject" || n == "CompileClass" ||
               n == "CompileField" || n == "CompileMethod" || n == "CompileParam" ||
               n == "CompileVar" || n == "CompileStmt" ||
               n == "CompileArgument" || n == "CompileArgumentBuilder" ||
               n == "CompileMethodBuilder" || n == "CompileFieldBuilder" ||
               n == "CompileConstructorBuilder" || n == "CompileDestructorBuilder" || n == "CompileClassBuilder";
    };

    for (const frontend::Program* program : programs) {
        if (!program) continue;
        currentProgram_ = program;
        for (const auto& decl : program->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls || cls->isMark) continue;
            ClassSymbol* sym = ctx_.findClassByDecl(cls);
            if (!sym || !isProcessorBootstrap(*sym)) continue;
            collectClassMembers(*cls, *sym, decl->span, false);
        }
    }

    for (const frontend::Program* program : programs) {
        if (!program) continue;
        currentProgram_ = program;
        for (const auto& decl : program->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls || !cls->isMarkProcessor) continue;
            if (ClassSymbol* sym = ctx_.findClassByDecl(cls)) {
                checkClass(*sym);
            }
        }
    }

    if (processorBinder_) {
        processorBinder_(programs, ctx_, marks_);
    }

    for (const frontend::Program* program : programs) {
        if (!program) continue;
        currentProgram_ = program;
        for (const auto& decl : program->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls || !cls->isEnum || cls->isMark) continue;
            ClassSymbol* sym = ctx_.findClassByDecl(cls);
            if (!sym || isProcessorBootstrap(*sym) || sym->fields.contains("ordinal")) continue;
            sym->fields.emplace("ordinal", FieldSig{
                .decl = nullptr, .name = "ordinal", .type = kIntType,
                .isLock = true, .isEmbody = false, .isClassManage = false
            });
            sym->fields.emplace("name", FieldSig{
                .decl = nullptr, .name = "name", .type = kStringType,
                .isLock = true, .isEmbody = false, .isClassManage = false
            });
            sym->fieldOrder.push_back("ordinal");
            sym->fieldOrder.push_back("name");
            for (const auto& entry : cls->enumEntries) {
                if (!sym->fields.contains(entry.name)) {
                    sym->fields.emplace(entry.name, FieldSig{
                        .decl = nullptr, .name = entry.name, .type = sym->typeId,
                        .isLock = true, .isEmbody = false, .isClassManage = true
                    });
                }
            }
        }
    }

    for (const frontend::Program* program : programs) {
        if (!program) continue;
        currentProgram_ = program;
        for (const auto& decl : program->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls || cls->isMark) continue;
            ClassSymbol* sym = ctx_.findClassByDecl(cls);
            if (!sym || isProcessorBootstrap(*sym)) continue;
            collectClassMembers(*cls, *sym, decl->span, true);
        }
    }

    for (const frontend::Program* program : programs) {
        if (!program) continue;
        currentProgram_ = program;
        for (const auto& decl : program->declarations) {
            const auto* cls = std::get_if<frontend::ClassDecl>(&decl->node);
            if (!cls || !cls->isMark) continue;
            if (ClassSymbol* sym = ctx_.findClassByDecl(cls)) {
                applyMarks(cls->marks, MarkTarget::Mark, sym);
            }
        }
    }
    if (!marks_.finishProcessors().empty()) {
        FinishProcessorContext fctx{
            .sema = &ctx_,
            .reportError = [this](std::string msg, core::Span sp) { reportError(std::move(msg), sp); },
            .reportWarning = [this](std::string msg, core::Span sp) { reportWarning(std::move(msg), sp); }
        };
        for (const auto& fp : marks_.finishProcessors()) {
            fp(fctx);
        }
    }
    currentProgram_ = nullptr;
}

bool TypeChecker::isCheckRequiredType(TypeID type) const noexcept {
    std::unordered_set<TypeID> visited;
    auto checkRec = [&](auto&& self, TypeID t) -> bool {
        if (t == kErrorType) return false;
        const TypeInfo& info = ctx_.types.get(t);
        if (info.kind == TypeKind::Exceptional) return true;
        if (info.kind == TypeKind::Nullable || info.kind == TypeKind::NonNull || info.kind == TypeKind::Exact) {
            return self(self, info.inner);
        }
        if (const ClassSymbol* cls = findClassByType(t)) {
            if (!visited.insert(cls->typeId).second) return false;
            if (cls->isCheckRequired || cls->fqn == "kinet.core.CheckedException") {
                return true;
            }
            for (const TypeID baseId : cls->bases) {
                if (self(self, baseId)) return true;
            }
        }
        return false;
    };
    return checkRec(checkRec, type);
}

void TypeChecker::markCheckedInExpr(const frontend::Expr& expr) noexcept {
    std::visit(Overloaded{
        [&](const frontend::IdentExpr& e) {
            if (LocalSymbol* sym = resolveLocal(e.name);
                sym && ctx_.types.get(sym->type).kind != TypeKind::Exceptional) {
                sym->isChecked = true;
            }
        },
        [&](const frontend::GroupingExpr& e) { markCheckedInExpr(*e.inner); },
        [&](const frontend::UnaryExpr& e)    { markCheckedInExpr(*e.operand); },
        [&](const frontend::BinaryExpr& e) {
            markCheckedInExpr(*e.left);
            markCheckedInExpr(*e.right);
        },
        [&](const frontend::CastExpr& e)   { markCheckedInExpr(*e.expr); },
        [&](const frontend::MemberExpr& e) { markCheckedInExpr(*e.object); },
        [&](const frontend::CallExpr& e)   { markCheckedInExpr(*e.callee); },
        [&](const auto&) {}
    }, expr.node);
}

void TypeChecker::markExceptionalHandled(const frontend::Expr& expr) noexcept {
    std::visit(Overloaded{
        [&](const frontend::IdentExpr& e) {
            if (LocalSymbol* sym = resolveLocal(e.name)) sym->isChecked = true;
        },
        [&](const frontend::GroupingExpr& e) { markExceptionalHandled(*e.inner); },
        [&](const frontend::UnaryExpr& e)    { markExceptionalHandled(*e.operand); },
        [&](const frontend::BinaryExpr& e) {
            markExceptionalHandled(*e.left);
            markExceptionalHandled(*e.right);
        },
        [&](const frontend::CastExpr& e)   { markExceptionalHandled(*e.expr); },
        [&](const frontend::MemberExpr& e) { markExceptionalHandled(*e.object); },
        [&](const frontend::CallExpr& e)   { markExceptionalHandled(*e.callee); },
        [&](const auto&) {}
    }, expr.node);
}

void TypeChecker::warnIfUncheckedExceptional(const frontend::Expr& expr, core::Span span) {
    if (const auto* g = std::get_if<frontend::GroupingExpr>(&expr.node)) {
        warnIfUncheckedExceptional(*g->inner, span);
        return;
    }
    if (const auto* id = std::get_if<frontend::IdentExpr>(&expr.node)) {
        if (LocalSymbol* sym = resolveLocal(id->name)) {
            if (ctx_.types.get(sym->type).kind == TypeKind::Exceptional &&
                !sym->isChecked && !sym->hasExceptionTested && !sym->hasWarnedUnchecked) {
                sym->hasWarnedUnchecked = true;
                reportWarning("Unchecked 'Exceptional<T>' '" + std::string(id->name) +
                              "' may hold an exception; handle '.hasException', '.exception', '.suppress', or '?\\?' first",
                              span);
            }
        }
    }
}

bool TypeChecker::isAllowedMarkFieldType(TypeID type) const noexcept {
    if (type == kErrorType) return true;
    const TypeInfo& info = ctx_.types.get(type);
    if (info.kind == TypeKind::Array) return isAllowedMarkFieldType(info.inner);
    if (info.kind == TypeKind::Enum)  return true;
    if (info.kind == TypeKind::Class && info.name == "Class") return true;
    if (info.kind == TypeKind::Mark || info.kind == TypeKind::Class ||
        info.kind == TypeKind::Contract || info.kind == TypeKind::MarkProcessor) {
        return false;
    }
    return info.kind == TypeKind::Primitive || type == kStringType;
}

void TypeChecker::registerUserMark(const frontend::ClassDecl& cls, ClassSymbol& sym) {
    if (auto markContract = ctx_.types.lookupByFqn("kinet.core.Mark")) {
        if (std::find(sym.bases.begin(), sym.bases.end(), *markContract) == sym.bases.end()) {
            sym.bases.push_back(*markContract);
        }
    }
    MarkDefinition def;
    def.className = std::string(cls.name);
    def.namespaceName = std::string(sym.namespaceName);
    def.kebabName = pascalToKebab(cls.name);
    def.allowedTargets = MarkTarget::Any;

    for (const auto& m : cls.marks) {
        if (m.name == "repeatable") {
            def.allowMultiple = true;
        } else if (m.name == "runtime") {
            def.isRuntime = true;
        } else if (m.name == "order" && !m.args.empty()) {
            if (const auto* lit = std::get_if<frontend::LiteralExpr>(&m.args[0].value->node);
                lit && lit->kind == frontend::TokenKind::IntLiteral) {
                int32_t prio = 0;
                std::from_chars(lit->value.data(), lit->value.data() + lit->value.size(), prio);
                def.order = prio;
            }
        } else if (m.name == "applicate") {
            MarkTarget mask = MarkTarget::None;
            for (const auto& arg : m.args) {
                if (const auto* mem = std::get_if<frontend::MemberExpr>(&arg.value->node)) {
                    mask = mask | parseApplicationTarget(mem->member);
                }
            }
            if (mask != MarkTarget::None) def.allowedTargets = mask;
        } else {
            frontend::Mark copyMark;
            copyMark.span = m.span;
            copyMark.name = m.name;
            def.metaMarks.push_back(std::move(copyMark));
        }
    }

    const std::string defaultMemberAccess =
        (!cls.isContract && !cls.isFrame && !cls.isEnum && !cls.isMark && !cls.isTemplate && !cls.isLambdaContract)
            ? std::string("private")
            : std::string("public");

    for (const auto& f : cls.fields) {
        const TypeID fType = f.type ? resolveTypeRef(*f.type) : kErrorType;
        if (!isAllowedMarkFieldType(fType)) {
            reportError("Field '" + std::string(f.name) + "' of mark '" + std::string(cls.name) +
                        "' cannot have type '" + ctx_.types.get(fType).name +
                        "' (nested marks and mutable classes are not allowed)",
                        f.type ? f.type->span : core::Span{});
            continue;
        }
        sym.fields.emplace(f.name, FieldSig{
            .decl = &f,
            .name = f.name,
            .type = fType,
            .isLock = true,
            .isEmbody = false,
            .isClassManage = false
        });
        def.fields.push_back(MarkFieldParam{
            .name = std::string(f.name),
            .type = fType,
            .hasDefault = (f.initializer != nullptr)
        });
    }

    if (!marks_.registerDefinition(std::move(def))) {
        reportError("Duplicate mark kebab-case name '*" + pascalToKebab(cls.name) +
                    "' from mark '" + std::string(cls.name) + "'", core::Span{});
    }
    sym.isRuntimeMark = def.isRuntime;
}

bool TypeChecker::matchMarkArgs(const MarkDefinition& def,
                                const frontend::Mark& mark,
                                const std::vector<TypeID>& argTypes) {
    const size_t nFields = def.fields.size();
    const auto& args = mark.args;

    const bool hasNamed = std::any_of(args.begin(), args.end(),
                                      [](const frontend::CallArg& a) { return a.name.has_value(); });
    if (!hasNamed && nFields > 0 &&
        ctx_.types.get(def.fields.back().type).kind == TypeKind::Array &&
        args.size() >= nFields - 1) {
        const size_t fixedCount = nFields - 1;
        bool fixedOk = true;
        for (size_t i = 0; i < fixedCount; ++i) {
            if (isDefaultArgPlaceholder(*args[i].value)) {
                if (!def.fields[i].hasDefault) { fixedOk = false; break; }
            } else if (!isAssignableWithHierarchy(def.fields[i].type, argTypes[i])) {
                fixedOk = false;
                break;
            }
        }
        const TypeID elemType = ctx_.types.get(def.fields.back().type).inner;
        const bool singleDirectArray =
            (args.size() == nFields) &&
            isAssignableWithHierarchy(def.fields.back().type, argTypes.back());

        if (fixedOk && !singleDirectArray) {
            bool varargsOk = true;
            for (size_t i = fixedCount; i < args.size(); ++i) {
                if (!isAssignableWithHierarchy(elemType, argTypes[i])) {
                    varargsOk = false;
                    break;
                }
            }
            if (varargsOk) return true;
        }
    }

    std::vector<bool> bound(nFields, false);
    for (size_t i = 0; i < args.size(); ++i) {
        size_t fIdx = nFields;
        if (args[i].name) {
            for (size_t f = 0; f < nFields; ++f) {
                if (def.fields[f].name == *args[i].name) { fIdx = f; break; }
            }
        } else {
            fIdx = i;
        }

        if (fIdx >= nFields || bound[fIdx]) return false;

        if (isDefaultArgPlaceholder(*args[i].value)) {
            if (!def.fields[fIdx].hasDefault) return false;
        } else if (!isAssignableWithHierarchy(def.fields[fIdx].type, argTypes[i])) {
            return false;
        }
        bound[fIdx] = true;
    }

    for (size_t f = 0; f < nFields; ++f) {
        if (!bound[f] && !def.fields[f].hasDefault) return false;
    }
    return true;
}

const MarkDefinition* TypeChecker::resolveMarkDefinition(std::string_view markName,
                                                         core::Span span,
                                                         bool reportIfMissing) {
    if (markName.find('.') != std::string_view::npos) {
        const MarkDefinition* def = marks_.findByFqn(markName);
        if (!def && reportIfMissing && marks_.isStrictUnknownMarks()) {
            reportError("Unknown mark '*" + std::string(markName) + "'", span);
        }
        return def;
    }

    if (currentProgram_) {
        if (auto sit = importScopes_.find(currentProgram_); sit != importScopes_.end()) {
            const ProgramImportScope& sc = sit->second;
            for (const auto& [shortName, typeFqn] : sc.explicitTypes) {
                if (pascalToKebab(shortName) == markName) {
                    const size_t dot = typeFqn.rfind('.');
                    const std::string mFqn = (dot != std::string::npos)
                        ? (typeFqn.substr(0, dot + 1) + std::string(markName))
                        : std::string(markName);
                    if (const MarkDefinition* def = marks_.findByFqn(mFqn)) {
                        return def;
                    }
                }
            }

            const std::string localFqn = sc.namespaceName.empty()
                ? std::string(markName)
                : (sc.namespaceName + "." + std::string(markName));
            if (const MarkDefinition* def = marks_.findByFqn(localFqn)) {
                return def;
            }

            std::vector<const MarkDefinition*> matches;
            auto addMatch = [&](const MarkDefinition* d) {
                if (!d) return;
                if (std::find(matches.begin(), matches.end(), d) == matches.end()) {
                    matches.push_back(d);
                }
            };

            for (const auto& wns : sc.wildcardNamespaces) {
                const std::string cand = wns.empty()
                    ? std::string(markName)
                    : (wns + "." + std::string(markName));
                addMatch(marks_.findByFqn(cand));
            }
            if (const auto* cands = marks_.findCandidates(markName)) {
                for (const auto& rns : sc.recursiveWildcardNamespaces) {
                    for (const auto& candFqn : *cands) {
                        const MarkDefinition* d = marks_.findByFqn(candFqn);
                        if (!d) continue;
                        if (d->namespaceName == rns || d->namespaceName.starts_with(rns + ".")) {
                            addMatch(d);
                        }
                    }
                }
                if (sc.globalWildcard) {
                    for (const auto& candFqn : *cands) {
                        addMatch(marks_.findByFqn(candFqn));
                    }
                }
            }

            if (matches.size() == 1) return matches.front();
            if (matches.size() > 1) {
                reportError("Ambiguous mark '*" + std::string(markName) +
                            "'; use explicit import with '#' or qualify as '*<namespace>." +
                            std::string(markName) + "'", span);
                return nullptr;
            }
        }
    }

    if (const MarkDefinition* coreDef = marks_.findByFqn("kinet.core." + std::string(markName))) {
        return coreDef;
    }

    if (const auto* cands = marks_.findCandidates(markName)) {
        if (cands->size() == 1) {
            return marks_.findByFqn(cands->front());
        }
        if (cands->size() > 1) {
            reportError("Ambiguous mark '*" + std::string(markName) +
                        "'; use explicit import with '#' or qualify as '*<namespace>." +
                        std::string(markName) + "'", span);
            return nullptr;
        }
    }

    if (reportIfMissing && marks_.isStrictUnknownMarks()) {
        reportError("Unknown mark '*" + std::string(markName) + "'", span);
    }
    return nullptr;
}

void TypeChecker::applyMarks(const std::vector<frontend::Mark>& marks,
                             MarkTarget target,
                             ClassSymbol* cls,
                             FieldSig* field,
                             MethodSig* method,
                             ParamSig* param,
                             LocalSymbol* local,
                             const frontend::Stmt* stmt) {
    applyMarkRange(marks.data(), marks.size(), target, cls, field, method, param, local, stmt);
}

void TypeChecker::applyMarkRange(const frontend::Mark* marks,
                                 size_t count,
                                 MarkTarget target,
                                 ClassSymbol* cls,
                                 FieldSig* field,
                                 MethodSig* method,
                                 ParamSig* param,
                                 LocalSymbol* local,
                                 const frontend::Stmt* stmt) {
    if (!marks || count == 0) return;

    struct MarkGroup {
        const MarkDefinition* def = nullptr;
        std::vector<const frontend::Mark*> items{};
    };

    std::vector<MarkGroup> groups;
    std::unordered_map<std::string_view, size_t> groupIdx;
    std::unordered_set<std::string_view> seen;

    for (size_t mi = 0; mi < count; ++mi) {
        const auto& m = marks[mi];
        std::vector<TypeID> argTypes;
        argTypes.reserve(m.args.size());
        for (const auto& a : m.args) {
            if (a.value) argTypes.push_back(checkExpr(*a.value));
        }

        const MarkDefinition* def = resolveMarkDefinition(m.name, m.span, true);
        if (!def) {
            continue;
        }

        if (target != MarkTarget::Mark && !hasTarget(def->allowedTargets, target)) {
            reportError("Mark '*" + std::string(m.name) + "' cannot be applied to " +
                        std::string(markTargetName(target)), m.span);
            continue;
        }

        if (!def->allowMultiple && !seen.insert(def->fqn).second) {
            reportError("Duplicate mark '*" + std::string(m.name) +
                        "' (add *repeatable to mark '" + def->className + "' to allow multiple)",
                        m.span);
            continue;
        }

        if (!matchMarkArgs(*def, m, argTypes)) {
            reportError("Arguments do not match fields of mark '*" + std::string(m.name) + "'", m.span);
            continue;
        }

        auto recordMarkName = [&](const std::string& kb, const frontend::Mark* mPtr) {
            auto pushUnique = [&](std::vector<std::string>& vec, std::vector<const frontend::Mark*>& asts) {
                if (std::find(vec.begin(), vec.end(), kb) == vec.end()) {
                    vec.push_back(kb);
                }
                if (mPtr) asts.push_back(mPtr);
            };
            if (local)       pushUnique(local->appliedMarks, local->appliedMarkAsts);
            else if (param)  pushUnique(param->appliedMarks, param->appliedMarkAsts);
            else if (field)  pushUnique(field->appliedMarks, field->appliedMarkAsts);
            else if (method) pushUnique(method->appliedMarks, method->appliedMarkAsts);
            else if (cls)    pushUnique(cls->appliedMarks, cls->appliedMarkAsts);
        };
        ctx_.resolvedMarks[&m] = def;
        recordMarkName(def->kebabName, &m);

        auto git = groupIdx.find(def->fqn);
        if (git == groupIdx.end()) {
            groupIdx.emplace(def->fqn, groups.size());
            groups.push_back(MarkGroup{.def = def, .items = {&m}});
        } else {
            groups[git->second].items.push_back(&m);
        }

        if (target != MarkTarget::Mark && !def->metaMarks.empty()) {
            for (const auto& mm : def->metaMarks) {
                if (const MarkDefinition* mdef = marks_.find(mm.name)) {
                    if (hasTarget(mdef->allowedTargets, target)) {
                        auto ownedMm = std::make_unique<frontend::Mark>();
                        ownedMm->span = mm.span;
                        ownedMm->name = mm.name;
                        const frontend::Mark* mmPtr = ownedMm.get();
                        ctx_.ownedMarks.push_back(std::move(ownedMm));
                        ctx_.resolvedMarks[mmPtr] = mdef;
                        recordMarkName(mdef->kebabName, mmPtr);
                        auto mgit = groupIdx.find(mdef->fqn);
                        if (mgit == groupIdx.end()) {
                            groupIdx.emplace(mdef->fqn, groups.size());
                            groups.push_back(MarkGroup{.def = mdef, .items = {&mm}});
                        } else {
                            groups[mgit->second].items.push_back(&mm);
                        }
                    }
                }
            }
        }
    }

    std::stable_sort(groups.begin(), groups.end(),
                     [](const MarkGroup& a, const MarkGroup& b) {
                         return a.def->order < b.def->order;
                     });

    auto errCb = [this](std::string msg, core::Span sp) { reportError(std::move(msg), sp); };
    auto warnCb = [this](std::string msg, core::Span sp) { reportWarning(std::move(msg), sp); };

    for (const auto& g : groups) {
        if (g.def->onCompileBatch) {
            MarkProcessorContext mctx{
                .mark = *g.items.front(),
                .target = target,
                .sema = &ctx_,
                .classSym = cls,
                .fieldSym = field,
                .methodSym = method,
                .paramSym = param,
                .localSym = local,
                .stmt = stmt,
                .allMarks = g.items,
                .markIndex = 0,
                .markCount = g.items.size(),
                .reportError = errCb,
                .reportWarning = warnCb
            };
            g.def->onCompileBatch(mctx);
        }
        if (g.def->onCompile) {
            for (size_t i = 0; i < g.items.size(); ++i) {
                MarkProcessorContext mctx{
                    .mark = *g.items[i],
                    .target = target,
                    .sema = &ctx_,
                    .classSym = cls,
                    .fieldSym = field,
                    .methodSym = method,
                    .paramSym = param,
                    .localSym = local,
                    .stmt = stmt,
                    .allMarks = g.items,
                    .markIndex = i,
                    .markCount = g.items.size(),
                    .reportError = errCb,
                    .reportWarning = warnCb
                };
                g.def->onCompile(mctx);
            }
        }
    }
}

frontend::TypeRef TypeChecker::typeIdToTypeRef(TypeID tid, core::Span span) {
    frontend::TypeRef out;
    out.span = span;
    if (tid == kErrorType) {
        out.name = "any";
        return out;
    }
    const TypeInfo& info = ctx_.types.get(tid);
    switch (info.kind) {
        case TypeKind::Nullable:
            out = typeIdToTypeRef(info.inner, span);
            out.isNullable = true;
            return out;
        case TypeKind::NonNull:
            out = typeIdToTypeRef(info.inner, span);
            out.isNonNull = true;
            return out;
        case TypeKind::Exceptional:
            out = typeIdToTypeRef(info.inner, span);
            out.isExceptional = true;
            return out;
        case TypeKind::Exact:
            out = typeIdToTypeRef(info.inner, span);
            out.isExactType = true;
            return out;
        case TypeKind::Array: {
            const TypeInfo& elemInfo = ctx_.types.get(info.inner);
            if (elemInfo.kind == TypeKind::Nullable) {
                out = typeIdToTypeRef(elemInfo.inner, span);
                out.elemNullable = true;
            } else if (elemInfo.kind == TypeKind::NonNull) {
                out = typeIdToTypeRef(elemInfo.inner, span);
                out.elemNonNull = true;
            } else {
                out = typeIdToTypeRef(info.inner, span);
            }
            out.isArray = true;
            return out;
        }
        case TypeKind::Channel:
        case TypeKind::Shared:
        case TypeKind::Incoming:
        case TypeKind::RawPointer: {
            out.name = (info.kind == TypeKind::Channel) ? "Channel"
                     : (info.kind == TypeKind::Shared) ? "Shared"
                     : (info.kind == TypeKind::Incoming) ? "Incoming"
                     : "RawPointer";
            out.typeArgs.push_back(typeIdToTypeRef(info.inner, span));
            return out;
        }
        case TypeKind::Tuple:
            out.isTuple = true;
            for (const TypeID e : info.elements) out.typeArgs.push_back(typeIdToTypeRef(e, span));
            return out;
        case TypeKind::Union:
            out.isUnion = true;
            for (const TypeID e : info.elements) out.typeArgs.push_back(typeIdToTypeRef(e, span));
            return out;
        case TypeKind::GenericParam:
            out.name = ctx_.internString(info.name);
            return out;
        default: {
            if (const ClassSymbol* cls = findClassByType(tid);
                cls && cls->genericOrigin != kErrorType) {
                if (const ClassSymbol* orig = findClassByType(cls->genericOrigin); orig && orig->decl) {
                    out.name = orig->decl->name;
                    for (const TypeID ga : cls->genericArgTypes) {
                        out.typeArgs.push_back(typeIdToTypeRef(ga, span));
                    }
                    return out;
                }
            }
            out.name = ctx_.internString(info.name);
            return out;
        }
    }
}

TypeID TypeChecker::instantiateGenericClass(const ClassSymbol* baseSym,
                                            const std::vector<TypeID>& argTids,
                                            const std::vector<frontend::TypeRef>& argRefs,
                                            core::Span span) {
    if (!baseSym || !baseSym->decl) return kErrorType;
    if (!baseSym->genericParamBounds.empty()) {
        for (size_t gi = 0; gi < baseSym->decl->genericParams.size() && gi < argTids.size(); ++gi) {
            const auto bit = baseSym->genericParamBounds.find(baseSym->decl->genericParams[gi].name);
            if (bit == baseSym->genericParamBounds.end()) continue;
            for (const auto& boundRef : bit->second) {
                const TypeID boundTid = resolveTypeRef(boundRef);
                if (boundTid != kErrorType && !isAssignableWithHierarchy(boundTid, argTids[gi])) {
                    reportError("Type argument '" + ctx_.types.get(argTids[gi]).name +
                                "' does not satisfy constraint '" + ctx_.types.get(boundTid).name +
                                "' for generic parameter '" + std::string(baseSym->decl->genericParams[gi].name) + "'",
                                span);
                }
            }
        }
    }
    std::string specName(baseSym->decl->name);
    specName.push_back('<');
    for (size_t i = 0; i < argTids.size(); ++i) {
        if (i > 0) specName += ", ";
        specName += ctx_.types.get(argTids[i]).name;
    }
    specName.push_back('>');
    const std::string specFqn = baseSym->namespaceName.empty()
        ? specName
        : (baseSym->namespaceName + "." + specName);
    if (auto existing = ctx_.types.lookupByFqn(specFqn)) {
        return *existing;
    }

    std::vector<frontend::TypeRef> resolvedArgRefs;
    if (argRefs.size() == argTids.size()) {
        resolvedArgRefs = argRefs;
    } else {
        resolvedArgRefs.reserve(argTids.size());
        for (const TypeID at : argTids) {
            resolvedArgRefs.push_back(typeIdToTypeRef(at, span));
        }
    }

    frontend::AstCloner::TypeSubstMap subst;
    for (size_t i = 0; i < resolvedArgRefs.size() && i < baseSym->decl->genericParams.size(); ++i) {
        subst.emplace(baseSym->decl->genericParams[i].name, resolvedArgRefs[i]);
    }
    const std::string_view specNameView = ctx_.internString(specName);
    auto clonedDecl = frontend::AstCloner::cloneClassDecl(*baseSym->decl, specNameView, subst);
    frontend::ClassDecl* clonedPtr = clonedDecl.get();
    ctx_.ownedClassDecls.push_back(std::move(clonedDecl));

    const TypeKind kind = ctx_.types.get(baseSym->typeId).kind;
    const TypeID specTid = ctx_.types.registerNominal(specNameView, kind, clonedPtr, specFqn);
    ClassSymbol specSym{
        .typeId = specTid,
        .decl = clonedPtr,
        .program = baseSym->program,
        .namespaceName = baseSym->namespaceName,
        .fqn = specFqn,
        .accessModifier = baseSym->accessModifier,
        .classMemoryColor = baseSym->classMemoryColor,
        .isFrame = baseSym->isFrame,
        .isContract = baseSym->isContract,
        .isLambdaContract = baseSym->isLambdaContract,
        .isTemplate = baseSym->isTemplate,
        .isEnum = baseSym->isEnum,
        .isMark = baseSym->isMark,
        .isRuntimeMark = baseSym->isRuntimeMark,
        .isMarkProcessor = baseSym->isMarkProcessor,
        .genericOrigin = baseSym->typeId,
        .genericArgTypes = argTids,
        .isSealed = baseSym->isSealed,
        .isLock = baseSym->isLock,
        .isAbstract = baseSym->isAbstract,
        .isNoGc = baseSym->isNoGc,
        .isCheckRequired = baseSym->isCheckRequired,
        .isSharedPhase = baseSym->isSharedPhase,
        .phases = baseSym->phases
    };
    auto recordBindings = [&](auto& self, const frontend::TypeRef& tr, TypeID resolvedTid) -> void {
        if (!tr.name.empty() && resolvedTid != kErrorType) {
            TypeID unwrapped = resolvedTid;
            while (unwrapped != kErrorType) {
                const TypeKind k = ctx_.types.get(unwrapped).kind;
                if (k == TypeKind::Nullable || k == TypeKind::NonNull ||
                    k == TypeKind::Exact || k == TypeKind::Array || k == TypeKind::Exceptional) {
                    unwrapped = ctx_.types.get(unwrapped).inner;
                } else {
                    break;
                }
            }
            if (unwrapped != kErrorType) {
                specSym.genericTypeBindings.emplace(std::string(tr.name), unwrapped);
            }
        }
        const auto& info = ctx_.types.get(resolvedTid);
        if (tr.typeArgs.size() == info.elements.size()) {
            for (size_t j = 0; j < tr.typeArgs.size(); ++j) {
                self(self, tr.typeArgs[j], info.elements[j]);
            }
        } else {
            for (const auto& sub : tr.typeArgs) {
                if (!sub.name.empty()) {
                    const TypeID subTid = resolveNamedType(sub.name, sub.span);
                    if (subTid != kErrorType) self(self, sub, subTid);
                }
            }
        }
    };
    for (size_t i = 0; i < resolvedArgRefs.size() && i < argTids.size(); ++i) {
        recordBindings(recordBindings, resolvedArgRefs[i], argTids[i]);
    }
    if (currentClass_) {
        for (const auto& [bn, btid] : currentClass_->genericTypeBindings) {
            specSym.genericTypeBindings.emplace(bn, btid);
        }
    }
    ctx_.typeIdToFqn[specTid] = specFqn;
    ctx_.declToFqn[clonedPtr] = specFqn;
    auto [it, inserted] = ctx_.classes.emplace(specFqn, std::move(specSym));
    (void)inserted;

    const frontend::Program* savedProg = currentProgram_;
    currentProgram_ = baseSym->program;
    collectClassMembers(*clonedPtr, it->second, span, true);
    currentProgram_ = savedProg;

    ctx_.generatedClasses.push_back(&it->second);
    return specTid;
}

TypeID TypeChecker::resolveTypeRef(const frontend::TypeRef& ref) {
    TypeID base = kErrorType;

    if (ref.isIntersection) {
        TypeID acc = kErrorType;
        for (const auto& arg : ref.typeArgs) {
            const TypeID part = resolveTypeRef(arg);
            if (part == kErrorType) return kErrorType;
            acc = (acc == kErrorType) ? part : ctx_.types.getOrCreateIntersection(acc, part);
        }
        base = acc;
    } else if (ref.isUnion) {
        std::vector<TypeID> elems;
        elems.reserve(ref.typeArgs.size());
        for (const auto& arg : ref.typeArgs) elems.push_back(resolveTypeRef(arg));
        base = ctx_.types.getOrCreateUnion(std::move(elems));
    } else if (ref.isTuple) {
        std::vector<TypeID> elems;
        elems.reserve(ref.typeArgs.size());
        for (const auto& arg : ref.typeArgs) elems.push_back(resolveTypeRef(arg));
        base = ctx_.types.getOrCreateTuple(std::move(elems));
    } else if (ref.name == "this" && ref.typeArgs.empty()) {
        if (!currentClass_) {
            reportError("'this' type can only be used inside a class, frame, contract, or template", ref.span);
            return kErrorType;
        }
        base = inSignatureType_ ? kSelfType : currentClass_->typeId;
    } else if (ref.bitWidth > 0 && (ref.name == "bit" || ref.name == "sbit")) {
        base = ctx_.types.getOrCreateBitInt(ref.bitWidth, ref.name == "sbit");
    } else if (ref.name == "Channel" || ref.name == "Shared" || ref.name == "Incoming" ||
               ref.name == "RawPointer" || ref.name == "Exceptional") {
        if (ref.typeArgs.size() != 1) {
            reportError("'" + std::string(ref.name) + "<T>' requires exactly 1 type argument", ref.span);
            return kErrorType;
        }
        const TypeID inner = resolveTypeRef(ref.typeArgs[0]);
        if (inner == kErrorType) return kErrorType;
        if (ref.name == "Channel")         base = ctx_.types.getOrCreateChannel(inner);
        else if (ref.name == "Shared")     base = ctx_.types.getOrCreateShared(inner);
        else if (ref.name == "Incoming")   base = ctx_.types.getOrCreateIncoming(inner);
        else if (ref.name == "Exceptional") base = ctx_.types.getOrCreateExceptional(inner);
        else                               base = ctx_.types.getOrCreateRawPointer(inner);
    } else {
        bool isMethodGenericParam = false;
        for (const std::string_view mgp : activeMethodGenericParams_) {
            if (mgp == ref.name) {
                isMethodGenericParam = true;
                break;
            }
        }
        bool isGenericParam = false;
        if (currentClass_ && currentClass_->decl) {
            for (const auto& gp : currentClass_->decl->genericParams) {
                if (gp.name == ref.name) {
                    isGenericParam = true;
                    break;
                }
            }
        }
        if (isMethodGenericParam) {
            base = ctx_.types.getOrCreateGenericParam(ref.name);
        } else if (isGenericParam) {
            base = kAnyType;
        } else {
            base = resolveNamedType(ref.name, ref.span);
            if (base == kErrorType) {
                const std::string sug = suggestClosestType(ref.name);
                reportError("Unknown type '" + std::string(ref.name) + "'" +
                            (sug.empty() ? std::string{} : ("; did you mean '" + sug + "'?")), ref.span);
                return kErrorType;
            }
            if (!ref.typeArgs.empty()) {
                const ClassSymbol* baseSym = findClassByType(base);
                if (baseSym && baseSym->decl && baseSym->decl->genericParams.size() == ref.typeArgs.size()) {
                    auto usesCurrentGenericParam = [&](auto&& self, const frontend::TypeRef& tr) -> bool {
                        for (const std::string_view mgp : activeMethodGenericParams_) {
                            if (mgp == tr.name && tr.typeArgs.empty()) return true;
                        }
                        if (currentClass_ && currentClass_->decl) {
                            for (const auto& gp : currentClass_->decl->genericParams) {
                                if (gp.name == tr.name && tr.typeArgs.empty()) return true;
                            }
                        }
                        for (const auto& sub : tr.typeArgs) {
                            if (self(self, sub)) return true;
                        }
                        return false;
                    };
                    bool hasUnboundParam = false;
                    for (const auto& ta : ref.typeArgs) {
                        if (usesCurrentGenericParam(usesCurrentGenericParam, ta)) { hasUnboundParam = true; break; }
                    }
                    if (hasUnboundParam) {
                        return baseSym->typeId;
                    }
                    std::vector<TypeID> argTids;
                    argTids.reserve(ref.typeArgs.size());
                    for (const auto& ta : ref.typeArgs) {
                        const TypeID at = resolveTypeRef(ta);
                        if (at == kErrorType) return kErrorType;
                        argTids.push_back(at);
                    }
                    base = instantiateGenericClass(baseSym, argTids, ref.typeArgs, ref.span);
                }
            }
        }
    }

    if (!ref.phaseNames.empty()) {
        const ClassSymbol* cls = findClassByType(base);
        if (!cls || cls->phases.empty()) {
            reportError("Type '" + ctx_.types.get(base).name + "' does not declare phases", ref.span);
            return kErrorType;
        }
        uint32_t mask = 0;
        for (const std::string_view pn : ref.phaseNames) {
            const int idx = cls->findPhaseIndex(pn);
            if (idx < 0) {
                reportError("Unknown phase '" + std::string(pn) + "' on type '" +
                            ctx_.types.get(base).name + "'", ref.span);
            } else {
                mask |= (1u << static_cast<uint32_t>(idx));
            }
        }
        if (mask != 0) base = ctx_.types.getOrCreatePhased(base, mask, formatPhaseMask(*cls, mask));
    }

    if (ref.isArray) {
        TypeID elem = base;
        if (ref.elemNullable) elem = ctx_.types.getOrCreateNullable(elem);
        if (ref.elemNonNull)  elem = ctx_.types.getOrCreateNonNull(elem);
        base = ctx_.types.getOrCreateArray(elem);
    }
    if (ref.isNullable)    base = ctx_.types.getOrCreateNullable(base);
    if (ref.isNonNull)     base = ctx_.types.getOrCreateNonNull(base);
    if (ref.isExceptional) base = ctx_.types.getOrCreateExceptional(base);

    if (ref.isExactType) {
        if (const ClassSymbol* cls = findClassByType(base)) {
            if (cls->isContract || cls->isAbstract) {
                reportError("Cannot apply exact type 'lock' to abstract/contract type '" +
                            ctx_.types.get(base).name + "'", ref.span);
                return kErrorType;
            }
        }
        base = ctx_.types.getOrCreateExact(base);
    }

    return base;
}

void TypeChecker::checkClass(ClassSymbol& cls) {
    currentClass_ = &cls;
    if (cls.program) currentProgram_ = cls.program;
    if (!cls.isEnum && !cls.isMark && !cls.isMarkProcessor) {
        validateFamilyTree(cls, core::Span{});
        if (const auto threadTid = ctx_.types.lookupByFqn("kinet.core.Thread");
            threadTid && cls.typeId != *threadTid && isSubtypeOf(cls.typeId, *threadTid)) {
            for (auto& sig : cls.methods) {
                if (sig.name == "run") sig.isNoGc = true;
            }
        }
    }

    if (cls.isEnum && cls.decl) {
        for (const auto& entry : cls.decl->enumEntries) {
            std::vector<TypeID> argTypes;
            argTypes.reserve(entry.args.size());
            for (const auto& a : entry.args) argTypes.push_back(checkExpr(*a.value));

            const auto ctors = collectMethodCandidates(cls.typeId, "constructor", entry.ctorUnifier);
            if (!ctors.empty()) {
                std::vector<ResolvedOverload> matched;
                for (const MethodSig* cand : ctors) {
                    if (auto m = matchOverloadArgs(*cand, entry.args, argTypes)) {
                        matched.push_back(std::move(*m));
                    }
                }
                if (matched.size() > 1 && !entry.ctorUnifier) {
                    std::vector<ResolvedOverload> defUni;
                    for (auto& m : matched) {
                        if (m.method->unifier == "0") defUni.push_back(std::move(m));
                    }
                    if (defUni.size() == 1) matched = std::move(defUni);
                }
                if (matched.empty()) {
                    reportError("Enum entry '" + std::string(entry.name) +
                                "' arguments do not match any constructor", entry.span);
                } else if (matched.size() > 1) {
                    reportError("Ambiguous constructor for enum entry '" + std::string(entry.name) + "'", entry.span);
                } else {
                    ctx_.resolvedEnumEntries[&entry] = matched.front().method;
                }
            } else if (!entry.args.empty() || entry.ctorUnifier.has_value()) {
                reportError("Enum '" + std::string(cls.decl->name) +
                            "' has no matching constructor for entry '" + std::string(entry.name) + "'", entry.span);
            }
        }
    }

    for (const auto& [name, field] : cls.fields) {
        if (field.isEmbody && field.decl && field.decl->initializer) {
            reportError("'embody' field '" + std::string(name) + "' cannot have an initializer",
                        field.decl->initializer->span);
        }
        if (field.decl && field.decl->initializer && !field.isChain) {
            const TypeID initType = checkExpr(*field.decl->initializer, field.type);
            if (field.type != kErrorType && !isAssignableWithHierarchy(field.type, initType)) {
                reportError("Field '" + std::string(name) + "' expects '" +
                            ctx_.types.get(field.type).name + "', got '" +
                            ctx_.types.get(initType).name + "'",
                            field.decl->initializer->span);
            }
        }
    }

    for (size_t mi = 0; mi < cls.methods.size(); ++mi) {
        MethodSig& sig = cls.methods[mi];
        if (!sig.decl || checkedMethods_.contains(&sig)) continue;
        if (!sig.decl->genericParams.empty() && !sig.isGenericInstance) continue;
        if (cls.isMarkProcessor && sig.name == "runtimeExecute") continue;
        checkMethod(cls, sig);
        checkedMethods_.insert(&cls.methods[mi]);
    }

    currentClass_ = nullptr;
}

void TypeChecker::validateRuntimeExecute(const ClassSymbol& proc, const MethodSig& sig) {
    (void)proc;
    const core::Span sp = (sig.decl && sig.decl->body) ? sig.decl->body->span : core::Span{};
    if (sig.params.size() != 2) {
        reportError("runtimeExecute must have exactly 2 parameters: mark and target", sp);
        return;
    }

    const TypeInfo& p0 = ctx_.types.get(sig.params[0].type);
    if (p0.kind != TypeKind::Mark) {
        reportError("First parameter of runtimeExecute must be a mark type, got '" + p0.name + "'", sp);
    } else {
        const ClassSymbol* markSym = findClassByType(sig.params[0].type);
        if (!markSym || !markSym->isRuntimeMark) {
            reportError("runtimeExecute requires mark '" + p0.name + "' to be declared *runtime", sp);
        }
    }

    const TypeInfo& p1 = ctx_.types.get(sig.params[1].type);
    const std::string_view n = p1.name;
    const bool validTarget =
        n == "Class" || n == "TypeMeta" ||
        n == "RuntimeField" || n == "FieldMeta" ||
        n == "RuntimeMethod" || n == "MethodMeta" ||
        n == "RuntimeParam" || n == "ParamMeta" ||
        n == "ReflectTarget";
    if (!validTarget) {
        reportError("Second parameter of runtimeExecute must be Class, RuntimeField, RuntimeMethod, RuntimeParam, or ReflectTarget, got '" +
                    p1.name + "'", sp);
    }
}

void TypeChecker::checkMethod(ClassSymbol&  , MethodSig& sig) {
    if (sig.isExtern) return;
    currentMethod_ = &sig;
    loopDepth_ = 0;
    tryDepth_ = 0;
    arenaDepth_ = 0;
    nextSlot_ = 0;
    scopes_.clear();
    narrowedScopes_.clear();
    lockBoolFacts_.clear();
    provideScopes_.clear();
    pushScope();

    const auto& decl = *sig.decl;
    for (size_t i = 0; i < sig.params.size(); ++i) {
        const auto& pSig = sig.params[i];
        const TypeID pType = currentClass_ ? substituteSelf(pSig.type, currentClass_->typeId) : pSig.type;
        const core::Span pSpan = (i < decl.params.size()) ? decl.params[i].span : core::Span{};

        const frontend::Expr* defExpr = pSig.defaultValueExpr
            ? pSig.defaultValueExpr
            : (i < decl.params.size() ? decl.params[i].defaultValue.get() : nullptr);
        if (defExpr) {
            const TypeID defType = checkExpr(*defExpr, pType);
            if (!isAssignableWithHierarchy(pType, defType)) {
                reportError("Default value for parameter '" + std::string(pSig.name) +
                            "' expects '" + ctx_.types.get(pType).name + "', got '" +
                            ctx_.types.get(defType).name + "'",
                            defExpr->span);
            }
        }

        MemoryColor color = MemoryColor::Safe;
        switch (pSig.mode) {
            case ParamMode::Value:      color = MemoryColor::Value; break;
            case ParamMode::BorrowLink: color = MemoryColor::BorrowLink; break;
            case ParamMode::MoveScoped: color = MemoryColor::Scoped; break;
            case ParamMode::Manual:     color = MemoryColor::Manual; break;
            case ParamMode::Safe:
            case ParamMode::Copy:       color = MemoryColor::Safe; break;
        }

        uint32_t initPhase = 0;
        const TypeInfo& pInfo = ctx_.types.get(pType);
        if (pInfo.kind == TypeKind::Phased) initPhase = pInfo.phaseMask;
        else if (const ClassSymbol* pCls = findClassByType(pType); pCls && !pCls->phases.empty()) {
            initPhase = (1u << static_cast<uint32_t>(pCls->phases.size())) - 1u;
        }
        declareLocal(LocalSymbol{
            .name = pSig.name,
            .type = pType,
            .color = color,
            .isLock = pSig.isLock,
            .isParam = true,
            .currentPhaseMask = initPhase,
            .slotIndex = nextSlot_++,
            .declSpan = pSpan
        });
    }

    for (const auto& req : decl.requireExprs) {
        const TypeID reqType = checkExpr(*req, kBoolType);
        if (reqType != kErrorType && reqType != kBoolType) {
            reportError("'require' condition must be 'bool', got '" +
                        ctx_.types.get(reqType).name + "'", req->span);
        }
    }
    for (const frontend::Expr* req : sig.generatedRequires) {
        if (!req) continue;
        const TypeID reqType = checkExpr(*req, kBoolType);
        if (reqType != kErrorType && reqType != kBoolType) {
            reportError("Generated 'require' condition must be 'bool', got '" +
                        ctx_.types.get(reqType).name + "'", req->span);
        }
    }
    for (const frontend::ConstructStmt* cs : sig.generatedConstructs) {
        if (cs) checkConstructStmt(*cs, core::Span{});
    }
    for (const frontend::DeferStmt* df : sig.generatedDefers) {
        if (df) checkDeferStmt(*df);
    }
    for (const frontend::Stmt* pre : sig.generatedPrepends) {
        if (pre) checkStmt(*pre);
    }

    if (!sig.replaceOriginalBody && decl.body) {
        if (const auto* block = std::get_if<frontend::BlockStmt>(&decl.body->node)) {
            if (sig.isEmbody && !block->statements.empty()) {
                reportError("'embody' method '" + std::string(sig.name) +
                            "' cannot have body statements", decl.body->span);
            }
            for (const auto& stmt : block->statements) checkStmt(*stmt);
        }
    }

    for (const frontend::Stmt* app : sig.generatedAppends) {
        if (app) checkStmt(*app);
    }
    for (const frontend::Expr* ens : sig.generatedEnsures) {
        if (!ens) continue;
        const TypeID ensType = checkExpr(*ens, kBoolType);
        if (ensType != kErrorType && ensType != kBoolType) {
            reportError("Generated 'ensure' condition must be 'bool', got '" +
                        ctx_.types.get(ensType).name + "'", ens->span);
        }
    }

    popScope();
    currentMethod_ = nullptr;
}

void TypeChecker::checkStmt(const frontend::Stmt& stmt) {
    if (!stmt.marks.empty() && !std::holds_alternative<frontend::VarDeclStmt>(stmt.node)) {
        const bool isLoop = std::holds_alternative<frontend::WhileStmt>(stmt.node) ||
                            std::holds_alternative<frontend::DoWhileStmt>(stmt.node) ||
                            std::holds_alternative<frontend::ForCStmt>(stmt.node) ||
                            std::holds_alternative<frontend::ForInStmt>(stmt.node);
        applyMarks(stmt.marks, isLoop ? MarkTarget::Loop : MarkTarget::Stmt,
                   currentClass_, nullptr, currentMethod_, nullptr, nullptr, &stmt);
    }

    std::visit(Overloaded{
        [&](const frontend::BlockStmt& s)       { checkBlock(s); },
        [&](const frontend::VarDeclStmt& s)     { checkVarDecl(s, stmt.marks, stmt.span); },
        [&](const frontend::ExprStmt& s)        { (void)checkExpr(*s.expr, kErrorType); },
        [&](const frontend::IfStmt& s)          { checkIfStmt(s); },
        [&](const frontend::WhileStmt& s)       { checkWhileStmt(stmt, s, stmt.span); },
        [&](const frontend::DoWhileStmt& s)     { checkDoWhileStmt(stmt, s, stmt.span); },
        [&](const frontend::ForCStmt& s)        { checkForCStmt(stmt, s, stmt.span); },
        [&](const frontend::ForInStmt& s)       { checkForInStmt(stmt, s); },
        [&](const frontend::TryStmt& s)         { checkTryStmt(s); },
        [&](const frontend::DeleteStmt& s)      { checkDeleteStmt(s, stmt.span); },
        [&](const frontend::ReturnStmt& s)      { checkReturnStmt(s, stmt.span); },
        [&](const frontend::LoopControlStmt& s) { checkLoopControlStmt(s, stmt.span); },
        [&](const frontend::EnsureStmt& s) {
            const TypeID t = checkExpr(*s.condition, kBoolType);
            if (t != kErrorType && t != kBoolType) {
                reportError("'ensure' condition must be 'bool'", s.condition->span);
            }
        },
        [&](const frontend::DeferStmt& s) { checkDeferStmt(s); },
        [&](const frontend::ThatStmt& s)  { checkThatStmt(s, stmt.span); },
        [&](const frontend::WhenStmt& s)        { (void)checkWhenCommon(*s.subject, s.branches, kNoneType, false, stmt.span); },
        [&](const frontend::ConstructStmt& s)   { checkConstructStmt(s, stmt.span); },
        [&](const frontend::TupleUnpackStmt& s) { checkTupleUnpackStmt(stmt, s, stmt.marks, stmt.span); },
        [&](const frontend::ArenaStmt& s)       { checkArenaStmt(s); },
        [&](const frontend::ProvideStmt& s)     { checkProvideStmt(s); }
    }, stmt.node);
}

void TypeChecker::checkBlock(const frontend::BlockStmt& block) {
    pushScope();
    for (const auto& stmt : block.statements) checkStmt(*stmt);
    popScope();
}

void TypeChecker::checkVarDecl(const frontend::VarDeclStmt& decl,
                               const std::vector<frontend::Mark>& stmtMarks,
                               core::Span span) {
    TypeID varType = kErrorType;
    if (decl.type) {
        varType = resolveTypeRef(*decl.type);
        if (decl.isLazy && !decl.isClassManage && varType != kErrorType && ctx_.types.get(varType).kind == TypeKind::Lazy) {
            varType = ctx_.types.get(varType).inner;
        }
    }

    TypeID initType = kErrorType;
    if (decl.initializer) {
        const bool prevStaticInit = inStaticLocalInit_;
        if (decl.isClassManage && !decl.isLazy) inStaticLocalInit_ = true;
        initType = checkExpr(*decl.initializer, varType);
        inStaticLocalInit_ = prevStaticInit;
        if (varType == kErrorType) {
            if (initType == kNoneType || initType == kNullType) {
                reportError("Cannot infer type of '" + std::string(decl.name) +
                            "' from '" + ctx_.types.get(initType).name + "'", span);
            } else {
                varType = ctx_.types.materialize(initType);
            }
        } else if (!isAssignableWithHierarchy(varType, initType)) {
            reportError("Cannot initialize '" + std::string(decl.name) + "' of type '" +
                        ctx_.types.get(varType).name + "' with '" +
                        ctx_.types.get(initType).name + "'", decl.initializer->span);
        } else if (const TypeInfo& vt = ctx_.types.get(ctx_.types.unwrapExact(varType));
                   vt.kind == TypeKind::BitInt && vt.bitWidth > 0 && vt.bitWidth <= 64u) {
            if (const auto cv = evalConstIntExpr(*decl.initializer)) {
                const uint8_t w = vt.bitWidth;
                if (vt.isSigned) {
                    const int64_t minV = (w == 64u) ? std::numeric_limits<int64_t>::min() : -(int64_t(1) << (w - 1u));
                    const int64_t maxV = (w == 64u) ? std::numeric_limits<int64_t>::max() : ((int64_t(1) << (w - 1u)) - 1);
                    if (*cv < minV || *cv > maxV) {
                        reportError("Constant " + std::to_string(*cv) + " is out of range for '" + vt.name +
                                    "' (allowed: " + std::to_string(minV) + ".." + std::to_string(maxV) + ")",
                                    decl.initializer->span);
                    }
                } else {
                    const uint64_t maxV = (w == 64u) ? std::numeric_limits<uint64_t>::max() : ((uint64_t(1) << w) - 1u);
                    if (*cv < 0 || static_cast<uint64_t>(*cv) > maxV) {
                        reportError("Constant " + std::to_string(*cv) + " is out of range for '" + vt.name +
                                    "' (allowed: 0.." + std::to_string(maxV) + ")",
                                    decl.initializer->span);
                    }
                }
            }
        }
    } else if (!decl.type) {
        reportError("Variable '" + std::string(decl.name) +
                    "' requires an explicit type or initializer", span);
    }

    if (decl.isNonNullName && varType != kErrorType) {
        varType = ctx_.types.getOrCreateNonNull(varType);
    }
    if (decl.isLazy && !decl.isClassManage && varType != kErrorType && varType != kNoneType &&
        ctx_.types.get(varType).kind != TypeKind::Lazy) {
        varType = ctx_.types.getOrCreateLazy(varType);
    }

    const auto clsColor = effectiveClassColor(varType);
    MemoryColor color = MemoryColor::Safe;
    if (decl.isLink) {
        color = MemoryColor::BorrowLink;
    } else if (ctx_.types.isValueType(varType) || isHandleType(varType)) {
        color = MemoryColor::Value;
    } else if (decl.memoryColor) {
        switch (*decl.memoryColor) {
            case frontend::TokenKind::KwScoped: color = MemoryColor::Scoped; break;
            case frontend::TokenKind::KwManual: color = MemoryColor::Manual; break;
            default:                            color = MemoryColor::Safe; break;
        }
    } else if (arenaDepth_ > 0 && !decl.memoryColor) {
        color = MemoryColor::Arena;
    } else if (clsColor) {
        color = *clsColor;
    } else if (currentMethod_ && currentMethod_->isNoGc) {
        color = MemoryColor::Scoped;
    }

    if (clsColor == MemoryColor::Scoped && color == MemoryColor::Safe) {
        reportError("Cannot declare 'safe' (GC) variable '" + std::string(decl.name) +
                    "' of 'scoped class' type '" + ctx_.types.get(varType).name + "'", span);
    }
    if (clsColor == MemoryColor::Manual && color == MemoryColor::Safe) {
        reportError("Cannot declare 'safe' (GC) variable '" + std::string(decl.name) +
                    "' of 'manual class' type '" + ctx_.types.get(varType).name + "'", span);
    }
    if (clsColor == MemoryColor::Safe && (color == MemoryColor::Scoped || color == MemoryColor::Manual)) {
        reportError("Cannot declare 'scoped'/'manual' variable '" + std::string(decl.name) +
                    "' of 'safe class' type '" + ctx_.types.get(varType).name + "'", span);
    }
    if (decl.memoryColor && *decl.memoryColor == frontend::TokenKind::KwSafe) {
        if (const ClassSymbol* vCls = findClassByType(varType); vCls && vCls->isFrame) {
            reportError("Cannot declare 'safe' (GC) variable '" + std::string(decl.name) +
                        "' of 'frame' value type '" + ctx_.types.get(varType).name + "'", span);
        }
    }
    if (ctx_.props.noGcLint && currentMethod_ && currentMethod_->isNoGc && color == MemoryColor::Safe) {
        reportWarning("Declaring 'safe' (GC) variable '" + std::string(decl.name) +
                      "' inside '*no-gc' method", span);
    }

    if (decl.initializer) {
        if (ctx_.types.get(initType).kind == TypeKind::Exceptional &&
            ctx_.types.get(varType).kind != TypeKind::Exceptional) {
            markExceptionalHandled(*decl.initializer);
        }
        validateAndTransferOwnership(color, *decl.initializer, initType, decl.initializer->span);
    }

    uint32_t initPhase = 0;
    const TypeInfo& vInfo = ctx_.types.get(varType);
    if (vInfo.kind == TypeKind::Phased) initPhase = vInfo.phaseMask;
    else if (const ClassSymbol* vCls = findClassByType(varType); vCls && !vCls->phases.empty()) initPhase = 1u;
    ctx_.resolvedVars[&decl] = SemaContext::ResolvedVarInfo{
        .type = varType,
        .color = color,
        .explicitType = decl.type.has_value(),
        .isLock = decl.isLock
    };
    LocalSymbol* localSym = declareLocal(LocalSymbol{
        .name = decl.name,
        .type = varType,
        .color = color,
        .isLock = decl.isLock,
        .isParam = false,
        .isClassManage = decl.isClassManage,
        .isLazy = decl.isLazy,
        .arenaDepth = arenaDepth_,
        .currentPhaseMask = initPhase,
        .slotIndex = nextSlot_++,
        .declSpan = span,
        .varDecl = &decl
    });

    if (localSym && isCheckRequiredType(varType)) {
        localSym->isCheckRequired = true;
    }
    if (!stmtMarks.empty()) {
        applyMarks(stmtMarks, MarkTarget::Var, currentClass_, nullptr, currentMethod_, nullptr, localSym);
    }

    if (localSym && localSym->isLock && varType == kBoolType && decl.initializer) {
        bool negated = false;
        if (const auto fact = extractPositiveNarrowing(*decl.initializer, negated); fact && !negated) {
            lockBoolFacts_[decl.name] = *fact;
        }
    }
}

void TypeChecker::checkIfStmt(const frontend::IfStmt& stmt) {
    const auto phasesBefore = snapshotLocalPhases();
    std::unordered_map<std::string_view, uint32_t> mergedPhases;

    for (const auto& br : stmt.branches) {
        restoreLocalPhases(phasesBefore);
        const TypeID condType = checkExpr(*br.condition, kBoolType);
        markCheckedInExpr(*br.condition);
        if (condType != kErrorType && condType != kBoolType) {
            reportError("Condition must be 'bool', got '" +
                        ctx_.types.get(condType).name + "'", br.condition->span);
        }

        bool isNegated = false;
        const auto narrowing = extractPositiveNarrowing(*br.condition, isNegated);
        std::vector<NarrowingFact> posFacts;
        extractPositiveNarrowings(*br.condition, posFacts);

        const frontend::CastExpr* bindingCast = nullptr;
        const frontend::Expr* unwrapped = br.condition.get();
        while (const auto* grp = std::get_if<frontend::GroupingExpr>(&unwrapped->node)) {
            unwrapped = grp->inner.get();
        }
        if (const auto* cast = std::get_if<frontend::CastExpr>(&unwrapped->node); cast && cast->binding) {
            bindingCast = cast;
        }

        pushScope();
        if (bindingCast) {
            const TypeID targetType = resolveTypeRef(bindingCast->targetType);
            declareLocal(LocalSymbol{
                .name = *bindingCast->binding,
                .type = targetType,
                .color = ctx_.types.isValueType(targetType) ? MemoryColor::Value : MemoryColor::BorrowLink,
                .isLock = false,
                .isParam = false,
                .isUsed = false,
                .slotIndex = nextSlot_++,
                .declSpan = br.condition->span
            });
        } else if (!posFacts.empty()) {
            for (const auto& pf : posFacts) {
                applyNarrowingInCurrentScope(pf.varName, pf.targetType);
            }
        } else if (narrowing && !isNegated) {
            applyNarrowingInCurrentScope(narrowing->varName, narrowing->targetType);
        }

        if (const auto* block = std::get_if<frontend::BlockStmt>(&br.body->node)) {
            for (const auto& st : block->statements) checkStmt(*st);
        } else {
            checkStmt(*br.body);
        }
        if (!stmtAlwaysExits(*br.body)) {
            for (const auto& [k, mask] : snapshotLocalPhases()) {
                if (phasesBefore.contains(k)) mergedPhases[k] |= mask;
            }
        }
        popScope();

        if (narrowing && isNegated && stmt.branches.size() == 1 && !stmt.elseBranch &&
            stmtAlwaysExits(*br.body)) {
            applyNarrowingInCurrentScope(narrowing->varName, narrowing->targetType);
        }
    }

    if (stmt.elseBranch) {
        restoreLocalPhases(phasesBefore);
        bool singleNegated = false;
        std::optional<NarrowingFact> singleFact;
        if (stmt.branches.size() == 1) {
            singleFact = extractPositiveNarrowing(*stmt.branches[0].condition, singleNegated);
        }
        if (singleFact && singleNegated) {
            pushScope();
            applyNarrowingInCurrentScope(singleFact->varName, singleFact->targetType);
            if (const auto* block = std::get_if<frontend::BlockStmt>(&stmt.elseBranch->node)) {
                for (const auto& st : block->statements) checkStmt(*st);
            } else {
                checkStmt(*stmt.elseBranch);
            }
            if (!stmtAlwaysExits(*stmt.elseBranch)) {
                for (const auto& [k, mask] : snapshotLocalPhases()) {
                    if (phasesBefore.contains(k)) mergedPhases[k] |= mask;
                }
            }
            popScope();
        } else {
            checkStmt(*stmt.elseBranch);
            if (!stmtAlwaysExits(*stmt.elseBranch)) {
                for (const auto& [k, mask] : snapshotLocalPhases()) {
                    if (phasesBefore.contains(k)) mergedPhases[k] |= mask;
                }
            }
        }
    } else {
        for (const auto& [k, mask] : phasesBefore) mergedPhases[k] |= mask;
    }
    if (!mergedPhases.empty()) restoreLocalPhases(mergedPhases);
    if (stmt.afterBranch) checkStmt(*stmt.afterBranch);
}

void TypeChecker::checkWhileStmt(const frontend::Stmt& stmtNode, const frontend::WhileStmt& stmt, core::Span span) {
    const TypeID condType = checkExpr(*stmt.condition, kBoolType);
    if (condType != kErrorType && condType != kBoolType) {
        reportError("'while' condition must be 'bool', got '" +
                    ctx_.types.get(condType).name + "'", stmt.condition->span);
    }

    const bool allowInf = ctx_.allowInfiniteStmts.contains(&stmtNode) ||
        (currentMethod_ && currentMethod_->isAllowInfinite);
    checkObviousInfiniteLoop(*stmt.condition, *stmt.body, nullptr, nullptr, allowInf, span);
    const auto phasesBefore = snapshotLocalPhases();
    ++loopDepth_;
    checkStmt(*stmt.body);
    --loopDepth_;
    checkLoopPhaseInvariants(phasesBefore, span);

    if (stmt.elseBranch)  checkStmt(*stmt.elseBranch);
    if (stmt.afterBranch) checkStmt(*stmt.afterBranch);
}

void TypeChecker::checkDoWhileStmt(const frontend::Stmt& stmtNode, const frontend::DoWhileStmt& stmt, core::Span span) {
    const auto phasesBefore = snapshotLocalPhases();
    ++loopDepth_;
    checkStmt(*stmt.body);
    --loopDepth_;
    checkLoopPhaseInvariants(phasesBefore, span);

    const TypeID condType = checkExpr(*stmt.condition, kBoolType);
    if (condType != kErrorType && condType != kBoolType) {
        reportError("'do-while' condition must be 'bool', got '" +
                    ctx_.types.get(condType).name + "'", stmt.condition->span);
    }

    const bool allowInf = ctx_.allowInfiniteStmts.contains(&stmtNode) ||
        (currentMethod_ && currentMethod_->isAllowInfinite);
    checkObviousInfiniteLoop(*stmt.condition, *stmt.body, nullptr, nullptr, allowInf, span);
    if (stmt.afterBranch) checkStmt(*stmt.afterBranch);
}

void TypeChecker::checkForCStmt(const frontend::Stmt& stmtNode, const frontend::ForCStmt& stmt, core::Span span) {
    pushScope();
    if (stmt.init) checkStmt(*stmt.init);

    const TypeID condType = checkExpr(*stmt.condition, kBoolType);
    if (condType != kErrorType && condType != kBoolType) {
        reportError("'for' condition must be 'bool', got '" +
                    ctx_.types.get(condType).name + "'", stmt.condition->span);
    }
    if (stmt.step) (void)checkExpr(*stmt.step, kErrorType);

    const bool allowInf = ctx_.allowInfiniteStmts.contains(&stmtNode) ||
        (currentMethod_ && currentMethod_->isAllowInfinite);
    checkObviousInfiniteLoop(*stmt.condition, *stmt.body, stmt.init.get(), stmt.step.get(), allowInf, span);
    const auto phasesBefore = snapshotLocalPhases();
    ++loopDepth_;
    checkStmt(*stmt.body);
    --loopDepth_;
    checkLoopPhaseInvariants(phasesBefore, span);
    popScope();

    if (stmt.elseBranch)  checkStmt(*stmt.elseBranch);
    if (stmt.afterBranch) checkStmt(*stmt.afterBranch);
}

void TypeChecker::checkForInStmt(const frontend::Stmt& stmtNode, const frontend::ForInStmt& stmt) {
    TypeID elemType = kIntType;
    MemoryColor elemColor = MemoryColor::Value;

    if (stmt.rangeEnd) {
        TypeID startType = checkExpr(*stmt.startOrIterable);
        TypeID endType = checkExpr(*stmt.rangeEnd);
        if (startType != kErrorType && ctx_.types.get(startType).kind == TypeKind::Exceptional) {
            markExceptionalHandled(*stmt.startOrIterable);
            startType = ctx_.types.get(startType).inner;
        }
        if (endType != kErrorType && ctx_.types.get(endType).kind == TypeKind::Exceptional) {
            markExceptionalHandled(*stmt.rangeEnd);
            endType = ctx_.types.get(endType).inner;
        }
        if (startType != kErrorType && !ctx_.types.isInteger(startType)) {
            reportError("Range start must be an integer type", stmt.startOrIterable->span);
        }
        if (endType != kErrorType && !ctx_.types.isInteger(endType)) {
            reportError("Range end must be an integer type", stmt.rangeEnd->span);
        }
        const TypeID common = ctx_.types.commonNumericType(startType, endType);
        elemType = (common != kErrorType) ? ctx_.types.materialize(common) : kIntType;
    } else {
        const TypeID iterType = checkExpr(*stmt.startOrIterable);
        if (iterType != kErrorType) {
            const TypeInfo& info = ctx_.types.get(iterType);
            if (info.kind == TypeKind::Array) {
                elemType = info.inner;
                elemColor = ctx_.types.isValueType(elemType) ? MemoryColor::Value : MemoryColor::BorrowLink;
            } else {
                auto findZeroArg = [&](TypeID recvT, std::string_view mName) -> const MethodSig* {
                    for (const MethodSig* m : collectMethodCandidates(recvT, mName, std::nullopt)) {
                        if (m && m->params.empty() && !m->isClassManage) return m;
                    }
                    return nullptr;
                };
                const MethodSig* directHasNext = findZeroArg(iterType, "hasNext");
                const MethodSig* directNext = findZeroArg(iterType, "next");
                if (directHasNext && directHasNext->returnType == kBoolType && directNext) {
                    ForInIteratorPlan plan;
                    plan.hasNextMethod = directHasNext;
                    plan.nextMethod = directNext;
                    plan.elemType = directNext->returnType;
                    plan.iterObjType = iterType;
                    ctx_.resolvedIterators.emplace(&stmt, plan);
                    elemType = plan.elemType;
                    elemColor = ctx_.types.isValueType(elemType) ? MemoryColor::Value : MemoryColor::BorrowLink;
                } else {
                    const MethodSig* itMethod = findZeroArg(iterType, "iterator");
                    const MethodSig* itHasNext = itMethod ? findZeroArg(itMethod->returnType, "hasNext") : nullptr;
                    const MethodSig* itNext = itMethod ? findZeroArg(itMethod->returnType, "next") : nullptr;
                    if (itMethod && itHasNext && itHasNext->returnType == kBoolType && itNext) {
                        ForInIteratorPlan plan;
                        plan.iteratorMethod = itMethod;
                        plan.hasNextMethod = itHasNext;
                        plan.nextMethod = itNext;
                        plan.elemType = itNext->returnType;
                        plan.iterObjType = itMethod->returnType;
                        ctx_.resolvedIterators.emplace(&stmt, plan);
                        elemType = plan.elemType;
                        elemColor = ctx_.types.isValueType(elemType) ? MemoryColor::Value : MemoryColor::BorrowLink;
                    } else {
                        reportError("Cannot iterate over type '" + info.name + "' (expected array, range, Iterable, or Iterator)",
                                    stmt.startOrIterable->span);
                        elemType = kErrorType;
                    }
                }
            }
        }
    }

    if (stmt.step) {
        const TypeID stepType = checkExpr(*stmt.step);
        if (stepType != kErrorType && !ctx_.types.isInteger(stepType)) {
            reportError("'step' expression must be an integer type", stmt.step->span);
        }
        const bool allowInf = ctx_.allowInfiniteStmts.contains(&stmtNode) ||
            (currentMethod_ && currentMethod_->isAllowInfinite);
        if (checkInfiniteLoops_ && !allowInf) {
            if (const auto sv = evalConstIntExpr(*stmt.step); sv && *sv == 0) {
                reportError("Infinite loop detected: 'for' range step cannot be 0", stmt.step->span);
            }
        }
    }

    pushScope();
    declareLocal(LocalSymbol{
        .name = stmt.varName,
        .type = elemType,
        .color = elemColor,
        .isLock = true,
        .isParam = false,
        .isUsed = true,
        .slotIndex = nextSlot_++,
        .declSpan = stmt.startOrIterable->span
    });

    const auto phasesBefore = snapshotLocalPhases();
    ++loopDepth_;
    checkStmt(*stmt.body);
    --loopDepth_;
    checkLoopPhaseInvariants(phasesBefore, stmt.startOrIterable->span);
    popScope();

    if (stmt.elseBranch)  checkStmt(*stmt.elseBranch);
    if (stmt.afterBranch) checkStmt(*stmt.afterBranch);
}

void TypeChecker::checkTryStmt(const frontend::TryStmt& stmt) {
    if (stmt.errorVar) {
        LocalSymbol* errSym = resolveLocal(*stmt.errorVar);
        if (!errSym) {
            reportError("Undefined 'try' exception variable '" + std::string(*stmt.errorVar) + "'",
                        stmt.body->span);
        } else {
            errSym->isUsed = true;
            if (!stmt.catches.empty() || stmt.elseBranch) errSym->isChecked = true;
            if (errSym->isLock) {
                reportError("'try' variable '" + std::string(*stmt.errorVar) + "' cannot be 'lock'",
                            stmt.body->span);
            }
        }
    }

    ++tryDepth_;
    checkStmt(*stmt.body);
    --tryDepth_;

    for (const auto& c : stmt.catches) {
        const TypeID condType = checkExpr(*c.condition, kBoolType);
        markCheckedInExpr(*c.condition);
        if (condType != kErrorType && condType != kBoolType) {
            reportError("'else-if' catch condition must be 'bool'", c.condition->span);
        }

        bool isNegated = false;
        const auto narrowing = extractPositiveNarrowing(*c.condition, isNegated);
        const frontend::CastExpr* bindingCast = std::get_if<frontend::CastExpr>(&c.condition->node);

        pushScope();
        if (bindingCast && bindingCast->binding) {
            const TypeID targetType = resolveTypeRef(bindingCast->targetType);
            declareLocal(LocalSymbol{
                .name = *bindingCast->binding,
                .type = targetType,
                .color = MemoryColor::BorrowLink,
                .isLock = false,
                .isParam = false,
                .slotIndex = nextSlot_++,
                .declSpan = c.condition->span
            });
        } else if (narrowing && !isNegated) {
            applyNarrowingInCurrentScope(narrowing->varName, narrowing->targetType);
        }

        if (const auto* block = std::get_if<frontend::BlockStmt>(&c.body->node)) {
            for (const auto& st : block->statements) checkStmt(*st);
        } else {
            checkStmt(*c.body);
        }
        popScope();
    }

    if (stmt.elseBranch)  checkStmt(*stmt.elseBranch);
    if (stmt.afterBranch) checkStmt(*stmt.afterBranch);
}

void TypeChecker::checkDeleteStmt(const frontend::DeleteStmt& stmt, core::Span span) {
    const TypeID targetType = checkExpr(*stmt.target);
    if (targetType == kErrorType) return;

    if (ctx_.types.isValueType(targetType)) {
        reportError("Cannot 'delete' stack value type '" + ctx_.types.get(targetType).name + "'", span);
        return;
    }

    if (const auto* ident = std::get_if<frontend::IdentExpr>(&stmt.target->node)) {
        if (LocalSymbol* sym = resolveLocal(ident->name)) {
            if (sym->color == MemoryColor::Safe) {
                reportError("Cannot 'delete' GC-managed ('safe') variable '" + std::string(sym->name) + "'", span);
                return;
            }
            if (sym->color == MemoryColor::BorrowLink) {
                reportError("Cannot 'delete' borrowed ('link') variable '" + std::string(sym->name) + "'", span);
                return;
            }
            sym->isDeleted = true;
            invalidateBoolFactsFor(sym->name);
            return;
        }
        if (currentClass_) {
            if (const FieldSig* f = findFieldInHierarchy(currentClass_->typeId, ident->name)) {
                const MemoryColor fCol = f->memoryColor.value_or(MemoryColor::Safe);
                if (fCol == MemoryColor::Safe) {
                    reportError("Cannot 'delete' GC-managed ('safe') field '" + std::string(f->name) + "'", span);
                }
                return;
            }
        }
    } else if (const auto* mem = std::get_if<frontend::MemberExpr>(&stmt.target->node)) {
        if (auto it = ctx_.exprTypes.find(mem->object.get()); it != ctx_.exprTypes.end()) {
            const TypeInfo& info = ctx_.types.get(it->second);
            const TypeID base = (info.kind == TypeKind::Nullable) ? info.inner : it->second;
            if (const FieldSig* f = findFieldInHierarchy(base, mem->member)) {
                const MemoryColor fCol = f->memoryColor.value_or(MemoryColor::Safe);
                if (fCol == MemoryColor::Safe) {
                    reportError("Cannot 'delete' GC-managed ('safe') field '" + std::string(f->name) + "'", span);
                }
                return;
            }
        }
    }
}

void TypeChecker::checkLoopControlStmt(const frontend::LoopControlStmt& stmt, core::Span span) {
    if (loopDepth_ == 0) {
        reportError("'break'/'proceed' used outside of a loop", span);
        return;
    }

    if (stmt.loopIndex) {
        uint32_t idx = 0;
        const std::string_view sv = *stmt.loopIndex;
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), idx);
        if (ec != std::errc{} || ptr != sv.data() + sv.size() || idx >= loopDepth_) {
            reportError("Loop index '^" + std::string(sv) +
                        "' exceeds local loop nesting depth (" + std::to_string(loopDepth_) + ")", span);
        }
    }
}

void TypeChecker::checkDeferStmt(const frontend::DeferStmt& stmt) {
    if (stmt.body) {
        checkStmt(*stmt.body);
    }
}

void TypeChecker::checkThatStmt(const frontend::ThatStmt& stmt, core::Span span) {
    if (whenResultStack_.empty()) {
        reportError("'that' can only be used inside a 'when' expression branch", span);
        return;
    }
    const TypeID expected = whenResultStack_.back();
    const TypeID valType = checkExpr(*stmt.value, expected);
    if (expected != kErrorType && expected != kAnyType && !isAssignableWithHierarchy(expected, valType)) {
        reportError("'that' value of type '" + ctx_.types.get(valType).name +
                    "' does not match expected 'when' type '" + ctx_.types.get(expected).name + "'", span);
    }
    if (!whenInferredStack_.empty() && whenInferredStack_.back() == kErrorType) {
        whenInferredStack_.back() = ctx_.types.materialize(valType);
    }
}

TypeID TypeChecker::checkWhenCommon(const frontend::Expr& subject,
                                    const std::vector<frontend::WhenBranch>& branches,
                                    TypeID expectedType,
                                    bool isExpr,
                                    core::Span span) {
    const TypeID subjType = checkExpr(subject);
    const auto* subjIdent = std::get_if<frontend::IdentExpr>(&subject.node);
    const ClassSymbol* subjCls = findClassByType(subjType);

    bool seenOther = false;
    std::unordered_set<std::string> seenLiterals;
    std::unordered_set<TypeID> seenTypes;
    std::unordered_set<std::string_view> coveredEnumEntries;
    uint32_t coveredPhaseMask = 0;
    const auto phasesBefore = snapshotLocalPhases();
    std::unordered_map<std::string_view, uint32_t> mergedPhases;

    if (isExpr) {
        whenResultStack_.push_back(expectedType);
        whenInferredStack_.push_back(kErrorType);
    }

    for (const auto& br : branches) {
        if (seenOther) {
            reportError("Unreachable 'when' branch after 'other'", br.span);
        }

        const bool hasGuard = (br.guard != nullptr);
        struct TuplePatBinding {
            std::string_view name;
            TypeID type;
            core::Span span;
        };
        std::vector<TuplePatBinding> tupleBindings;

        if (br.isOther) {
            if (!hasGuard) seenOther = true;
        } else if (br.phasePattern) {
            if (!subjCls || subjCls->phases.empty()) {
                reportError("Phase pattern '@" + std::string(*br.phasePattern) + "' requires a phased subject type", br.span);
            } else {
                const int pIdx = subjCls->findPhaseIndex(*br.phasePattern);
                if (pIdx < 0) {
                    reportError("Unknown phase '" + std::string(*br.phasePattern) + "' on '" + std::string(subjCls->decl->name) + "'", br.span);
                } else if (!hasGuard) {
                    const uint32_t bit = 1u << static_cast<uint32_t>(pIdx);
                    if ((coveredPhaseMask & bit) != 0) {
                        reportError("Unreachable 'when' branch: duplicate phase pattern '@" + std::string(*br.phasePattern) + "'", br.span);
                    }
                    coveredPhaseMask |= bit;
                }
            }
        } else if (br.typePattern) {
            const TypeID patType = resolveTypeRef(*br.typePattern);
            ctx_.resolvedTypePatterns[&*br.typePattern] = patType;
            if (!hasGuard && patType != kErrorType) {
                if (!seenTypes.insert(patType).second) {
                    reportError("Unreachable 'when' branch: duplicate type pattern '" +
                                ctx_.types.get(patType).name + "'", br.span);
                }
            }
        } else {
            for (const auto& pat : br.patterns) {
                if (const auto* tupPat = std::get_if<frontend::TupleExpr>(&pat->node);
                    tupPat && ctx_.types.get(subjType).kind == TypeKind::Tuple) {
                    const auto& subjElems = ctx_.types.get(subjType).elements;
                    if (tupPat->elements.size() != subjElems.size()) {
                        reportError("Tuple pattern has " + std::to_string(tupPat->elements.size()) +
                                    " element(s), expected " + std::to_string(subjElems.size()), pat->span);
                        continue;
                    }
                    for (size_t i = 0; i < tupPat->elements.size(); ++i) {
                        const auto& elPat = tupPat->elements[i];
                        const TypeID elType = subjElems[i];
                        if (const auto* castPat = std::get_if<frontend::CastExpr>(&elPat->node)) {
                            const bool isLeadingAs = (castPat->expr == nullptr);
                            const frontend::IdentExpr* castId = castPat->expr
                                ? std::get_if<frontend::IdentExpr>(&castPat->expr->node)
                                : nullptr;
                            const bool isUnboundCastIdent = (castId && !resolveLocal(castId->name));
                            if (isLeadingAs || isUnboundCastIdent) {
                                const TypeID patType = resolveTypeRef(castPat->targetType);
                                if (patType != kErrorType && elType != kErrorType &&
                                    !isAssignableWithHierarchy(elType, patType) &&
                                    !isAssignableWithHierarchy(patType, elType)) {
                                    reportError("Type pattern '" + ctx_.types.get(patType).name +
                                                "' is incompatible with tuple element type '" +
                                                ctx_.types.get(elType).name + "'", elPat->span);
                                }
                                std::optional<std::string_view> bindName;
                                if (isUnboundCastIdent) bindName = castId->name;
                                else if (castPat->binding) bindName = *castPat->binding;
                                if (bindName && *bindName != "_") {
                                    tupleBindings.push_back(TuplePatBinding{*bindName, patType, elPat->span});
                                }
                                ctx_.exprTypes[elPat.get()] = patType;
                                continue;
                            }
                        }
                        if (const auto* id = std::get_if<frontend::IdentExpr>(&elPat->node)) {
                            if (id->name == "_" || !resolveLocal(id->name)) {
                                ctx_.exprTypes[elPat.get()] = elType;
                                tupleBindings.push_back(TuplePatBinding{id->name, elType, elPat->span});
                                continue;
                            }
                        }
                        if (const auto* range = std::get_if<frontend::RangeExpr>(&elPat->node)) {
                            const TypeID sT = checkExpr(*range->start, elType);
                            const TypeID eT = checkExpr(*range->end, elType);
                            if (sT != kErrorType && !ctx_.types.isNumeric(sT)) {
                                reportError("Range start in 'when' must be numeric", range->start->span);
                            }
                            if (eT != kErrorType && !ctx_.types.isNumeric(eT)) {
                                reportError("Range end in 'when' must be numeric", range->end->span);
                            }
                            continue;
                        }
                        const TypeID pT = checkExpr(*elPat, elType);
                        if (pT != kErrorType && elType != kErrorType &&
                            !isAssignableWithHierarchy(elType, pT) &&
                            !isAssignableWithHierarchy(pT, elType) &&
                            ctx_.types.commonNumericType(elType, pT) == kErrorType) {
                            reportError("Tuple pattern element of type '" + ctx_.types.get(pT).name +
                                        "' cannot match tuple element of type '" + ctx_.types.get(elType).name + "'",
                                        elPat->span);
                        }
                    }
                    ctx_.exprTypes[pat.get()] = subjType;
                    continue;
                }
                if (const auto* range = std::get_if<frontend::RangeExpr>(&pat->node)) {
                    const TypeID sT = checkExpr(*range->start, subjType);
                    const TypeID eT = checkExpr(*range->end, subjType);
                    if (sT != kErrorType && !ctx_.types.isNumeric(sT)) {
                        reportError("Range start in 'when' must be numeric", range->start->span);
                    }
                    if (eT != kErrorType && !ctx_.types.isNumeric(eT)) {
                        reportError("Range end in 'when' must be numeric", range->end->span);
                    }
                    continue;
                }
                const TypeID pT = checkExpr(*pat, subjType);
                if (pT != kErrorType && subjType != kErrorType &&
                    !isAssignableWithHierarchy(subjType, pT) &&
                    !isAssignableWithHierarchy(pT, subjType) &&
                    ctx_.types.commonNumericType(subjType, pT) == kErrorType) {
                    reportError("Pattern of type '" + ctx_.types.get(pT).name +
                                "' cannot match 'when' subject of type '" + ctx_.types.get(subjType).name + "'",
                                pat->span);
                }
                if (!hasGuard) {
                    if (const auto* lit = std::get_if<frontend::LiteralExpr>(&pat->node)) {
                        const std::string key = std::to_string(static_cast<int>(lit->kind)) + ":" + std::string(lit->value);
                        if (!seenLiterals.insert(key).second) {
                            reportError("Unreachable 'when' branch: duplicate pattern '" + std::string(lit->value) + "'",
                                        pat->span);
                        }
                    } else if (const auto* mem = std::get_if<frontend::MemberExpr>(&pat->node)) {
                        if (subjCls && subjCls->isEnum) {
                            if (!coveredEnumEntries.insert(mem->member).second) {
                                reportError("Unreachable 'when' branch: duplicate enum entry '" +
                                            std::string(mem->member) + "'", pat->span);
                            }
                        }
                    }
                }
            }
        }

        restoreLocalPhases(phasesBefore);
        pushScope();
        if (br.phasePattern && subjCls && subjIdent) {
            const int pIdx = subjCls->findPhaseIndex(*br.phasePattern);
            if (pIdx >= 0) {
                if (LocalSymbol* sym = resolveLocal(subjIdent->name)) {
                    sym->currentPhaseMask = (1u << static_cast<uint32_t>(pIdx));
                }
            }
        } else if (br.typePattern) {
            const TypeID patType = resolveTypeRef(*br.typePattern);
            ctx_.resolvedTypePatterns[&*br.typePattern] = patType;
            if (br.typeBinding) {
                declareLocal(LocalSymbol{
                    .name = *br.typeBinding,
                    .type = patType,
                    .color = ctx_.types.isValueType(patType) ? MemoryColor::Value : MemoryColor::BorrowLink,
                    .isLock = false,
                    .isParam = false,
                    .isUsed = false,
                    .slotIndex = nextSlot_++,
                    .declSpan = br.span
                });
            } else if (subjIdent) {
                applyNarrowingInCurrentScope(subjIdent->name, patType);
            }
        } else if (!tupleBindings.empty()) {
            std::unordered_set<std::string_view> seenBind;
            for (const auto& tb : tupleBindings) {
                if (tb.name == "_" || !seenBind.insert(tb.name).second) continue;
                declareLocal(LocalSymbol{
                    .name = tb.name,
                    .type = tb.type,
                    .color = ctx_.types.isValueType(tb.type) ? MemoryColor::Value : MemoryColor::BorrowLink,
                    .isLock = false,
                    .isParam = false,
                    .isUsed = true,
                    .slotIndex = nextSlot_++,
                    .declSpan = tb.span
                });
            }
        }

        if (br.guard) {
            const TypeID gType = checkExpr(*br.guard, kBoolType);
            if (gType != kErrorType && gType != kBoolType) {
                reportError("'when' guard condition must be 'bool'", br.guard->span);
            }
        }

        if (br.exprBody) {
            const TypeID valType = checkExpr(*br.exprBody, isExpr ? expectedType : kErrorType);
            if (isExpr) {
                if (expectedType != kErrorType && expectedType != kAnyType &&
                    !isAssignableWithHierarchy(expectedType, valType)) {
                    reportError("'when' branch returns '" + ctx_.types.get(valType).name +
                                "', expected '" + ctx_.types.get(expectedType).name + "'", br.exprBody->span);
                }
                if (whenInferredStack_.back() == kErrorType) {
                    whenInferredStack_.back() = ctx_.types.materialize(valType);
                }
            }
        } else if (br.body) {
            if (const auto* block = std::get_if<frontend::BlockStmt>(&br.body->node)) {
                for (const auto& st : block->statements) checkStmt(*st);
            } else {
                checkStmt(*br.body);
            }
        }
        for (const auto& [k, mask] : snapshotLocalPhases()) {
            if (phasesBefore.contains(k)) mergedPhases[k] |= mask;
        }
        popScope();
    }

    if (!mergedPhases.empty()) restoreLocalPhases(mergedPhases);

    if (!seenOther && subjCls && !subjCls->phases.empty() && coveredPhaseMask != 0) {
        uint32_t activeMask = (1u << static_cast<uint32_t>(subjCls->phases.size())) - 1u;
        if (subjIdent) {
            if (auto it = phasesBefore.find(subjIdent->name); it != phasesBefore.end()) activeMask = it->second;
        }
        const uint32_t missingMask = activeMask & ~coveredPhaseMask;
        if (missingMask != 0) {
            reportError("Non-exhaustive 'when' on phases of '" + std::string(subjCls->decl->name) +
                        "': missing @" + formatPhaseMask(*subjCls, missingMask), span);
        }
    }

    if (!seenOther && ctx_.types.get(subjType).kind == TypeKind::Union) {
        const auto& uElems = ctx_.types.get(subjType).elements;
        std::vector<std::string> missing;
        for (const TypeID ue : uElems) {
            if (!seenTypes.contains(ue)) missing.push_back(ctx_.types.get(ue).name);
        }
        if (!missing.empty()) {
            std::string list;
            for (size_t i = 0; i < missing.size(); ++i) {
                if (i > 0) list += ", ";
                list += missing[i];
            }
            reportError("Non-exhaustive 'when' on union type '" + ctx_.types.get(subjType).name +
                        "': missing " + list, span);
        }
    }

    if (!seenOther && subjCls) {
        if (subjCls->isEnum && subjCls->decl) {
            std::vector<std::string_view> missing;
            for (const auto& entry : subjCls->decl->enumEntries) {
                if (!coveredEnumEntries.contains(entry.name)) {
                    missing.push_back(entry.name);
                }
            }
            if (!missing.empty()) {
                std::string list;
                for (size_t i = 0; i < missing.size(); ++i) {
                    if (i > 0) list += ", ";
                    list += missing[i];
                }
                reportError("Non-exhaustive 'when' on enum '" + std::string(subjCls->decl->name) +
                            "': missing " + list, span);
            }
        } else if (subjCls->isSealed) {
            std::vector<std::string_view> missing;
            for (const auto& [fqn, cand] : ctx_.classes) {
                if (cand.typeId == subjCls->typeId || cand.isAbstract || cand.isContract || !cand.decl) continue;
                if (isSubtypeOf(cand.typeId, subjCls->typeId)) {
                    bool covered = false;
                    for (const TypeID cov : seenTypes) {
                        if (cand.typeId == cov || isSubtypeOf(cand.typeId, cov)) {
                            covered = true;
                            break;
                        }
                    }
                    if (!covered) missing.push_back(cand.decl->name);
                }
            }
            if (!missing.empty()) {
                std::string list;
                for (size_t i = 0; i < missing.size(); ++i) {
                    if (i > 0) list += ", ";
                    list += missing[i];
                }
                reportError("Non-exhaustive 'when' on sealed type '" + std::string(subjCls->decl->name) +
                            "': missing " + list, span);
            }
        }
    }

    if (isExpr) {
        const TypeID inferred = whenInferredStack_.back();
        whenResultStack_.pop_back();
        whenInferredStack_.pop_back();
        if (expectedType != kErrorType && expectedType != kAnyType) return expectedType;
        return (inferred != kErrorType) ? inferred : kNoneType;
    }
    return kNoneType;
}

void TypeChecker::checkReturnStmt(const frontend::ReturnStmt& stmt, core::Span span) {
    if (!currentMethod_) {
        reportError("'return' used outside of a method", span);
        return;
    }

    TypeID expectedRet = currentClass_
        ? substituteSelf(currentMethod_->returnType, currentClass_->typeId)
        : currentMethod_->returnType;
    if (currentMethod_->isAsync && ctx_.types.get(expectedRet).kind == TypeKind::Incoming) {
        expectedRet = ctx_.types.get(expectedRet).inner;
    }

    TypeID actualType = kNoneType;
    if (stmt.values.size() == 1) {
        actualType = checkExpr(*stmt.values[0], expectedRet);
        markCheckedInExpr(*stmt.values[0]);
        if (arenaDepth_ > 0 && !ctx_.types.isValueType(actualType)) {
            if (const auto* id = std::get_if<frontend::IdentExpr>(&stmt.values[0]->node)) {
                if (LocalSymbol* sym = resolveLocal(id->name); sym && sym->color == MemoryColor::Arena) {
                    ctx_.arenaEscapeMoves.insert(stmt.values[0].get());
                    sym->isMoved = true;
                }
            }
        }
    } else if (stmt.values.size() > 1) {
        const TypeInfo& retInfo = ctx_.types.get(expectedRet);
        std::vector<TypeID> elems;
        elems.reserve(stmt.values.size());
        for (size_t i = 0; i < stmt.values.size(); ++i) {
            const TypeID elemExpected = (retInfo.kind == TypeKind::Tuple && i < retInfo.elements.size())
                ? retInfo.elements[i]
                : kErrorType;
            elems.push_back(checkExpr(*stmt.values[i], elemExpected));
        }
        actualType = ctx_.types.getOrCreateTuple(std::move(elems));
    }

    if (isInferringReturn_) {
        inferredReturns_.push_back(actualType);
        return;
    }

    if (!isAssignableWithHierarchy(expectedRet, actualType)) {
        reportError("Method '" + std::string(currentMethod_->name) + "' expects return type '" +
                    ctx_.types.get(expectedRet).name + "', got '" +
                    ctx_.types.get(actualType).name + "'", span);
    }
}

TypeID TypeChecker::checkExpr(const frontend::Expr& expr, TypeID expectedType) {
    const TypeID type = std::visit(Overloaded{
        [&](const frontend::LiteralExpr& e)      { return checkLiteralExpr(e); },
        [&](const frontend::IdentExpr& e)        { return checkIdentExpr(expr, e, expectedType); },
        [&](const frontend::GroupingExpr& e)     { return checkExpr(*e.inner, expectedType); },
        [&](const frontend::UnaryExpr& e)        { return checkUnaryExpr(expr, e, expr.span); },
        [&](const frontend::BinaryExpr& e)       { return checkBinaryExpr(expr, e, expr.span); },
        [&](const frontend::TernaryExpr& e)      { return checkTernaryExpr(e, expr.span, expectedType); },
        [&](const frontend::MemberExpr& e)       { return checkMemberExpr(expr, e, expectedType); },
        [&](const frontend::IndexExpr& e)        { return checkIndexExpr(expr, e, expr.span); },
        [&](const frontend::CallExpr& e)         { return checkCallExpr(e, expr.span, expectedType); },
        [&](const frontend::NewExpr& e)          { return checkNewExpr(expr, e, expectedType); },
        [&](const frontend::UnifierExpr& e)      { return checkUnifierExpr(expr, e, expectedType); },
        [&](const frontend::CastExpr& e)         { return checkCastExpr(e, expr.span, expectedType); },
        [&](const frontend::ArrayLiteralExpr& e) { return checkArrayLiteralExpr(e, expr.span, expectedType); },
        [&](const frontend::TupleExpr& e)        { return checkTupleExpr(e, expr.span, expectedType); },
        [&](const frontend::BuiltinOpExpr& e) {
            const TypeID rt = checkBuiltinOpExpr(e, expr.span);
            if (e.opName == "sizeOf" || e.opName == "classOf") {
                if (e.opName == "classOf" && e.argExpr) {
                    const auto it = ctx_.exprTypes.find(e.argExpr.get());
                    if (it != ctx_.exprTypes.end()) {
                        ctx_.builtinValueTargets[&expr] = it->second;
                    }
                } else {
                    bool isValSym = false;
                    TypeID valT = kErrorType;
                    if (e.targetType && !e.targetType->isNullable && !e.targetType->isArray &&
                        e.targetType->typeArgs.empty() && !e.targetType->name.empty()) {
                        if (const auto* lv = resolveLocal(e.targetType->name)) {
                            isValSym = true;
                            valT = lv->type;
                        } else if (currentClass_) {
                            if (const auto* fl = findFieldInHierarchy(currentClass_->typeId, e.targetType->name)) {
                                isValSym = true;
                                valT = fl->type;
                            }
                        }
                    }
                    if (e.opName == "classOf" && isValSym) {
                        ctx_.builtinValueTargets[&expr] = valT;
                    } else {
                        const TypeID tid = e.targetType ? resolveTypeRef(*e.targetType) : resolveNamedType(e.target, expr.span);
                        ctx_.builtinTypeTargets[&expr] = tid;
                    }
                }
                if (e.opName == "classOf" && (!currentClass_ || currentClass_->namespaceName != "kinet.core")) {
                    ctx_.userUsesReflection = true;
                }
                if (e.opName == "sizeOf" && rt == kIntType) {
                    const TypeID tid = e.targetType ? resolveTypeRef(*e.targetType) : resolveNamedType(e.target, expr.span);
                    ctx_.constIntValues[&expr] = computeTypeSizeBytes(tid);
                }
            }
            return rt;
        },
        [&](const frontend::FunExpr& e) {
            struct ForceMethodGuard {
                uint32_t& d;
                ~ForceMethodGuard() { --d; }
            } fmGuard{forceMethodLookupDepth_};
            ++forceMethodLookupDepth_;
            return checkExpr(*e.target, expectedType);
        },
        [&](const frontend::LoopExpr& e)         { return checkLoopExpr(e, expr.span, expectedType); },
        [&](const frontend::RangeExpr& e) {
            (void)checkExpr(*e.start);
            (void)checkExpr(*e.end);
            return kBoolType;
        },
        [&](const frontend::WhenExpr& e)         { return checkWhenCommon(*e.subject, e.branches, expectedType, true, expr.span); },
        [&](const frontend::CopyExpr& e)            { return checkCopyExpr(e); },
        [&](const frontend::WaitExpr& e)            { return checkWaitExpr(e, expr.span); },
        [&](const frontend::LambdaExpr& e)          { return checkLambdaExpr(e, expr.span, expectedType); },
        [&](const frontend::ExceptionalWrapExpr& e) { return checkExceptionalWrapExpr(e, expr.span, expectedType); },
        [&](const frontend::CascadeExpr& e)         { return checkCascadeExpr(expr, e, expectedType); }
    }, expr.node);

    ctx_.exprTypes[&expr] = type;
    return type;
}

TypeID TypeChecker::checkLiteralExpr(const frontend::LiteralExpr& expr) {
    switch (expr.kind) {
        case frontend::TokenKind::IntLiteral: {
            const std::string_view v = expr.value;
            if (v.size() >= 2 && (v[v.size() - 2] == 'u' || v[v.size() - 2] == 'U') &&
                (v.back() == 'l' || v.back() == 'L')) return kUlongType;
            if (!v.empty() && (v.back() == 'u' || v.back() == 'U')) return kUintType;
            if (!v.empty() && (v.back() == 'l' || v.back() == 'L')) return kLongType;
            return kUntypedIntType;
        }
        case frontend::TokenKind::FloatLiteral:
            if (!expr.value.empty() && (expr.value.back() == 'f' || expr.value.back() == 'F')) return kFloatType;
            return kUntypedFloatType;
        case frontend::TokenKind::StringLiteral: return kStringType;
        case frontend::TokenKind::KwTrue:
        case frontend::TokenKind::KwFalse:       return kBoolType;
        case frontend::TokenKind::KwNull:        return kNullType;
        case frontend::TokenKind::KwAny:         return kAnyType;
        default:                                 return kErrorType;
    }
}

TypeID TypeChecker::checkIdentExpr(const frontend::Expr& exprNode,
                                   const frontend::IdentExpr& expr,
                                   TypeID expectedType) {
    if (expr.name == "this") {
        if (currentMethod_ && currentMethod_->extensionTargetTypeId != kErrorType) {
            return currentMethod_->extensionTargetTypeId;
        }
        if (!currentClass_) {
            reportError("'this' cannot be used outside of a class", exprNode.span);
            return kErrorType;
        }
        return currentClass_->typeId;
    }

    if (LocalSymbol* sym = resolveLocal(expr.name)) {
        if (inStaticLocalInit_ && !sym->isClassManage) {
            reportError("Non-lazy 'class-manage' local variable cannot reference method parameter or local '" +
                        std::string(expr.name) + "'; add 'lazy' to initialize on first call", exprNode.span);
            return kErrorType;
        }
        if (sym->isDeleted) {
            reportError("Use of deleted variable '" + std::string(expr.name) + "'", exprNode.span);
            return kErrorType;
        }
        if (sym->isMoved) {
            reportError("Use of moved variable '" + std::string(expr.name) + "'", exprNode.span);
            return kErrorType;
        }
        if (!lambdaScopeStack_.empty()) {
            size_t symScopeIdx = scopes_.size();
            for (size_t si = scopes_.size(); si > 0; --si) {
                if (scopes_[si - 1].contains(expr.name)) {
                    symScopeIdx = si - 1;
                    break;
                }
            }
            if (symScopeIdx < lambdaScopeStack_.back() && sym->varDecl && !sym->isLock && !sym->isLazy) {
                const TypeInfo& capInfo = ctx_.types.get(sym->type);
                const bool isSyncOrScoped =
                    capInfo.kind == TypeKind::Shared ||
                    capInfo.kind == TypeKind::Channel ||
                    capInfo.kind == TypeKind::Incoming ||
                    ((sym->color == MemoryColor::Scoped || sym->color == MemoryColor::Manual) &&
                     !ctx_.types.isValueType(sym->type));
                if (!isSyncOrScoped) {
                    ctx_.capturedBoxedVars.insert(sym->varDecl);
                }
            }
            if (symScopeIdx < lambdaScopeStack_.back() &&
                !ctx_.types.isValueType(sym->type) && !isHandleType(sym->type) &&
                (sym->color == MemoryColor::Scoped || sym->color == MemoryColor::Manual) &&
                inCopyOperandDepth_ == 0) {
                const TypeInfo& capInfo = ctx_.types.get(sym->type);
                const ClassSymbol* capCls = findClassByType(sym->type);
                const bool isSyncHandle =
                    capInfo.kind == TypeKind::Shared ||
                    capInfo.kind == TypeKind::Channel ||
                    capInfo.kind == TypeKind::Incoming ||
                    (capCls && capCls->namespaceName == "kinet.core" &&
                     (capCls->decl->name == "AtomicInt" || capCls->decl->name == "AtomicBool" ||
                      capCls->decl->name == "Mutex" || capCls->decl->name == "Condition" ||
                      capCls->decl->name == "Semaphore" || capCls->decl->name == "CountDownLatch"));
                if (!isSyncHandle) {
                    const std::string_view colName = (sym->color == MemoryColor::Scoped) ? "scoped" : "manual";
                    reportError("Cannot capture '" + std::string(colName) + "' variable '" +
                                std::string(expr.name) + "' in lambda without explicit 'copy'", exprNode.span);
                    return kErrorType;
                }
            }
        }
        sym->isUsed = true;
        return getEffectiveLocalType(*sym);
    }

    if (currentClass_) {
        if (const FieldSig* f = findFieldInHierarchy(currentClass_->typeId, expr.name)) {
            for (auto it = narrowedScopes_.rbegin(); it != narrowedScopes_.rend(); ++it) {
                if (auto found = it->find(expr.name); found != it->end()) return found->second;
            }
            return f->type;
        }
        if (expectedType != kErrorType) {
            const bool canUseThis = currentMethod_ && !currentMethod_->isClassManage && !(currentMethod_->decl && currentMethod_->decl->isConstructor);
            if (const TypeID mrT = tryResolveMethodRef(exprNode, currentClass_->typeId, expr.name, expectedType, canUseThis, true, true);
                mrT != kErrorType) {
                return mrT;
            }
        }
        if (!collectMethodCandidates(currentClass_->typeId, expr.name, std::nullopt).empty()) {
            static const std::vector<frontend::CallArg> kNoArgs;
            static const std::vector<TypeID> kNoArgTypes;
            return invokeMethodOnReceiver(&exprNode, currentClass_->typeId, expr.name,
                                          std::nullopt, kNoArgs, kNoArgTypes, expectedType, exprNode.span);
        }
    }

    if (const TypeID tid = resolveNamedType(expr.name, exprNode.span); tid != kErrorType) {
        return tid;
    }

    if (auto eit = ctx_.externFuncs.find(std::string(expr.name)); eit != ctx_.externFuncs.end()) {
        if (!eit->second.paramTypes.empty()) {
            reportError("Extern function '" + std::string(expr.name) + "' requires " +
                        std::to_string(eit->second.paramTypes.size()) + " argument(s)", exprNode.span);
            return kErrorType;
        }
        ctx_.resolvedExternCalls[&exprNode] = &eit->second;
        return eit->second.returnType;
    }

    {
        const std::string sug = suggestClosestIdent(expr.name);
        reportError("Undefined identifier '" + std::string(expr.name) + "'" +
                    (sug.empty() ? std::string{} : ("; did you mean '" + sug + "'?")), exprNode.span);
    }
    return kErrorType;
}

TypeID TypeChecker::checkUnaryExpr(const frontend::Expr& exprNode, const frontend::UnaryExpr& expr, core::Span span) {
    const TypeID expected = (expr.op == frontend::TokenKind::Bang) ? kBoolType : kErrorType;
    const TypeID opType = checkExpr(*expr.operand, expected);
    if (opType == kErrorType) return kErrorType;

    const bool isUserType = !ctx_.types.isNumeric(opType) && opType != kStringType &&
                            opType != kBoolType && opType != kNoneType && opType != kNullType;
    if (isUserType && (expr.op == frontend::TokenKind::Minus || expr.op == frontend::TokenKind::Bang)) {
        const std::string_view opName = (expr.op == frontend::TokenKind::Minus) ? "$op_sub" : "$op_not";
        const auto cands = collectMethodCandidates(opType, opName, std::nullopt);
        for (const MethodSig* cand : cands) {
            if (cand->params.empty()) {
                ctx_.resolvedCalls[&exprNode] = cand;
                return substituteSelf(cand->returnType, opType);
            }
        }
    }

    switch (expr.op) {
        case frontend::TokenKind::Bang:
            if (opType != kBoolType) {
                reportError("Operator '!' requires 'bool', got '" + ctx_.types.get(opType).name + "'", span);
                return kErrorType;
            }
            return kBoolType;
        case frontend::TokenKind::Minus:
            if (!ctx_.types.isNumeric(opType)) {
                reportError("Unary '-' requires numeric type", span);
                return kErrorType;
            }
            return opType;
        case frontend::TokenKind::PlusPlus:
        case frontend::TokenKind::MinusMinus:
            if (!ctx_.types.isNumeric(opType)) {
                reportError("Increment/decrement requires numeric type", span);
                return kErrorType;
            }
            if (isLockTarget(*expr.operand)) reportError("Cannot modify 'lock' target", span);
            return opType;
        default:
            return kErrorType;
    }
}

TypeID TypeChecker::checkBinaryExpr(const frontend::Expr& exprNode, const frontend::BinaryExpr& expr, core::Span span) {
    using frontend::TokenKind;

    if (expr.op == TokenKind::Assign) {
        if (const auto* ident = std::get_if<frontend::IdentExpr>(&expr.left->node)) {
            if (ident->name == "phase" && currentClass_ && !currentClass_->phases.empty()) {
                const auto* rhsIdent = std::get_if<frontend::IdentExpr>(&expr.right->node);
                if (!rhsIdent) {
                    reportError("'phase =' requires a declared phase identifier", expr.right->span);
                    return kErrorType;
                }
                const int pIdx = currentClass_->findPhaseIndex(rhsIdent->name);
                if (pIdx < 0) {
                    reportError("Unknown phase '" + std::string(rhsIdent->name) + "' in '" +
                                std::string(currentClass_->decl->name) + "'", expr.right->span);
                    return kErrorType;
                }
                ctx_.phaseTransitions[&expr] = static_cast<uint32_t>(pIdx);
                return kNoneType;
            }
            LocalSymbol* local = resolveLocal(ident->name);
            const bool isField = currentClass_ && findFieldInHierarchy(currentClass_->typeId, ident->name) != nullptr;
            const bool isTypeName = (resolveNamedType(ident->name, expr.left->span) != kErrorType);

            if (!local && !isField && ident->name != "this" && !isTypeName) {
                const TypeID rhsType = checkExpr(*expr.right, kErrorType);
                TypeID varType = kErrorType;
                if (rhsType == kNoneType || rhsType == kNullType) {
                    reportError("Cannot infer type of '" + std::string(ident->name) +
                                "' from '" + ctx_.types.get(rhsType).name + "'", span);
                } else {
                    varType = ctx_.types.materialize(rhsType);
                }

                const auto clsColor = effectiveClassColor(varType);
                MemoryColor color = MemoryColor::Safe;
                if (ctx_.types.isValueType(varType) || isHandleType(varType)) {
                    color = MemoryColor::Value;
                } else if (arenaDepth_ > 0) {
                    color = MemoryColor::Arena;
                } else if (clsColor) {
                    color = *clsColor;
                } else if (currentMethod_ && currentMethod_->isNoGc) {
                    color = MemoryColor::Scoped;
                }

                if (clsColor == MemoryColor::Scoped && color == MemoryColor::Safe) {
                    reportError("Cannot declare 'safe' (GC) variable '" + std::string(ident->name) +
                                "' of 'scoped class' type '" + ctx_.types.get(varType).name + "'", span);
                }
                if (clsColor == MemoryColor::Manual && color == MemoryColor::Safe) {
                    reportError("Cannot declare 'safe' (GC) variable '" + std::string(ident->name) +
                                "' of 'manual class' type '" + ctx_.types.get(varType).name + "'", span);
                }
                if (ctx_.props.noGcLint && currentMethod_ && currentMethod_->isNoGc && color == MemoryColor::Safe) {
                    reportWarning("Declaring 'safe' (GC) variable '" + std::string(ident->name) +
                                  "' inside '*no-gc' method", span);
                }

                if (ctx_.types.get(rhsType).kind == TypeKind::Exceptional &&
                    ctx_.types.get(varType).kind != TypeKind::Exceptional) {
                    markExceptionalHandled(*expr.right);
                }
                validateAndTransferOwnership(color, *expr.right, rhsType, expr.right->span);

                uint32_t initPhase = 0;
                const TypeInfo& vInfo = ctx_.types.get(varType);
                if (vInfo.kind == TypeKind::Phased) initPhase = vInfo.phaseMask;
                else if (const ClassSymbol* vCls = findClassByType(varType); vCls && !vCls->phases.empty()) initPhase = 1u;

                LocalSymbol* localSym = declareLocal(LocalSymbol{
                    .name = ident->name,
                    .type = varType,
                    .color = color,
                    .isLock = false,
                    .isParam = false,
                    .arenaDepth = arenaDepth_,
                    .currentPhaseMask = initPhase,
                    .slotIndex = nextSlot_++,
                    .declSpan = expr.left->span
                });
                if (localSym && isCheckRequiredType(varType)) {
                    localSym->isCheckRequired = true;
                }
                ctx_.implicitVarDecls[expr.left.get()] = true;
                ctx_.exprTypes[expr.left.get()] = varType;
                return varType;
            }

            if (local) {
                if (local->isLock) {
                    reportError("Cannot assign to 'lock' variable '" + std::string(local->name) + "'", span, local->declSpan, "declared as 'lock' here");
                }
                const TypeID rhsType = checkExpr(*expr.right, local->type);
                if (!isAssignableWithHierarchy(local->type, rhsType)) {
                    reportError("Cannot assign '" + ctx_.types.get(rhsType).name +
                                "' to '" + ctx_.types.get(local->type).name + "'", span);
                } else {
                    if (const TypeInfo& lt = ctx_.types.get(ctx_.types.unwrapExact(local->type));
                        lt.kind == TypeKind::BitInt && lt.bitWidth > 0 && lt.bitWidth <= 64u) {
                        if (const auto cv = evalConstIntExpr(*expr.right)) {
                            const uint8_t w = lt.bitWidth;
                            if (lt.isSigned) {
                                const int64_t minV = (w == 64u) ? std::numeric_limits<int64_t>::min() : -(int64_t(1) << (w - 1u));
                                const int64_t maxV = (w == 64u) ? std::numeric_limits<int64_t>::max() : ((int64_t(1) << (w - 1u)) - 1);
                                if (*cv < minV || *cv > maxV) {
                                    reportError("Constant " + std::to_string(*cv) + " is out of range for '" + lt.name +
                                                "' (allowed: " + std::to_string(minV) + ".." + std::to_string(maxV) + ")",
                                                expr.right->span);
                                }
                            } else {
                                const uint64_t maxV = (w == 64u) ? std::numeric_limits<uint64_t>::max() : ((uint64_t(1) << w) - 1u);
                                if (*cv < 0 || static_cast<uint64_t>(*cv) > maxV) {
                                    reportError("Constant " + std::to_string(*cv) + " is out of range for '" + lt.name +
                                                "' (allowed: 0.." + std::to_string(maxV) + ")",
                                                expr.right->span);
                                }
                            }
                        }
                    }
                    const bool isCopyRhs = std::holds_alternative<frontend::CopyExpr>(expr.right->node);
                    const bool isNewRhs = std::holds_alternative<frontend::NewExpr>(expr.right->node) ||
                        (std::holds_alternative<frontend::CallExpr>(expr.right->node) &&
                         std::holds_alternative<frontend::NewExpr>(std::get<frontend::CallExpr>(expr.right->node).callee->node));
                    uint32_t rhsArenaDepth = isNewRhs ? arenaDepth_ : 0;
                    LocalSymbol* rhsLocal = nullptr;
                    if (const auto* rhsId = std::get_if<frontend::IdentExpr>(&expr.right->node)) {
                        rhsLocal = resolveLocal(rhsId->name);
                        if (rhsLocal && rhsLocal->color == MemoryColor::Arena) {
                            rhsArenaDepth = rhsLocal->arenaDepth;
                        }
                    }
                    if (!isCopyRhs && !ctx_.types.isValueType(rhsType) && rhsArenaDepth > local->arenaDepth) {
                        if (local->color == MemoryColor::Safe) {
                            reportError("Cannot escape arena-allocated object into outer 'safe' variable '" +
                                        std::string(local->name) + "' without explicit 'copy'", span);
                        } else if (local->color == MemoryColor::Scoped || local->color == MemoryColor::Manual) {
                            ctx_.arenaEscapeMoves.insert(expr.right.get());
                            if (rhsLocal) {
                                rhsLocal->isMoved = true;
                                invalidateBoolFactsFor(rhsLocal->name);
                            }
                        }
                    } else {
                        validateAndTransferOwnership(local->color, *expr.right, rhsType, expr.right->span);
                    }
                    if (ctx_.types.get(local->type).kind == TypeKind::Exceptional) {
                        local->isChecked = (ctx_.types.get(rhsType).kind != TypeKind::Exceptional);
                    }
                    local->isMoved = false;
                    local->isDeleted = false;
                    invalidateBoolFactsFor(local->name);
                }
                ctx_.exprTypes[expr.left.get()] = local->type;
                return local->type;
            }
        }

        if (const auto* idxExpr = std::get_if<frontend::IndexExpr>(&expr.left->node)) {
            const TypeID objType = checkExpr(*idxExpr->object);
            const TypeID idxType = checkExpr(*idxExpr->index);
            const bool isUserObj = !ctx_.types.isNumeric(objType) && objType != kStringType &&
                                   objType != kBoolType && objType != kNoneType &&
                                   objType != kNullType && objType != kErrorType;
            if (isUserObj) {
                const auto cands = collectMethodCandidates(objType, "$op_index_set", std::nullopt);
                if (!cands.empty()) {
                    TypeID expectedVal = kErrorType;
                    for (const MethodSig* cand : cands) {
                        if (cand->params.size() == 2) {
                            const TypeID p0 = substituteSelf(cand->params[0].type, objType);
                            if (isAssignableWithHierarchy(p0, idxType)) {
                                expectedVal = substituteSelf(cand->params[1].type, objType);
                                break;
                            }
                        }
                    }
                    const TypeID rhsType = checkExpr(*expr.right, expectedVal);
                    for (const MethodSig* cand : cands) {
                        if (cand->params.size() == 2) {
                            const TypeID p0 = substituteSelf(cand->params[0].type, objType);
                            const TypeID p1 = substituteSelf(cand->params[1].type, objType);
                            if (isAssignableWithHierarchy(p0, idxType) &&
                                isAssignableWithHierarchy(p1, rhsType)) {
                                ctx_.resolvedCalls[&exprNode] = cand;
                                return substituteSelf(cand->returnType, objType);
                            }
                        }
                    }
                    reportError("No overload of 'operator[]=' on '" + ctx_.types.get(objType).name +
                                "' matches index '" + ctx_.types.get(idxType).name +
                                "' and value '" + ctx_.types.get(rhsType).name + "'", span);
                    return kErrorType;
                }
            }
        }

        TypeID lhsType = checkExpr(*expr.left);
        if (const auto* id = std::get_if<frontend::IdentExpr>(&expr.left->node); id && currentClass_) {
            if (const FieldSig* f = findFieldInHierarchy(currentClass_->typeId, id->name)) {
                lhsType = f->type;
                ctx_.exprTypes[expr.left.get()] = f->type;
                invalidateBoolFactsFor(id->name);
            }
        }
        const TypeID rhsType = checkExpr(*expr.right, lhsType);
        const bool inCtor = currentMethod_ && currentMethod_->decl && currentMethod_->decl->isConstructor;
        if (isLockTarget(*expr.left) && !inCtor) reportError("Cannot assign to 'lock' target", span);
        if (!isAssignableWithHierarchy(lhsType, rhsType)) {
            reportError("Cannot assign '" + ctx_.types.get(rhsType).name +
                        "' to '" + ctx_.types.get(lhsType).name + "'", span);
        } else if (const TypeInfo& lt = ctx_.types.get(ctx_.types.unwrapExact(lhsType));
                   lt.kind == TypeKind::BitInt && lt.bitWidth > 0 && lt.bitWidth <= 64u) {
            if (const auto cv = evalConstIntExpr(*expr.right)) {
                const uint8_t w = lt.bitWidth;
                if (lt.isSigned) {
                    const int64_t minV = (w == 64u) ? std::numeric_limits<int64_t>::min() : -(int64_t(1) << (w - 1u));
                    const int64_t maxV = (w == 64u) ? std::numeric_limits<int64_t>::max() : ((int64_t(1) << (w - 1u)) - 1);
                    if (*cv < minV || *cv > maxV) {
                        reportError("Constant " + std::to_string(*cv) + " is out of range for '" + lt.name +
                                    "' (allowed: " + std::to_string(minV) + ".." + std::to_string(maxV) + ")",
                                    expr.right->span);
                    }
                } else {
                    const uint64_t maxV = (w == 64u) ? std::numeric_limits<uint64_t>::max() : ((uint64_t(1) << w) - 1u);
                    if (*cv < 0 || static_cast<uint64_t>(*cv) > maxV) {
                        reportError("Constant " + std::to_string(*cv) + " is out of range for '" + lt.name +
                                    "' (allowed: 0.." + std::to_string(maxV) + ")",
                                    expr.right->span);
                    }
                }
            }
        }
        return lhsType;
    }

    if (expr.op == TokenKind::QuestionQuestion) {
        const TypeID lhsType = checkExpr(*expr.left);
        if (lhsType == kErrorType) return kErrorType;
        const TypeInfo& lhsInfo = ctx_.types.get(lhsType);
        const bool isNullOrEx = (lhsInfo.kind == TypeKind::Nullable || lhsInfo.kind == TypeKind::Exceptional);
        const TypeID expectedRhs = isNullOrEx ? lhsInfo.inner : lhsType;
        const TypeID rhsType = checkExpr(*expr.right, expectedRhs);
        if (rhsType == kErrorType) return kErrorType;

        if (!isNullOrEx) {
            reportWarning("Left operand of '?\?' is not nullable or exceptional", expr.left->span);
            return lhsType;
        }
        if (lhsInfo.kind == TypeKind::Exceptional) {
            markExceptionalHandled(*expr.left);
            if (!isAssignableWithHierarchy(lhsInfo.inner, rhsType)) {
                reportError("Fallback of '?\?' expects '" + ctx_.types.get(lhsInfo.inner).name +
                            "', got '" + ctx_.types.get(rhsType).name + "'", expr.right->span);
                return kErrorType;
            }
            return lhsInfo.inner;
        }
        if (!isAssignableWithHierarchy(lhsInfo.inner, rhsType) &&
            !isAssignableWithHierarchy(lhsType, rhsType)) {
            reportError("Fallback of '?\?' expects '" + ctx_.types.get(lhsInfo.inner).name +
                        "', got '" + ctx_.types.get(rhsType).name + "'", expr.right->span);
            return kErrorType;
        }
        return (ctx_.types.get(rhsType).kind == TypeKind::Nullable || rhsType == kNullType)
            ? lhsType
            : lhsInfo.inner;
    }

    if (expr.op == TokenKind::AndAnd || expr.op == TokenKind::OrOr) {
        TypeID lhsType = checkExpr(*expr.left, kBoolType);
        TypeID rhsType = checkExpr(*expr.right, kBoolType);
        if (lhsType == kErrorType || rhsType == kErrorType) return kErrorType;
        if (ctx_.types.get(lhsType).kind == TypeKind::Exceptional) {
            warnIfUncheckedExceptional(*expr.left, expr.left->span);
            markExceptionalHandled(*expr.left);
            lhsType = ctx_.types.get(lhsType).inner;
        }
        if (ctx_.types.get(rhsType).kind == TypeKind::Exceptional) {
            warnIfUncheckedExceptional(*expr.right, expr.right->span);
            markExceptionalHandled(*expr.right);
            rhsType = ctx_.types.get(rhsType).inner;
        }
        if (lhsType != kBoolType || rhsType != kBoolType) {
            reportError("Logical operator requires 'bool' operands", span);
            return kErrorType;
        }
        return kBoolType;
    }

    TypeID lhsType = checkExpr(*expr.left);
    TypeID rhsType = checkExpr(*expr.right);
    if (lhsType == kErrorType || rhsType == kErrorType) return kErrorType;

    if (!isCompoundAssign(expr.op)) {
        if (ctx_.types.get(lhsType).kind == TypeKind::Exceptional) {
            warnIfUncheckedExceptional(*expr.left, expr.left->span);
            markExceptionalHandled(*expr.left);
            lhsType = ctx_.types.get(lhsType).inner;
        }
        if (ctx_.types.get(rhsType).kind == TypeKind::Exceptional) {
            warnIfUncheckedExceptional(*expr.right, expr.right->span);
            markExceptionalHandled(*expr.right);
            rhsType = ctx_.types.get(rhsType).inner;
        }
    }

    if (isCompoundAssign(expr.op)) {
        if (isLockTarget(*expr.left)) reportError("Cannot modify 'lock' target", span);
        if (expr.op == TokenKind::PlusEq && lhsType == kStringType) {
            if (rhsType == kNoneType) {
                reportError("Cannot concatenate 'none' with 'string'", span);
                return kErrorType;
            }
            return kStringType;
        }
        if (expr.op == TokenKind::QuestionEq) {
            if (!isAssignableWithHierarchy(lhsType, rhsType)) {
                reportError("Cannot assign '" + ctx_.types.get(rhsType).name +
                            "' to '" + ctx_.types.get(lhsType).name + "' with '?='", span);
            }
            return lhsType;
        }
        const TypeID common = ctx_.types.commonNumericType(lhsType, rhsType);
        if (common == kErrorType) {
            std::string_view opName;
            switch (expr.op) {
                case TokenKind::PlusEq:    opName = "$op_add"; break;
                case TokenKind::MinusEq:   opName = "$op_sub"; break;
                case TokenKind::StarEq:    opName = "$op_mul"; break;
                case TokenKind::SlashEq:   opName = "$op_div"; break;
                case TokenKind::PercentEq: opName = "$op_mod"; break;
                case TokenKind::ShlEq:     opName = "$op_shl"; break;
                case TokenKind::ShrEq:     opName = "$op_shr"; break;
                default: break;
            }
            if (!opName.empty()) {
                const auto cands = collectMethodCandidates(lhsType, opName, std::nullopt);
                for (const MethodSig* cand : cands) {
                    if (cand->params.size() == 1) {
                        const TypeID pType = substituteSelf(cand->params[0].type, lhsType);
                        const TypeID rType = substituteSelf(cand->returnType, lhsType);
                        if (isAssignableWithHierarchy(pType, rhsType) &&
                            isAssignableWithHierarchy(lhsType, rType)) {
                            ctx_.resolvedCalls[&exprNode] = cand;
                            return lhsType;
                        }
                    }
                }
            }
            if (expr.op == TokenKind::ShlEq || expr.op == TokenKind::ShrEq) {
                reportError("Bitwise shift assignment requires matching integer types", span);
                return kErrorType;
            }
            reportError("Compound assignment cannot mix '" + ctx_.types.get(lhsType).name +
                        "' and '" + ctx_.types.get(rhsType).name + "' (use explicit 'as')", span);
            return kErrorType;
        }
        if (expr.op == TokenKind::ShlEq || expr.op == TokenKind::ShrEq) {
            if (!ctx_.types.isInteger(common)) {
                reportError("Bitwise shift assignment requires matching integer types", span);
                return kErrorType;
            }
        }
        return lhsType;
    }

    {
        std::string_view opName;
        switch (expr.op) {
            case TokenKind::Plus:      opName = "$op_add"; break;
            case TokenKind::Minus:     opName = "$op_sub"; break;
            case TokenKind::Star:      opName = "$op_mul"; break;
            case TokenKind::Slash:     opName = "$op_div"; break;
            case TokenKind::Percent:   opName = "$op_mod"; break;
            case TokenKind::Power:     opName = "$op_pow"; break;
            case TokenKind::EqEq:      opName = "$op_eq"; break;
            case TokenKind::BangEq:    opName = "$op_ne"; break;
            case TokenKind::Less:      opName = "$op_lt"; break;
            case TokenKind::LessEq:    opName = "$op_le"; break;
            case TokenKind::Greater:   opName = "$op_gt"; break;
            case TokenKind::GreaterEq: opName = "$op_ge"; break;
            case TokenKind::Amp:       opName = "$op_bitand"; break;
            case TokenKind::Pipe:      opName = "$op_bitor"; break;
            case TokenKind::Shl:       opName = "$op_shl"; break;
            case TokenKind::Shr:       opName = "$op_shr"; break;
            default: break;
        }
        const bool isUserLhs = !ctx_.types.isNumeric(lhsType) && lhsType != kStringType &&
                               lhsType != kBoolType && lhsType != kNoneType &&
                               lhsType != kNullType && lhsType != kErrorType;
        if (!opName.empty() && isUserLhs) {
            const auto cands = collectMethodCandidates(lhsType, opName, std::nullopt);
            for (const MethodSig* cand : cands) {
                if (cand->params.size() == 1) {
                    const TypeID pType = substituteSelf(cand->params[0].type, lhsType);
                    if (isAssignableWithHierarchy(pType, rhsType)) {
                        ctx_.resolvedCalls[&exprNode] = cand;
                        return substituteSelf(cand->returnType, lhsType);
                    }
                }
            }
        }
    }

    switch (expr.op) {
        case TokenKind::EqEq:
        case TokenKind::BangEq:
            if (!isAssignableWithHierarchy(lhsType, rhsType) &&
                !isAssignableWithHierarchy(rhsType, lhsType) &&
                ctx_.types.commonNumericType(lhsType, rhsType) == kErrorType) {
                reportError("Cannot compare '" + ctx_.types.get(lhsType).name +
                            "' with '" + ctx_.types.get(rhsType).name + "'", span);
                return kErrorType;
            }
            return kBoolType;
        case TokenKind::Less:
        case TokenKind::LessEq:
        case TokenKind::Greater:
        case TokenKind::GreaterEq:
            if (lhsType == kStringType && rhsType == kStringType) {
                return kBoolType;
            }
            if (ctx_.types.commonNumericType(lhsType, rhsType) == kErrorType) {
                reportError("Ordering comparison cannot mix '" + ctx_.types.get(lhsType).name +
                            "' and '" + ctx_.types.get(rhsType).name + "' (use explicit 'as')", span);
                return kErrorType;
            }
            return kBoolType;
        case TokenKind::Plus:
            if (lhsType == kStringType || rhsType == kStringType) {
                if (lhsType == kNoneType || rhsType == kNoneType) {
                    reportError("Cannot concatenate 'none' with 'string'", span);
                    return kErrorType;
                }
                return kStringType;
            }
            if (const TypeID common = ctx_.types.commonNumericType(lhsType, rhsType); common != kErrorType) {
                return common;
            }
            reportError("Operator '+' cannot be applied to '" + ctx_.types.get(lhsType).name +
                        "' and '" + ctx_.types.get(rhsType).name + "' (use explicit 'as')", span);
            return kErrorType;
        case TokenKind::Minus:
        case TokenKind::Star:
        case TokenKind::Slash:
        case TokenKind::Percent:
        case TokenKind::Power: {
            const TypeID common = ctx_.types.commonNumericType(lhsType, rhsType);
            if (common == kErrorType) {
                reportError("Arithmetic operator cannot mix '" + ctx_.types.get(lhsType).name +
                            "' and '" + ctx_.types.get(rhsType).name + "' (use explicit 'as')", span);
                return kErrorType;
            }
            if (expr.op == TokenKind::Power && ctx_.types.isInteger(common) && isNegativeIntLiteral(*expr.right)) {
                reportError("Negative exponent is not allowed for integer power; cast base to 'double' with 'as double'", span);
                return kErrorType;
            }
            return common;
        }
        case TokenKind::Amp:
        case TokenKind::Pipe:
        case TokenKind::Shl:
        case TokenKind::Shr: {
            const TypeID common = ctx_.types.commonNumericType(lhsType, rhsType);
            if (common == kErrorType || !ctx_.types.isInteger(common)) {
                reportError("Bitwise operator requires matching integer types", span);
                return kErrorType;
            }
            return common;
        }
        default:
            reportError("Unsupported binary operator", span);
            return kErrorType;
    }
}

TypeID TypeChecker::checkTernaryExpr(const frontend::TernaryExpr& expr, core::Span span, TypeID expectedType) {
    const TypeID condType = checkExpr(*expr.condition, kBoolType);
    if (condType != kErrorType && condType != kBoolType) {
        reportError("Ternary condition must be 'bool'", expr.condition->span);
    }
    const TypeID t1 = checkExpr(*expr.thenExpr, expectedType);
    const TypeID t2 = checkExpr(*expr.elseExpr, expectedType);
    if (t1 == kErrorType || t2 == kErrorType) return kErrorType;

    if (const TypeID common = ctx_.types.commonNumericType(t1, t2); common != kErrorType) return common;
    if (isAssignableWithHierarchy(t1, t2)) return t1;
    if (isAssignableWithHierarchy(t2, t1)) return t2;

    reportError("Incompatible ternary branch types '" + ctx_.types.get(t1).name +
                "' and '" + ctx_.types.get(t2).name + "'", span);
    return kErrorType;
}

TypeID TypeChecker::checkMemberExpr(const frontend::Expr& exprNode,
                                    const frontend::MemberExpr& expr,
                                    TypeID expectedType) {
    const TypeID objType = checkExpr(*expr.object);
    if (objType == kErrorType) return kErrorType;

    TypeID lookupType = objType;
    TypeID baseObjType = ctx_.types.unwrapExact(objType);
    if (ctx_.types.get(baseObjType).kind == TypeKind::NonNull) {
        baseObjType = ctx_.types.get(baseObjType).inner;
    }
    const TypeInfo& info = ctx_.types.get(baseObjType);
    if (info.kind == TypeKind::Nullable) {
        if (!expr.isNullSafe) {
            if (expr.member == "hashCode") {
                return kLongType;
            }
            if (expr.member == "toString") {
                return kStringType;
            }
            reportError("Cannot access member '" + std::string(expr.member) +
                        "' on nullable type '" + info.name + "' without '?'", exprNode.span);
            return kErrorType;
        }
        lookupType = info.inner;
    }

    if (info.kind == TypeKind::NonNull) {
        lookupType = info.inner;
    }

    if (expr.member == "toBytes") {
        if (const ClassSymbol* pCls = findClassByType(lookupType); pCls && pCls->isPacked) {
            return ctx_.types.getOrCreateArray(kUbyteType);
        }
    }

    bool isLazyReceiver = false;
    if (ctx_.types.get(lookupType).kind == TypeKind::Lazy) {
        const TypeID innerT = ctx_.types.get(lookupType).inner;
        if (expr.member == "invoke") return innerT;
        if (expr.member == "suppress") return kNoneType;
        isLazyReceiver = true;
        lookupType = innerT;
    }

    if (ctx_.types.get(lookupType).kind == TypeKind::Exceptional) {
        const TypeID innerT = ctx_.types.get(lookupType).inner;
        if (expr.member == "hasException") {
            if (const auto* id = std::get_if<frontend::IdentExpr>(&expr.object->node)) {
                if (LocalSymbol* sym = resolveLocal(id->name)) sym->hasExceptionTested = true;
            }
            return kBoolType;
        }
        if (expr.member == "exception") {
            markExceptionalHandled(*expr.object);
            if (expectedType == kBoolType) return kBoolType;
            const TypeID exTid = resolveNamedType("Exception", exprNode.span);
            return ctx_.types.getOrCreateNullable(exTid != kErrorType ? exTid : kAnyType);
        }
        if (expr.member == "suppress") {
            markExceptionalHandled(*expr.object);
            return kNoneType;
        }
        warnIfUncheckedExceptional(*expr.object, exprNode.span);
        markExceptionalHandled(*expr.object);
        lookupType = innerT;
    }

    if (ctx_.types.get(lookupType).kind == TypeKind::Union) {
        const auto& uElems = ctx_.types.get(lookupType).elements;
        const MethodSig* firstSig = nullptr;
        bool allHave = !uElems.empty();
        for (const TypeID ue : uElems) {
            const auto cands = collectMethodCandidates(ue, expr.member, std::nullopt);
            const MethodSig* zeroArg = nullptr;
            for (const MethodSig* c : cands) {
                if (c->params.empty()) { zeroArg = c; break; }
            }
            if (!zeroArg) { allHave = false; break; }
            if (!firstSig) firstSig = zeroArg;
            else if (firstSig->returnType != zeroArg->returnType) { allHave = false; break; }
        }
        if (allHave && firstSig) {
            ctx_.resolvedCalls[&exprNode] = firstSig;
            return firstSig->returnType;
        }
        reportError("Member '" + std::string(expr.member) + "' is not common to all members of union '" +
                    ctx_.types.get(lookupType).name + "'; narrow with 'as' or 'when' first", exprNode.span);
        return kErrorType;
    }

    if (expr.member == "len" &&
        (ctx_.types.get(lookupType).kind == TypeKind::Array ||
         ctx_.types.get(ctx_.types.unwrapExact(lookupType)).kind == TypeKind::BitInt ||
         lookupType == kStringType)) {
        return expr.isNullSafe ? ctx_.types.getOrCreateNullable(kIntType) : kIntType;
    }
    if ((expr.member == "capitalize" || expr.member == "trim" || expr.member == "strip" ||
         expr.member == "toLowerCase" || expr.member == "toUpperCase") && lookupType == kStringType) {
        return expr.isNullSafe ? ctx_.types.getOrCreateNullable(kStringType) : kStringType;
    }
    if ((expr.member == "isEmpty" || expr.member == "isBlank") && lookupType == kStringType) {
        return expr.isNullSafe ? ctx_.types.getOrCreateNullable(kBoolType) : kBoolType;
    }
    if (expr.member == "hashCode" && collectMethodCandidates(lookupType, "hashCode", std::nullopt).empty()) {
        return expr.isNullSafe ? ctx_.types.getOrCreateNullable(kLongType) : kLongType;
    }
    if (expr.member == "toString" && collectMethodCandidates(lookupType, "toString", std::nullopt).empty()) {
        return expr.isNullSafe ? ctx_.types.getOrCreateNullable(kStringType) : kStringType;
    }
    if (const auto& lkInfo = ctx_.types.get(lookupType);
        lkInfo.kind == TypeKind::Channel || lkInfo.kind == TypeKind::Shared ||
        lkInfo.kind == TypeKind::Incoming || lkInfo.kind == TypeKind::RawPointer) {
        static const std::vector<frontend::CallArg> kNoArgs;
        static const std::vector<TypeID> kNoArgTypes;
        if (auto ret = checkConcurrencyMethod(lookupType, expr.member, kNoArgs, kNoArgTypes, exprNode.span)) {
            return (expr.isNullSafe && *ret != kErrorType && *ret != kNoneType)
                ? ctx_.types.getOrCreateNullable(*ret)
                : *ret;
        }
        reportError("Unknown member '" + std::string(expr.member) + "' on type '" +
                    lkInfo.name + "'", exprNode.span);
        return kErrorType;
    }

    if (const TypeID baseCand = resolveNamedType(expr.member, exprNode.span);
        baseCand != kErrorType && baseCand != lookupType && isSubtypeOf(lookupType, baseCand)) {
        ctx_.qualifiedBaseMember[&expr] = baseCand;
        return baseCand;
    }

    if (forceMethodLookupDepth_ == 0) {
        if (const FieldSig* field = findFieldInHierarchy(lookupType, expr.member)) {
            const ClassSymbol* ownerCls = findClassByType(field->ownerTypeId != kErrorType ? field->ownerTypeId : lookupType);
            const bool isFieldInaccessible =
                (field->accessModifier == "private" && (!currentClass_ || !ownerCls || currentClass_->typeId != ownerCls->typeId));
            const bool hasMethodFallback = isFieldInaccessible &&
                !collectMethodCandidates(lookupType, expr.member, std::nullopt).empty();
            if (!hasMethodFallback) {
                checkMemberVisibility(field->ownerTypeId != kErrorType ? field->ownerTypeId : lookupType,
                                      (ownerCls && ownerCls->decl) ? ownerCls->decl->name : std::string_view(ctx_.types.get(lookupType).name),
                                      field->accessModifier, expr.member, exprNode.span);
                const TypeID fType = substituteSelf(field->type, lookupType);
                return expr.isNullSafe ? ctx_.types.getOrCreateNullable(fType) : fType;
            }
        }
    }

    if (const auto* innerMem = std::get_if<frontend::MemberExpr>(&expr.object->node)) {
        if (ctx_.qualifiedBaseMember.contains(innerMem)) {
            const TypeID outerObjType = ctx_.exprTypes[innerMem->object.get()];
            if (const ClassSymbol* outerCls = findClassByType(outerObjType)) {
                for (const auto& m : outerCls->methods) {
                    if (m.overrideQualifier && *m.overrideQualifier == innerMem->member &&
                        m.name == expr.member && m.params.empty()) {
                        ctx_.resolvedCalls[&exprNode] = &m;
                        return substituteSelf(m.returnType, outerObjType);
                    }
                }
            }
        }
    }
    if (expectedType != kErrorType) {
        if (const TypeID mrT = tryResolveMethodRef(exprNode, lookupType, expr.member, expectedType, true, true, false);
            mrT != kErrorType) {
            return mrT;
        }
    }
    if (!collectMethodCandidates(lookupType, expr.member, std::nullopt).empty()) {
        if (expr.member == "throw" || expr.member == "print" || expr.member == "suppress" ||
            expr.member == "hasException" || expr.member == "exception") {
            markCheckedInExpr(*expr.object);
        }
        if (expr.member == "throw" && isCheckRequiredType(lookupType)) {
            const bool returnsExceptional = currentMethod_ &&
                ctx_.types.get(currentMethod_->returnType).kind == TypeKind::Exceptional;
            if (tryDepth_ == 0 && !returnsExceptional) {
                reportError("Unhandled check-required exception '" + ctx_.types.get(lookupType).name +
                            "'; handle it in 'try' or return 'T~'", exprNode.span);
            }
        }
        static const std::vector<frontend::CallArg> kNoArgs;
        static const std::vector<TypeID> kNoArgTypes;
        if (isLazyReceiver && collectMethodCandidates(lookupType, expr.member, std::nullopt).empty()) {
            reportError("Unknown member '" + std::string(expr.member) + "' on 'Lazy<" +
                        ctx_.types.get(lookupType).name + ">' (Lazy methods: invoke, suppress)", exprNode.span);
            return kErrorType;
        }
        const TypeID ret = invokeMethodOnReceiver(&exprNode, lookupType, expr.member,
                                                  std::nullopt, kNoArgs, kNoArgTypes, expectedType, exprNode.span);
        if (const auto* recvId = std::get_if<frontend::IdentExpr>(&expr.object->node)) {
            if (LocalSymbol* recvSym = resolveLocal(recvId->name)) {
                if (const ClassSymbol* recvCls = findClassByType(lookupType); recvCls && !recvCls->phases.empty()) {
                    if (auto rit = ctx_.resolvedCalls.find(&exprNode); rit != ctx_.resolvedCalls.end() && rit->second) {
                        const MethodSig* m = rit->second;
                        if (m->requiredPhaseMask != 0xFFFFFFFFu && recvSym->currentPhaseMask != 0 &&
                            (recvSym->currentPhaseMask & ~m->requiredPhaseMask) != 0) {
                            reportError("Cannot call '" + std::string(m->name) + "' on '" + std::string(recvSym->name) +
                                        "' in phase @" + formatPhaseMask(*recvCls, recvSym->currentPhaseMask) +
                                        "; expected @" + formatPhaseMask(*recvCls, m->requiredPhaseMask), exprNode.span);
                        }
                        if (m->hasPhaseTransition) recvSym->currentPhaseMask = m->exitPhaseMask;
                    }
                }
            }
        }
        if (expr.isNullSafe && ret != kErrorType && ret != kNoneType) {
            return (ret == kBoolType && expectedType == kBoolType)
                ? kBoolType
                : ctx_.types.getOrCreateNullable(ret);
        }
        return ret;
    }

    reportError("Unknown member '" + std::string(expr.member) + "' on type '" +
                ctx_.types.get(lookupType).name + "'", exprNode.span);
    return kErrorType;
}

TypeID TypeChecker::checkIndexExpr(const frontend::Expr& exprNode, const frontend::IndexExpr& expr, core::Span span) {
    const TypeID objType = checkExpr(*expr.object);
    const TypeID idxType = checkExpr(*expr.index);

    if (objType == kErrorType) return kErrorType;
    const bool isUserObj = !ctx_.types.isNumeric(objType) && objType != kStringType &&
                           objType != kBoolType && objType != kNoneType && objType != kNullType;
    if (isUserObj) {
        const auto cands = collectMethodCandidates(objType, "$op_index", std::nullopt);
        for (const MethodSig* cand : cands) {
            if (cand->params.size() == 1) {
                const TypeID pType = substituteSelf(cand->params[0].type, objType);
                if (isAssignableWithHierarchy(pType, idxType)) {
                    ctx_.resolvedCalls[&exprNode] = cand;
                    return substituteSelf(cand->returnType, objType);
                }
            }
        }
    }

    if (idxType != kErrorType && !ctx_.types.isInteger(idxType)) {
        reportError("Index must be an integer type", expr.index->span);
    }

    TypeID baseObjType = ctx_.types.unwrapExact(objType);
    if (ctx_.types.get(baseObjType).kind == TypeKind::NonNull) {
        baseObjType = ctx_.types.get(baseObjType).inner;
    }
    const TypeInfo& info = ctx_.types.get(baseObjType);
    if (info.kind == TypeKind::Array) return info.inner;
    if (info.kind == TypeKind::BitInt) {
        if (const auto idx = evalConstIntExpr(*expr.index)) {
            if (*idx < 0 || *idx >= static_cast<int64_t>(info.bitWidth)) {
                reportError("Bit index " + std::to_string(*idx) + " out of bounds for '" + info.name +
                            "' (allowed: 0.." + std::to_string(info.bitWidth - 1u) + ")", expr.index->span);
                return kErrorType;
            }
        }
        return ctx_.types.getOrCreateBitInt(1, false);
    }
    if (info.kind == TypeKind::Tuple) {
        if (const auto* lit = std::get_if<frontend::LiteralExpr>(&expr.index->node);
            lit && lit->kind == frontend::TokenKind::IntLiteral) {
            size_t idx = 0;
            std::from_chars(lit->value.data(), lit->value.data() + lit->value.size(), idx);
            if (idx < info.elements.size()) return info.elements[idx];
            reportError("Tuple index " + std::to_string(idx) + " out of bounds for tuple of size " +
                        std::to_string(info.elements.size()), expr.index->span);
            return kErrorType;
        }
        reportError("Tuple index must be a compile-time integer literal", expr.index->span);
        return kErrorType;
    }

    reportError("Type '" + info.name + "' is not indexable", span);
    return kErrorType;
}

TypeID TypeChecker::checkCallExpr(const frontend::CallExpr& expr, core::Span span, TypeID expectedType) {
    const frontend::Expr* target = expr.callee.get();
    if (const auto* fun = std::get_if<frontend::FunExpr>(&target->node)) target = fun->target.get();

    std::optional<std::string_view> unifier;
    if (const auto* uni = std::get_if<frontend::UnifierExpr>(&target->node)) {
        unifier = uni->unifier;
        target = uni->target.get();
    }

    std::optional<TypeID> cachedMemObjType;
    const MethodSig* hintMethod = nullptr;
    TypeID hintFirstParam = kErrorType;
    auto pickHintMethod = [&](const std::vector<const MethodSig*>& cands) -> const MethodSig* {
        for (const MethodSig* c : cands) {
            if (c->params.size() == expr.args.size()) return c;
        }
        for (const MethodSig* c : cands) {
            if (expr.args.size() < c->params.size()) {
                bool restHaveDefaults = true;
                for (size_t pi = expr.args.size(); pi < c->params.size(); ++pi) {
                    const bool hasDef = c->params[pi].defaultValueExpr ||
                        (c->decl && pi < c->decl->params.size() && c->decl->params[pi].defaultValue);
                    if (!hasDef) { restHaveDefaults = false; break; }
                }
                if (restHaveDefaults) return c;
            }
        }
        return nullptr;
    };
    if (const auto* id = std::get_if<frontend::IdentExpr>(&target->node); id && currentClass_) {
        hintMethod = pickHintMethod(collectMethodCandidates(currentClass_->typeId, id->name, unifier));
    } else if (const auto* mem = std::get_if<frontend::MemberExpr>(&target->node)) {
        if (const auto* objId = std::get_if<frontend::IdentExpr>(&mem->object->node);
            objId && mem->member == "fromBytes") {
            if (auto pTid = ctx_.types.lookupByName(objId->name)) {
                if (const ClassSymbol* pCls = findClassByType(*pTid); pCls && pCls->isPacked) {
                    const TypeID ubyteArrT = ctx_.types.getOrCreateArray(kUbyteType);
                    if (expr.args.size() != 1) {
                        reportError("'" + std::string(objId->name) + ".fromBytes' expects 1 ubyte[] argument", span);
                    } else {
                        const TypeID aT = checkExpr(*expr.args[0].value, ubyteArrT);
                        if (!isAssignableWithHierarchy(ubyteArrT, aT)) {
                            reportError("'" + std::string(objId->name) + ".fromBytes' expects 'ubyte[]', got '" +
                                        ctx_.types.get(aT).name + "'", expr.args[0].span);
                        }
                    }
                    return pCls->typeId;
                }
            }
        }
        if (const auto* objId = std::get_if<frontend::IdentExpr>(&mem->object->node); objId && objId->name == "Incoming") {
            const std::string_view sm = mem->member;
            if (sm == "completed" || sm == "failed" || sm == "supplyAsync" || sm == "runAsync" || sm == "allOf" || sm == "anyOf") {
                std::vector<TypeID> sArgTypes;
                sArgTypes.reserve(expr.args.size());
                for (size_t i = 0; i < expr.args.size(); ++i) {
                    TypeID expParam = kErrorType;
                    if (i == 0 && sm == "completed" && ctx_.types.get(expectedType).kind == TypeKind::Incoming) {
                        expParam = ctx_.types.get(expectedType).inner;
                    }
                    if (i == 0 && sm == "supplyAsync") {
                        TypeID retT = kIntType;
                        if (ctx_.types.get(expectedType).kind == TypeKind::Incoming) {
                            retT = ctx_.types.get(expectedType).inner;
                        }
                        if (auto supTid = ctx_.types.lookupByFqn("kinet.core.Supplier")) {
                            if (const ClassSymbol* supSym = findClassByType(*supTid)) {
                                expParam = instantiateGenericClass(supSym, {retT}, {}, span);
                            }
                        }
                    }
                    if (i == 0 && sm == "runAsync") {
                        if (auto actTid = ctx_.types.lookupByFqn("kinet.core.Action")) {
                            expParam = *actTid;
                        }
                    }
                    sArgTypes.push_back(checkExpr(*expr.args[i].value, expParam));
                }
                if (sm == "completed") {
                    if (expr.args.size() != 1) {
                        reportError("'Incoming.completed' expects 1 argument", span);
                        return ctx_.types.getOrCreateIncoming(kAnyType);
                    }
                    TypeID elemT = sArgTypes[0];
                    if (ctx_.types.get(expectedType).kind == TypeKind::Incoming) {
                        elemT = ctx_.types.get(expectedType).inner;
                    } else if (elemT == kUntypedIntType) {
                        elemT = kIntType;
                    } else if (elemT == kUntypedFloatType) {
                        elemT = kDoubleType;
                    }
                    return ctx_.types.getOrCreateIncoming(elemT);
                }
                if (sm == "failed") {
                    if (expr.args.size() != 1 || sArgTypes[0] != kStringType) {
                        reportError("'Incoming.failed' expects 1 string error message", span);
                    }
                    TypeID innerT = kAnyType;
                    if (ctx_.types.get(expectedType).kind == TypeKind::Incoming) {
                        innerT = ctx_.types.get(expectedType).inner;
                    }
                    return ctx_.types.getOrCreateIncoming(innerT);
                }
                if (sm == "supplyAsync") {
                    if (expr.args.empty() || expr.args.size() > 2) {
                        reportError("'Incoming.supplyAsync' expects 1 or 2 arguments (supplier[, pool])", span);
                        return ctx_.types.getOrCreateIncoming(kAnyType);
                    }
                    TypeID retInner = kAnyType;
                    if (ctx_.types.get(expectedType).kind == TypeKind::Incoming) {
                        retInner = ctx_.types.get(expectedType).inner;
                    } else if (const ClassSymbol* sCls = findClassByType(sArgTypes[0])) {
                        for (const auto& m : sCls->methods) {
                            if (m.name == "get") { retInner = m.returnType; break; }
                        }
                    }
                    return ctx_.types.getOrCreateIncoming(retInner);
                }
                if (sm == "runAsync") {
                    if (expr.args.empty() || expr.args.size() > 2) {
                        reportError("'Incoming.runAsync' expects 1 or 2 arguments (action[, pool])", span);
                    }
                    return ctx_.types.getOrCreateIncoming(kNoneType);
                }
                if (sm == "allOf") {
                    return ctx_.types.getOrCreateIncoming(kNoneType);
                }
                if (sm == "anyOf") {
                    TypeID innerT = kAnyType;
                    if (!sArgTypes.empty()) {
                        const TypeInfo& fi = ctx_.types.get(sArgTypes[0]);
                        if (fi.kind == TypeKind::Incoming) innerT = fi.inner;
                        else if (fi.kind == TypeKind::Array && ctx_.types.get(fi.inner).kind == TypeKind::Incoming) {
                            innerT = ctx_.types.get(fi.inner).inner;
                        }
                    }
                    return ctx_.types.getOrCreateIncoming(innerT);
                }
            }
        }
        const TypeID ot = checkExpr(*mem->object);
        cachedMemObjType = ot;
        if (ot != kErrorType) {
            const TypeInfo& otInfo = ctx_.types.get(ot);
            const TypeID actualOt = ((otInfo.kind == TypeKind::Nullable && mem->isNullSafe) || otInfo.kind == TypeKind::NonNull) ? otInfo.inner : ot;
            const TypeInfo& actInfo = ctx_.types.get(actualOt);
            if (actInfo.kind == TypeKind::Channel && mem->member == "send") {
                hintFirstParam = actInfo.inner;
            } else if (actInfo.kind == TypeKind::Incoming && mem->member == "complete") {
                hintFirstParam = actInfo.inner;
            } else if (actInfo.kind == TypeKind::Incoming && mem->member == "then") {
                TypeID outInner = kAnyType;
                if (ctx_.types.get(expectedType).kind == TypeKind::Incoming) {
                    outInner = ctx_.types.get(expectedType).inner;
                }
                if (auto fnTid = ctx_.types.lookupByFqn("kinet.core.Function")) {
                    if (const ClassSymbol* fnSym = findClassByType(*fnTid)) {
                        hintFirstParam = instantiateGenericClass(fnSym, {actInfo.inner, outInner}, {}, span);
                    }
                }
            } else if (actInfo.kind == TypeKind::Incoming && mem->member == "thenCompose") {
                TypeID outInc = ctx_.types.getOrCreateIncoming(
                    ctx_.types.get(expectedType).kind == TypeKind::Incoming ? ctx_.types.get(expectedType).inner : kAnyType);
                if (auto fnTid = ctx_.types.lookupByFqn("kinet.core.Function")) {
                    if (const ClassSymbol* fnSym = findClassByType(*fnTid)) {
                        hintFirstParam = instantiateGenericClass(fnSym, {actInfo.inner, outInc}, {}, span);
                    }
                }
            } else if (actInfo.kind == TypeKind::Incoming && mem->member == "thenAccept") {
                if (auto cTid = ctx_.types.lookupByFqn("kinet.core.Consumer")) {
                    if (const ClassSymbol* cSym = findClassByType(*cTid)) {
                        hintFirstParam = instantiateGenericClass(cSym, {actInfo.inner}, {}, span);
                    }
                }
            } else if (actInfo.kind == TypeKind::Incoming && mem->member == "catchError") {
                if (auto fnTid = ctx_.types.lookupByFqn("kinet.core.Function")) {
                    if (const ClassSymbol* fnSym = findClassByType(*fnTid)) {
                        hintFirstParam = instantiateGenericClass(fnSym, {kStringType, actInfo.inner}, {}, span);
                    }
                }
            } else if (actInfo.kind == TypeKind::Incoming && mem->member == "whenComplete") {
                if (auto bcTid = ctx_.types.lookupByFqn("kinet.core.BiConsumer")) {
                    if (const ClassSymbol* bcSym = findClassByType(*bcTid)) {
                        hintFirstParam = instantiateGenericClass(bcSym, {actInfo.inner, kStringType}, {}, span);
                    }
                }
            } else if (actInfo.kind == TypeKind::Incoming && mem->member == "handle") {
                TypeID outInner = kAnyType;
                if (ctx_.types.get(expectedType).kind == TypeKind::Incoming) {
                    outInner = ctx_.types.get(expectedType).inner;
                }
                if (auto bfTid = ctx_.types.lookupByFqn("kinet.core.BiFunction")) {
                    if (const ClassSymbol* bfSym = findClassByType(*bfTid)) {
                        hintFirstParam = instantiateGenericClass(bfSym, {actInfo.inner, kStringType, outInner}, {}, span);
                    }
                }
            } else if (actInfo.kind == TypeKind::Incoming && (mem->member == "waitTimeout" || mem->member == "orTimeout")) {
                hintFirstParam = kLongType;
            } else if (actInfo.kind == TypeKind::Incoming && mem->member == "thenCombine" && expr.args.size() >= 2) {
                const TypeID otherT = checkExpr(*expr.args[0].value);
                const TypeID otherInner = (ctx_.types.get(otherT).kind == TypeKind::Incoming) ? ctx_.types.get(otherT).inner : kAnyType;
                TypeID outInner = kAnyType;
                if (ctx_.types.get(expectedType).kind == TypeKind::Incoming) {
                    outInner = ctx_.types.get(expectedType).inner;
                }
                std::vector<TypeID> argTypes;
                argTypes.reserve(expr.args.size());
                argTypes.push_back(otherT);
                TypeID biFnHint = kErrorType;
                if (auto bfTid = ctx_.types.lookupByFqn("kinet.core.BiFunction")) {
                    if (const ClassSymbol* bfSym = findClassByType(*bfTid)) {
                        biFnHint = instantiateGenericClass(bfSym, {actInfo.inner, otherInner, outInner}, {}, span);
                    }
                }
                argTypes.push_back(checkExpr(*expr.args[1].value, biFnHint));
                for (size_t i = 2; i < expr.args.size(); ++i) {
                    argTypes.push_back(checkExpr(*expr.args[i].value));
                }
                if (auto r = checkConcurrencyMethod(actualOt, mem->member, expr.args, argTypes, span)) {
                    return *r;
                }
            } else {
                hintMethod = pickHintMethod(collectMethodCandidates(ot, mem->member, unifier));
            }
        }
    } else if (const auto* nw = std::get_if<frontend::NewExpr>(&target->node)) {
        const TypeID nwType = resolveNewType(*nw, expectedType, span);
        if (nwType != kErrorType) {
            if (ctx_.types.get(nwType).kind == TypeKind::Shared) {
                hintFirstParam = ctx_.types.get(nwType).inner;
            } else {
                hintMethod = pickHintMethod(collectMethodCandidates(nwType, "constructor", nw->unifier));
            }
        }
    }

    std::vector<TypeID> argTypes;
    argTypes.reserve(expr.args.size());
    for (size_t i = 0; i < expr.args.size(); ++i) {
        TypeID expParam = kErrorType;
        if (i == 0 && hintFirstParam != kErrorType) {
            expParam = hintFirstParam;
        } else if (hintMethod && i < hintMethod->params.size()) {
            expParam = hintMethod->params[i].type;
        }
        argTypes.push_back(checkExpr(*expr.args[i].value, expParam));
    }

    if (const auto* mem = std::get_if<frontend::MemberExpr>(&target->node)) {
        const TypeID objType = cachedMemObjType.value_or(kErrorType);
        if (objType == kErrorType) return kErrorType;
        TypeID baseObjType = ctx_.types.unwrapExact(objType);
    if (ctx_.types.get(baseObjType).kind == TypeKind::NonNull) {
        baseObjType = ctx_.types.get(baseObjType).inner;
    }
        const TypeInfo& info = ctx_.types.get(baseObjType);
        const TypeID actualObj = ((info.kind == TypeKind::Nullable && mem->isNullSafe) || info.kind == TypeKind::NonNull || info.kind == TypeKind::Exceptional) ? info.inner : baseObjType;
        const TypeInfo& actInfo = ctx_.types.get(actualObj);
        if (actInfo.kind == TypeKind::Channel || actInfo.kind == TypeKind::Shared ||
            actInfo.kind == TypeKind::Incoming || actInfo.kind == TypeKind::RawPointer) {
            if (auto ret = checkConcurrencyMethod(actualObj, mem->member, expr.args, argTypes, span)) {
                return *ret;
            }
            reportError("Unknown method '" + std::string(mem->member) + "' on type '" + actInfo.name + "'", span);
            return kErrorType;
        }
        if (actualObj == kStringType) {
            auto wrapNull = [&](TypeID r) -> TypeID {
                return (info.kind == TypeKind::Nullable && mem->isNullSafe) ? ctx_.types.getOrCreateNullable(r) : r;
            };
            if (mem->member == "charAt" && argTypes.size() == 1 && isAssignableWithHierarchy(kIntType, argTypes[0])) {
                return wrapNull(kStringType);
            }
            if (mem->member == "charCodeAt" && argTypes.size() == 1 && isAssignableWithHierarchy(kIntType, argTypes[0])) {
                return wrapNull(kIntType);
            }
            if (mem->member == "substring" && (argTypes.size() == 1 || argTypes.size() == 2) &&
                isAssignableWithHierarchy(kIntType, argTypes[0]) && (argTypes.size() == 1 || isAssignableWithHierarchy(kIntType, argTypes[1]))) {
                return wrapNull(kStringType);
            }
            if ((mem->member == "indexOf" || mem->member == "lastIndexOf") && argTypes.size() == 1 && isAssignableWithHierarchy(kStringType, argTypes[0])) {
                return wrapNull(kIntType);
            }
            if ((mem->member == "startsWith" || mem->member == "endsWith" ||
                 mem->member == "contains" || mem->member == "equalsIgnoreCase") &&
                argTypes.size() == 1 && isAssignableWithHierarchy(kStringType, argTypes[0])) {
                return wrapNull(kBoolType);
            }
            if (mem->member == "replace" && argTypes.size() == 2 &&
                isAssignableWithHierarchy(kStringType, argTypes[0]) && isAssignableWithHierarchy(kStringType, argTypes[1])) {
                return wrapNull(kStringType);
            }
            if (mem->member == "repeat" && argTypes.size() == 1 && isAssignableWithHierarchy(kIntType, argTypes[0])) {
                return wrapNull(kStringType);
            }
            if (mem->member == "split" && argTypes.size() == 1 && isAssignableWithHierarchy(kStringType, argTypes[0])) {
                return wrapNull(ctx_.types.getOrCreateArray(kStringType));
            }
            if (mem->member == "equals" && argTypes.size() == 1) {
                return wrapNull(kBoolType);
            }
            reportError("Unknown method '" + std::string(mem->member) + "' on type 'string'", span);
            return kErrorType;
        }
        if (mem->member == "equals" && argTypes.size() == 1 &&
            collectMethodCandidates(actualObj, "equals", unifier).empty()) {
            return (info.kind == TypeKind::Nullable && mem->isNullSafe)
                ? ctx_.types.getOrCreateNullable(kBoolType) : kBoolType;
        }
        const std::vector<frontend::TypeRef>* gArgsPtr = expr.genericArgs.empty() ? nullptr : &expr.genericArgs;
        const TypeID ret = invokeMethodOnReceiver(expr.callee.get(), actualObj, mem->member,
                                                  unifier, expr.args, argTypes, expectedType, span, gArgsPtr);
        if (const auto* recvId = std::get_if<frontend::IdentExpr>(&mem->object->node)) {
            if (LocalSymbol* recvSym = resolveLocal(recvId->name)) {
                if (const ClassSymbol* recvCls = findClassByType(actualObj); recvCls && !recvCls->phases.empty()) {
                    if (auto rit = ctx_.resolvedCalls.find(expr.callee.get()); rit != ctx_.resolvedCalls.end() && rit->second) {
                        const MethodSig* m = rit->second;
                        if (m->requiredPhaseMask != 0xFFFFFFFFu && recvSym->currentPhaseMask != 0 &&
                            (recvSym->currentPhaseMask & ~m->requiredPhaseMask) != 0) {
                            reportError("Cannot call '" + std::string(m->name) + "' on '" + std::string(recvSym->name) +
                                        "' in phase @" + formatPhaseMask(*recvCls, recvSym->currentPhaseMask) +
                                        "; expected @" + formatPhaseMask(*recvCls, m->requiredPhaseMask), span);
                        }
                        if (m->hasPhaseTransition) recvSym->currentPhaseMask = m->exitPhaseMask;
                    }
                }
            }
        }
        return ret;
    }

    if (const auto* ident = std::get_if<frontend::IdentExpr>(&target->node)) {
        if (!currentClass_ || collectMethodCandidates(currentClass_->typeId, ident->name, unifier).empty()) {
            if (auto eit = ctx_.externFuncs.find(std::string(ident->name)); eit != ctx_.externFuncs.end()) {
                const auto& ext = eit->second;
                if (expr.args.size() != ext.paramTypes.size()) {
                    reportError("Extern function '" + ext.name + "' expects " +
                                std::to_string(ext.paramTypes.size()) + " argument(s), got " +
                                std::to_string(expr.args.size()), span);
                    return kErrorType;
                }
                for (size_t i = 0; i < expr.args.size(); ++i) {
                    if (!isAssignableWithHierarchy(ext.paramTypes[i], argTypes[i])) {
                        reportError("Argument " + std::to_string(i + 1) + " of extern function '" + ext.name +
                                    "' expects '" + ctx_.types.get(ext.paramTypes[i]).name + "', got '" +
                                    ctx_.types.get(argTypes[i]).name + "'", expr.args[i].span);
                    }
                }
                ctx_.resolvedExternCalls[expr.callee.get()] = &ext;
                return ext.returnType;
            }
        }
        if (!currentClass_) {
            reportError("Unknown method '" + std::string(ident->name) + "'", span);
            return kErrorType;
        }
        const std::vector<frontend::TypeRef>* gArgsPtr = expr.genericArgs.empty() ? nullptr : &expr.genericArgs;
        return invokeMethodOnReceiver(expr.callee.get(), currentClass_->typeId, ident->name,
                                      unifier, expr.args, argTypes, expectedType, span, gArgsPtr);
    }

    if (const auto* nw = std::get_if<frontend::NewExpr>(&target->node)) {
        const TypeID clsType = resolveNewType(*nw, expectedType, span);
        if (clsType == kErrorType) return kErrorType;
        ctx_.exprTypes[expr.callee.get()] = clsType;
        const TypeInfo& cInfo = ctx_.types.get(clsType);
        if (cInfo.kind == TypeKind::Channel) {
            if (!expr.args.empty()) {
                reportError("'Channel<T>' constructor takes no arguments", span);
            }
            return clsType;
        }
        if (cInfo.kind == TypeKind::Shared) {
            if (expr.args.size() != 1) {
                reportError("'Shared<T>' constructor requires 1 argument", span);
            } else if (!isAssignableWithHierarchy(cInfo.inner, argTypes[0])) {
                reportError("Cannot initialize 'Shared<" + ctx_.types.get(cInfo.inner).name +
                            ">' with '" + ctx_.types.get(argTypes[0]).name + "'", expr.args[0].span);
            } else {
                markConcurrencyMoveIfNeeded(*expr.args[0].value, argTypes[0]);
            }
            return clsType;
        }
        if (cInfo.kind == TypeKind::Incoming) {
            if (!expr.args.empty()) {
                reportError("'Incoming<T>' constructor takes no arguments", span);
            }
            return clsType;
        }
        if (cInfo.kind == TypeKind::RawPointer) {
            if (expr.args.size() != 1) {
                reportError("'RawPointer<T>' constructor requires 1 element count argument", span);
            } else if (!ctx_.types.isInteger(argTypes[0])) {
                reportError("'RawPointer<T>' element count must be an integer, got '" +
                            ctx_.types.get(argTypes[0]).name + "'", expr.args[0].span);
            }
            return clsType;
        }
        if (const ClassSymbol* cls = findClassByType(clsType)) {
            if (cls->isEnum) {
                reportError("Cannot instantiate enum '" + ctx_.types.get(clsType).name + "' with 'new'", span);
                return kErrorType;
            }
            if (cls->isContract || cls->isAbstract) {
                reportError("Cannot instantiate abstract/contract type '" + ctx_.types.get(clsType).name + "'", span);
                return kErrorType;
            }
        }
        const auto ctors = collectMethodCandidates(clsType, "constructor", nw->unifier);
        if (!ctors.empty()) {
            (void)invokeMethodOnReceiver(expr.callee.get(), clsType, "constructor",
                                         nw->unifier, expr.args, argTypes, kNoneType, span);
        } else if (!expr.args.empty()) {
            const ClassSymbol* clsSym = findClassByType(clsType);
            if (clsSym && clsSym->isMark && clsSym->decl) {
                const auto& fDecls = clsSym->decl->fields;
                for (size_t i = 0; i < expr.args.size(); ++i) {
                    const auto& a = expr.args[i];
                    size_t fIdx = i;
                    if (a.name) {
                        fIdx = fDecls.size();
                        for (size_t fi = 0; fi < fDecls.size(); ++fi) {
                            if (fDecls[fi].name == *a.name) { fIdx = fi; break; }
                        }
                        if (fIdx >= fDecls.size()) {
                            reportError("Mark '" + ctx_.types.get(clsType).name + "' has no field named '" +
                                        std::string(*a.name) + "'", a.span);
                            continue;
                        }
                    } else if (fIdx >= fDecls.size()) {
                        reportError("Too many arguments for mark '" + ctx_.types.get(clsType).name + "'", a.span);
                        continue;
                    }
                    if (auto fit = clsSym->fields.find(fDecls[fIdx].name); fit != clsSym->fields.end()) {
                        if (!isAssignableWithHierarchy(fit->second.type, argTypes[i])) {
                            reportError("Cannot initialize mark field '" + std::string(fDecls[fIdx].name) +
                                        "' of type '" + ctx_.types.get(fit->second.type).name +
                                        "' with '" + ctx_.types.get(argTypes[i]).name + "'", a.span);
                        }
                    }
                }
            } else {
                reportError("Type '" + ctx_.types.get(clsType).name +
                            "' has no constructor matching the provided arguments", span);
            }
        }
        return clsType;
    }

    reportError("Expression is not callable", span);
    return kErrorType;
}

TypeID TypeChecker::checkCascadeExpr(const frontend::Expr& exprNode,
                                     const frontend::CascadeExpr& expr,
                                     TypeID expectedType) {
    const TypeID targetType = checkExpr(*expr.target, expectedType);
    if (targetType == kErrorType) return kErrorType;

    const TypeInfo& targetInfo = ctx_.types.get(targetType);
    if (targetInfo.kind == TypeKind::Nullable) {
        reportError("Cannot use cascade '..' on nullable type '" + targetInfo.name + "'", exprNode.span);
        return kErrorType;
    }

    const TypeID baseType = ctx_.types.unwrapExact(targetType);

    if (expr.assignOp.has_value()) {
        const FieldSig* f = findFieldInHierarchy(baseType, expr.member);
        if (!f) {
            reportError("Type '" + ctx_.types.get(baseType).name + "' has no field '" +
                        std::string(expr.member) + "'", exprNode.span);
            return kErrorType;
        }
        const ClassSymbol* ownerCls = findClassByType(f->ownerTypeId != kErrorType ? f->ownerTypeId : baseType);
        checkMemberVisibility(f->ownerTypeId != kErrorType ? f->ownerTypeId : baseType,
                              (ownerCls && ownerCls->decl) ? ownerCls->decl->name : std::string_view(ctx_.types.get(baseType).name),
                              f->accessModifier, expr.member, exprNode.span);
        if (f->isLock) {
            reportError("Cannot modify 'lock' field '" + std::string(expr.member) + "'", exprNode.span);
        }

        const TypeID rhsType = checkExpr(*expr.assignRhs, f->type);
        if (rhsType == kErrorType) return targetType;

        if (*expr.assignOp == frontend::TokenKind::Assign) {
            if (!isAssignableWithHierarchy(f->type, rhsType)) {
                reportError("Cannot assign '" + ctx_.types.get(rhsType).name + "' to field '" +
                            std::string(expr.member) + "' of type '" +
                            ctx_.types.get(f->type).name + "'", expr.assignRhs->span);
            } else {
                const MemoryColor fColor = f->memoryColor.value_or(MemoryColor::Safe);
                validateAndTransferOwnership(fColor, *expr.assignRhs, rhsType, expr.assignRhs->span);
            }
        } else if (*expr.assignOp == frontend::TokenKind::QuestionEq) {
            if (!isAssignableWithHierarchy(f->type, rhsType)) {
                reportError("Cannot assign '" + ctx_.types.get(rhsType).name + "' to '" +
                            ctx_.types.get(f->type).name + "' with '?='", expr.assignRhs->span);
            }
        } else if (*expr.assignOp == frontend::TokenKind::PlusEq && f->type == kStringType) {
            if (rhsType == kNoneType) {
                reportError("Cannot concatenate 'none' with 'string'", expr.assignRhs->span);
            }
        } else {
            const TypeID common = ctx_.types.commonNumericType(f->type, rhsType);
            if (*expr.assignOp == frontend::TokenKind::ShlEq || *expr.assignOp == frontend::TokenKind::ShrEq) {
                if (common == kErrorType || !ctx_.types.isInteger(common)) {
                    reportError("Bitwise shift assignment requires matching integer types", exprNode.span);
                }
            } else if (common == kErrorType) {
                reportError("Compound assignment cannot mix '" + ctx_.types.get(f->type).name +
                            "' and '" + ctx_.types.get(rhsType).name + "' (use explicit 'as')", exprNode.span);
            }
        }
        return expr.isChain ? rhsType : targetType;
    }

    const MethodSig* hintMethod = nullptr;
    TypeID hintFirstParam = kErrorType;
    const TypeInfo& baseInfo = ctx_.types.get(baseType);
    if (baseInfo.kind == TypeKind::Incoming) {
        if (expr.member == "complete") {
            hintFirstParam = baseInfo.inner;
        } else if (expr.member == "then") {
            if (auto fnTid = ctx_.types.lookupByFqn("kinet.core.Function")) {
                if (const ClassSymbol* fnSym = findClassByType(*fnTid)) {
                    hintFirstParam = instantiateGenericClass(fnSym, {baseInfo.inner, kAnyType}, {}, exprNode.span);
                }
            }
        } else if (expr.member == "thenCompose") {
            if (auto fnTid = ctx_.types.lookupByFqn("kinet.core.Function")) {
                if (const ClassSymbol* fnSym = findClassByType(*fnTid)) {
                    hintFirstParam = instantiateGenericClass(fnSym, {baseInfo.inner, ctx_.types.getOrCreateIncoming(kAnyType)}, {}, exprNode.span);
                }
            }
        } else if (expr.member == "thenAccept") {
            if (auto cTid = ctx_.types.lookupByFqn("kinet.core.Consumer")) {
                if (const ClassSymbol* cSym = findClassByType(*cTid)) {
                    hintFirstParam = instantiateGenericClass(cSym, {baseInfo.inner}, {}, exprNode.span);
                }
            }
        } else if (expr.member == "catchError") {
            if (auto fnTid = ctx_.types.lookupByFqn("kinet.core.Function")) {
                if (const ClassSymbol* fnSym = findClassByType(*fnTid)) {
                    hintFirstParam = instantiateGenericClass(fnSym, {kStringType, baseInfo.inner}, {}, exprNode.span);
                }
            }
        } else if (expr.member == "whenComplete") {
            if (auto bcTid = ctx_.types.lookupByFqn("kinet.core.BiConsumer")) {
                if (const ClassSymbol* bcSym = findClassByType(*bcTid)) {
                    hintFirstParam = instantiateGenericClass(bcSym, {baseInfo.inner, kStringType}, {}, exprNode.span);
                }
            }
        } else if (expr.member == "handle") {
            if (auto bfTid = ctx_.types.lookupByFqn("kinet.core.BiFunction")) {
                if (const ClassSymbol* bfSym = findClassByType(*bfTid)) {
                    hintFirstParam = instantiateGenericClass(bfSym, {baseInfo.inner, kStringType, kAnyType}, {}, exprNode.span);
                }
            }
        } else if (expr.member == "waitTimeout" || expr.member == "orTimeout") {
            hintFirstParam = kLongType;
        }
    } else {
        const auto cands = collectMethodCandidates(baseType, expr.member, std::nullopt);
        for (const MethodSig* c : cands) {
            if (c->params.size() == expr.args.size()) {
                hintMethod = c;
                break;
            }
        }
    }

    std::vector<TypeID> argTypes;
    argTypes.reserve(expr.args.size());
    for (size_t i = 0; i < expr.args.size(); ++i) {
        TypeID expParam = kErrorType;
        if (i == 0 && hintFirstParam != kErrorType) {
            expParam = hintFirstParam;
        } else if (hintMethod && i < hintMethod->params.size()) {
            expParam = hintMethod->params[i].type;
        }
        argTypes.push_back(checkExpr(*expr.args[i].value, expParam));
    }

    if (baseInfo.kind == TypeKind::Incoming) {
        if (auto res = checkConcurrencyMethod(baseType, expr.member, expr.args, argTypes, exprNode.span)) {
            return expr.isChain ? *res : targetType;
        }
        reportError("Unknown method '" + std::string(expr.member) + "' on type '" + baseInfo.name + "'", exprNode.span);
        return targetType;
    }

    if (expr.isChain && !expr.hasFlowArgs && expr.args.empty()) {
        if (const auto cands = collectMethodCandidates(baseType, expr.member, std::nullopt); cands.empty()) {
            if (const FieldSig* f = findFieldInHierarchy(baseType, expr.member)) {
                return f->type;
            }
        }
    }

    const TypeID callRet = invokeMethodOnReceiver(&exprNode, baseType, expr.member, std::nullopt,
                                                  expr.args, argTypes, kErrorType, exprNode.span);
    return expr.isChain ? callRet : targetType;
}

TypeID TypeChecker::resolveNewType(const frontend::NewExpr& nw, TypeID expectedType, core::Span span) {
    auto unwrapExpected = [&](TypeID tid) -> TypeID {
        while (tid != kErrorType) {
            const TypeKind k = ctx_.types.get(tid).kind;
            if (k == TypeKind::Nullable || k == TypeKind::NonNull ||
                k == TypeKind::Exact || k == TypeKind::Exceptional) {
                tid = ctx_.types.get(tid).inner;
            } else {
                break;
            }
        }
        return tid;
    };

    const TypeID unwrappedExpected = unwrapExpected(expectedType);

    if (nw.isInferredType) {
        if (unwrappedExpected == kErrorType || unwrappedExpected == kAnyType || unwrappedExpected == kNoneType) {
            reportError("Cannot infer type for 'new': expected concrete type from context", span);
            return kErrorType;
        }
        const TypeInfo& eInfo = ctx_.types.get(unwrappedExpected);
        if (eInfo.kind == TypeKind::Union || eInfo.kind == TypeKind::Tuple ||
            eInfo.kind == TypeKind::Array || eInfo.kind == TypeKind::Primitive ||
            eInfo.kind == TypeKind::BitInt) {
            reportError("Cannot instantiate '" + eInfo.name + "' with inferred 'new'", span);
            return kErrorType;
        }
        if (const ClassSymbol* eCls = findClassByType(unwrappedExpected)) {
            if (eCls->isTemplate) {
                reportError("Cannot instantiate template '" + eInfo.name + "' with inferred 'new'", span);
                return kErrorType;
            }
        }
        return unwrappedExpected;
    }

    if (nw.type.isDiamond) {
        if (unwrappedExpected == kErrorType || unwrappedExpected == kAnyType || unwrappedExpected == kNoneType) {
            reportError("Cannot infer generic type arguments for '" + std::string(nw.type.name) +
                        "<>' without an expected type", span);
            return kErrorType;
        }
        const TypeInfo& expInfo = ctx_.types.get(unwrappedExpected);
        if (nw.type.name == "Channel") {
            if (expInfo.kind == TypeKind::Channel) return unwrappedExpected;
            reportError("Cannot infer 'Channel<>' from expected type '" + expInfo.name + "'", span);
            return kErrorType;
        }
        if (nw.type.name == "Shared") {
            if (expInfo.kind == TypeKind::Shared) return unwrappedExpected;
            reportError("Cannot infer 'Shared<>' from expected type '" + expInfo.name + "'", span);
            return kErrorType;
        }
        if (nw.type.name == "RawPointer") {
            if (expInfo.kind == TypeKind::RawPointer) return unwrappedExpected;
            reportError("Cannot infer 'RawPointer<>' from expected type '" + expInfo.name + "'", span);
            return kErrorType;
        }

        const TypeID rawTid = resolveNamedType(nw.type.name, nw.type.span);
        if (rawTid == kErrorType) {
            reportError("Unknown type '" + std::string(nw.type.name) + "'", nw.type.span);
            return kErrorType;
        }
        const ClassSymbol* rawCls = findClassByType(rawTid);
        if (!rawCls || !rawCls->decl || rawCls->decl->genericParams.empty()) {
            reportError("Type '" + std::string(nw.type.name) + "' is not generic and cannot use '<>'", nw.type.span);
            return kErrorType;
        }

        const ClassSymbol* expCls = findClassByType(unwrappedExpected);
        if (!expCls || expCls->genericOrigin == kErrorType) {
            reportError("Cannot infer generic type arguments for '" + std::string(nw.type.name) +
                        "<>' from expected type '" + expInfo.name + "'", span);
            return kErrorType;
        }

        std::unordered_map<std::string_view, TypeID> bindings;
        if (expCls->genericOrigin == rawCls->typeId &&
            expCls->genericArgTypes.size() == rawCls->decl->genericParams.size()) {
            for (size_t i = 0; i < rawCls->decl->genericParams.size(); ++i) {
                bindings[rawCls->decl->genericParams[i].name] = expCls->genericArgTypes[i];
            }
        } else {
            // Walk base classes/contracts of rawCls to match against expCls->genericOrigin
            auto matchTypeRefToTypeId = [&](auto& selfMatch,
                                            const frontend::TypeRef& pat,
                                            TypeID concrete,
                                            const std::unordered_map<std::string_view, frontend::TypeRef>& localSubst) -> void {
                if (pat.name.empty() || concrete == kErrorType) return;
                if (auto it = localSubst.find(pat.name); it != localSubst.end() && pat.typeArgs.empty()) {
                    // Forward through local substitution
                    TypeID c = concrete;
                    const TypeInfo& ci = ctx_.types.get(c);
                    if (pat.isArray && ci.kind == TypeKind::Array) c = ci.inner;
                    else if (pat.isNullable && ci.kind == TypeKind::Nullable) c = ci.inner;
                    else if (pat.isNonNull && ci.kind == TypeKind::NonNull) c = ci.inner;
                    selfMatch(selfMatch, it->second, c, {});
                    return;
                }
                if (pat.typeArgs.empty() && !pat.isTuple && !pat.isUnion) {
                    for (const auto& gp : rawCls->decl->genericParams) {
                        if (gp.name == pat.name) {
                            TypeID c = concrete;
                            if (pat.isArray && ctx_.types.get(c).kind == TypeKind::Array) c = ctx_.types.get(c).inner;
                            if (pat.isNullable && ctx_.types.get(c).kind == TypeKind::Nullable) c = ctx_.types.get(c).inner;
                            if (pat.isNonNull && ctx_.types.get(c).kind == TypeKind::NonNull) c = ctx_.types.get(c).inner;
                            bindings.try_emplace(gp.name, c);
                            return;
                        }
                    }
                    return;
                }
                if (const ClassSymbol* cSym = findClassByType(concrete);
                    cSym && cSym->genericOrigin != kErrorType &&
                    pat.typeArgs.size() == cSym->genericArgTypes.size()) {
                    for (size_t j = 0; j < pat.typeArgs.size(); ++j) {
                        selfMatch(selfMatch, pat.typeArgs[j], cSym->genericArgTypes[j], localSubst);
                    }
                }
            };

            std::unordered_set<const ClassSymbol*> visitedBases;
            auto walkBases = [&](auto& selfWalk,
                                 const ClassSymbol* cur,
                                 const std::unordered_map<std::string_view, frontend::TypeRef>& curSubst) -> bool {
                if (!cur || !cur->decl || !visitedBases.insert(cur).second) return false;
                for (const auto& inh : cur->decl->inheritances) {
                    if (inh.target != "this") continue;
                    for (const auto& bRef : inh.bases) {
                        const TypeID bRaw = resolveNamedType(bRef.name, bRef.span);
                        if (bRaw == kErrorType) continue;
                        const ClassSymbol* bSym = findClassByType(bRaw);
                        if (!bSym || !bSym->decl) continue;
                        if (bSym->typeId == expCls->genericOrigin &&
                            bRef.typeArgs.size() == expCls->genericArgTypes.size()) {
                            for (size_t j = 0; j < bRef.typeArgs.size(); ++j) {
                                matchTypeRefToTypeId(matchTypeRefToTypeId, bRef.typeArgs[j], expCls->genericArgTypes[j], curSubst);
                            }
                            return true;
                        }
                        std::unordered_map<std::string_view, frontend::TypeRef> nextSubst;
                        for (size_t j = 0; j < bSym->decl->genericParams.size() && j < bRef.typeArgs.size(); ++j) {
                            nextSubst[bSym->decl->genericParams[j].name] = bRef.typeArgs[j];
                        }
                        if (selfWalk(selfWalk, bSym, nextSubst)) return true;
                    }
                }
                return false;
            };
            std::unordered_map<std::string_view, frontend::TypeRef> rootSubst;
            for (const auto& gp : rawCls->decl->genericParams) {
                rootSubst[gp.name] = frontend::TypeRef{.span = span, .name = gp.name};
            }
            (void)walkBases(walkBases, rawCls, rootSubst);
        }

        std::vector<TypeID> argTids;
        argTids.reserve(rawCls->decl->genericParams.size());
        for (const auto& gp : rawCls->decl->genericParams) {
            auto bit = bindings.find(gp.name);
            if (bit == bindings.end() || bit->second == kErrorType) {
                reportError("Cannot infer generic type argument '" + std::string(gp.name) +
                            "' for '" + std::string(nw.type.name) + "<>' from expected type '" +
                            expInfo.name + "'", span);
                return kErrorType;
            }
            argTids.push_back(bit->second);
        }
        return instantiateGenericClass(rawCls, argTids, {}, span);
    }

    return resolveTypeRef(nw.type);
}

TypeID TypeChecker::checkNewExpr(const frontend::Expr& exprNode, const frontend::NewExpr& expr, TypeID expectedType) {
    const TypeID tid = resolveNewType(expr, expectedType, exprNode.span);
    if (tid == kErrorType) return kErrorType;
    ctx_.exprTypes[&exprNode] = tid;
    if (expr.arraySize) {
        const TypeID szType = checkExpr(*expr.arraySize);
        if (szType != kErrorType && !ctx_.types.isInteger(szType)) {
            reportError("Array size in 'new' must be an integer type", expr.arraySize->span);
        }
        return ctx_.types.getOrCreateArray(tid);
    }
    const TypeInfo& tInfo = ctx_.types.get(tid);
    if (tInfo.kind == TypeKind::Shared) {
        reportError("'Shared<T>' requires an initial value ('new Shared<T> <- value')", expr.type.span);
        return kErrorType;
    }
    if (tInfo.kind == TypeKind::Incoming) {
        return tid;
    }
    if (const ClassSymbol* cls = findClassByType(tid)) {
        if (cls->isEnum) {
            reportError("Cannot instantiate enum '" + ctx_.types.get(tid).name + "' with 'new'", expr.type.span);
            return kErrorType;
        }
        if (cls->isContract || cls->isAbstract) {
            reportError("Cannot instantiate abstract/contract type '" +
                        ctx_.types.get(tid).name + "'", expr.type.span);
            return kErrorType;
        }
        static const std::vector<frontend::CallArg> kNoArgs;
        static const std::vector<TypeID> kNoArgTypes;
        if (!collectMethodCandidates(tid, "constructor", expr.unifier).empty()) {
            (void)invokeMethodOnReceiver(&exprNode, tid, "constructor", expr.unifier,
                                         kNoArgs, kNoArgTypes, kNoneType, exprNode.span);
        } else if (!cls->isMark) {
            bool isNativeCls = false;
            if (cls->decl) {
                for (const auto& mk : cls->decl->marks) {
                    if (mk.name == "native") { isNativeCls = true; break; }
                }
            }
            if (!isNativeCls) {
                std::unordered_set<std::string_view> provided;
                for (const auto& fi : expr.fieldInits) {
                    if (fi.name) provided.insert(*fi.name);
                }
                for (const auto& fname : cls->fieldOrder) {
                    auto fit = cls->fields.find(fname);
                    if (fit == cls->fields.end()) continue;
                    const FieldSig& f = fit->second;
                    if (f.isClassManage || !f.isLock) continue;
                    if (f.decl && f.decl->initializer) continue;
                    if (!provided.contains(fname)) {
                        reportError("Required 'lock' field '" + std::string(fname) + "' of '" +
                                    ctx_.types.get(tid).name +
                                    "' must be initialized in '{ ... }' when no constructor is declared",
                                    exprNode.span);
                    }
                }
            }
        }
    }
    if (!expr.fieldInits.empty()) {
        checkFieldInits(tid, expr.fieldInits, exprNode.span);
    }
    return tid;
}

TypeID TypeChecker::checkUnifierExpr(const frontend::Expr& exprNode,
                                     const frontend::UnifierExpr& expr,
                                     TypeID expectedType) {
    static const std::vector<frontend::CallArg> kNoArgs;
    static const std::vector<TypeID> kNoArgTypes;

    if (const auto* ident = std::get_if<frontend::IdentExpr>(&expr.target->node)) {
        if (currentClass_) {
            return invokeMethodOnReceiver(&exprNode, currentClass_->typeId, ident->name,
                                          expr.unifier, kNoArgs, kNoArgTypes, expectedType, exprNode.span);
        }
    } else if (const auto* mem = std::get_if<frontend::MemberExpr>(&expr.target->node)) {
        const TypeID objType = checkExpr(*mem->object);
        if (objType == kErrorType) return kErrorType;
        return invokeMethodOnReceiver(&exprNode, objType, mem->member,
                                      expr.unifier, kNoArgs, kNoArgTypes, expectedType, exprNode.span);
    }

    reportError("Unexpected unifier '^" + std::string(expr.unifier) + "'", exprNode.span);
    return kErrorType;
}

TypeID TypeChecker::checkCastExpr(const frontend::CastExpr& expr, core::Span span, TypeID expectedType) {
    const TypeID toType = resolveTypeRef(expr.targetType);
    ctx_.resolvedTypePatterns[&expr.targetType] = toType;

    if (expectedType == kBoolType || expr.binding.has_value()) {
        const TypeID fromType = checkExpr(*expr.expr, kErrorType);
        if (fromType == kErrorType || toType == kErrorType) return kErrorType;
        if (!ctx_.types.isExplicitCastAllowed(fromType, toType)) {
            reportError("Type check '" + ctx_.types.get(fromType).name + " as " +
                        ctx_.types.get(toType).name + "' can never succeed", span);
            return kErrorType;
        }
        return kBoolType;
    }

    TypeID fromType = checkExpr(*expr.expr, toType);
    if (fromType != kErrorType && ctx_.types.get(fromType).kind == TypeKind::Exceptional) {
        warnIfUncheckedExceptional(*expr.expr, expr.expr->span);
        markExceptionalHandled(*expr.expr);
        fromType = ctx_.types.get(fromType).inner;
    }
    if (!ctx_.types.isExplicitCastAllowed(fromType, toType)) {
        reportError("Cannot cast '" + ctx_.types.get(fromType).name +
                    "' to '" + ctx_.types.get(toType).name + "'", span);
        return kErrorType;
    }
    if (fromType != kErrorType && toType != kErrorType && ctx_.types.get(toType).kind == TypeKind::NonNull) {
        const frontend::Expr* innerExpr = expr.expr.get();
        while (innerExpr) {
            if (const auto* grp = std::get_if<frontend::GroupingExpr>(&innerExpr->node)) {
                innerExpr = grp->inner.get();
            } else {
                break;
            }
        }
        const auto* id = innerExpr ? std::get_if<frontend::IdentExpr>(&innerExpr->node) : nullptr;
        const TypeKind fromKind = ctx_.types.get(fromType).kind;
        if (fromKind == TypeKind::Nullable) {
            reportWarning("Unchecked cast from nullable '" + ctx_.types.get(fromType).name +
                          "' to non-null '" + ctx_.types.get(toType).name +
                          "'; check for '!= null' first", span);
            if (id) applyNarrowingInCurrentScope(id->name, toType);
        } else if (fromKind != TypeKind::NonNull && id && resolveLocal(id->name) != nullptr) {
            reportWarning("Unchecked cast from '" + ctx_.types.get(fromType).name +
                          "' to non-null '" + ctx_.types.get(toType).name +
                          "'; check for '!= null' first", span);
            applyNarrowingInCurrentScope(id->name, toType);
        }
    }
    return toType;
}

TypeID TypeChecker::checkArrayLiteralExpr(const frontend::ArrayLiteralExpr& expr,
                                          core::Span span,
                                          TypeID expectedType) {
    TypeID expectedElem = kErrorType;
    if (const TypeInfo& expInfo = ctx_.types.get(expectedType); expInfo.kind == TypeKind::Array) {
        expectedElem = expInfo.inner;
    }

    if (expr.elements.empty()) {
        return (expectedElem != kErrorType) ? expectedType : kEmptyArrayType;
    }

    TypeID elemType = expectedElem;
    for (const auto& el : expr.elements) {
        const TypeID t = checkExpr(*el, expectedElem);
        if (t == kErrorType) continue;
        if (elemType == kErrorType) {
            elemType = t;
        } else if (const TypeID common = ctx_.types.commonNumericType(elemType, t); common != kErrorType) {
            elemType = common;
        } else if (!isAssignableWithHierarchy(elemType, t)) {
            if (isAssignableWithHierarchy(t, elemType)) {
                elemType = t;
            } else {
                reportError("Incompatible element type '" + ctx_.types.get(t).name +
                            "' in array literal (expected '" + ctx_.types.get(elemType).name + "')",
                            el->span);
            }
        }
    }

    if (elemType == kErrorType) {
        reportError("Cannot infer array element type", span);
        return kErrorType;
    }
    return ctx_.types.getOrCreateArray(ctx_.types.materialize(elemType));
}

TypeID TypeChecker::checkTupleExpr(const frontend::TupleExpr& expr,
                                   core::Span span,
                                   TypeID expectedType) {
    (void)span;
    TypeID expTuple = expectedType;
    if (expTuple != kErrorType) {
        const TypeInfo& ei = ctx_.types.get(expTuple);
        if ((ei.kind == TypeKind::Nullable || ei.kind == TypeKind::NonNull) &&
            ctx_.types.get(ei.inner).kind == TypeKind::Tuple) {
            expTuple = ei.inner;
        }
    }
    const TypeInfo& expInfo = ctx_.types.get(expTuple);
    const bool hasExpTuple = (expInfo.kind == TypeKind::Tuple && expInfo.elements.size() == expr.elements.size());

    std::vector<TypeID> elems;
    elems.reserve(expr.elements.size());
    for (size_t i = 0; i < expr.elements.size(); ++i) {
        const TypeID elemExp = hasExpTuple ? expInfo.elements[i] : kErrorType;
        TypeID t = checkExpr(*expr.elements[i], elemExp);
        if (t == kErrorType) {
            elems.push_back(kErrorType);
            continue;
        }
        if (hasExpTuple && isAssignableWithHierarchy(elemExp, t) &&
            (t == kUntypedIntType || t == kUntypedFloatType)) {
            t = elemExp;
        } else {
            t = ctx_.types.materialize(t);
        }
        elems.push_back(t);
    }
    for (const TypeID e : elems) {
        if (e == kErrorType) return kErrorType;
    }
    return ctx_.types.getOrCreateTuple(std::move(elems));
}

TypeID TypeChecker::checkBuiltinOpExpr(const frontend::BuiltinOpExpr& expr, core::Span span) {
    auto resolveTarget = [&]() -> TypeID {
        if (expr.targetType) return resolveTypeRef(*expr.targetType);
        return resolveNamedType(expr.target, span);
    };
    if (expr.opName == "sizeOf") {
        const TypeID tid = resolveTarget();
        if (tid == kErrorType) {
            reportError("Unknown type '" + std::string(expr.target) + "' in sizeOf(...)", span);
            return kErrorType;
        }
        return kIntType;
    }
    if (expr.opName == "nameOf") {
        if (!expr.targetType && !expr.target.empty()) {
            const bool isLocal = (resolveLocal(expr.target) != nullptr);
            const bool isType = (resolveNamedType(expr.target, span) != kErrorType);
            const bool isField = currentClass_ && findFieldInHierarchy(currentClass_->typeId, expr.target) != nullptr;
            const bool isMethod = currentClass_ && !collectMethodCandidates(currentClass_->typeId, expr.target, std::nullopt).empty();
            if (!isLocal && !isType && !isField && !isMethod) {
                reportError("Unknown symbol '" + std::string(expr.target) + "' in nameOf(...)", span);
                return kErrorType;
            }
        }
        return kStringType;
    }
    if (expr.opName == "classOf") {
        if (expr.argExpr) {
            const TypeID vt = checkExpr(*expr.argExpr);
            if (vt == kErrorType) return kErrorType;
            if (auto clsTid = ctx_.types.lookupByFqn("kinet.core.Class")) {
                return *clsTid;
            }
            return kAnyType;
        }
        bool isValueSymbol = false;
        if (expr.targetType && !expr.targetType->isNullable && !expr.targetType->isArray &&
            expr.targetType->typeArgs.empty() && !expr.targetType->name.empty()) {
            if (resolveLocal(expr.targetType->name) != nullptr) isValueSymbol = true;
            else if (currentClass_ && findFieldInHierarchy(currentClass_->typeId, expr.targetType->name) != nullptr) isValueSymbol = true;
        }
        if (isValueSymbol) {
            if (auto clsTid = ctx_.types.lookupByFqn("kinet.core.Class")) {
                return *clsTid;
            }
            return kAnyType;
        }
        const TypeID tid = resolveTarget();
        if (tid == kErrorType) {
            if (!isValueSymbol) {
                reportError("Unknown type '" + std::string(expr.target) + "' in classOf(...)", span);
                return kErrorType;
            }
        }
        if (auto clsTid = ctx_.types.lookupByFqn("kinet.core.Class")) {
            return *clsTid;
        }
        return kAnyType;
    }
    if (expr.opName == "wordOf") return kAnyType;
    return kErrorType;
}

void TypeChecker::checkConstructStmt(const frontend::ConstructStmt& stmt, core::Span span) {
    if (!currentClass_ || !currentMethod_ || !currentMethod_->decl || !currentMethod_->decl->isConstructor) {
        reportError("'construct' can only be used inside a constructor", span);
        return;
    }

    const TypeID baseTid = resolveNamedType(stmt.baseName, span);
    bool isDirectBase = false;
    for (const TypeID b : currentClass_->bases) {
        if (b == baseTid) { isDirectBase = true; break; }
    }
    if (!isDirectBase) {
        reportError("'" + std::string(stmt.baseName) + "' is not a direct base class of '" +
                    std::string(currentClass_->decl->name) + "'", span);
        return;
    }

    std::vector<TypeID> argTypes;
    argTypes.reserve(stmt.args.size());
    for (const auto& a : stmt.args) argTypes.push_back(checkExpr(*a.value));

    const auto ctors = collectMethodCandidates(baseTid, "constructor", stmt.unifier);
    if (ctors.empty()) {
        if (!stmt.args.empty() || stmt.unifier) {
            reportError("Base class '" + std::string(stmt.baseName) + "' has no matching constructor", span);
        }
        return;
    }

    std::vector<ResolvedOverload> matched;
    for (const MethodSig* cand : ctors) {
        if (auto m = matchOverloadArgs(*cand, stmt.args, argTypes)) matched.push_back(std::move(*m));
    }
    if (matched.size() > 1 && !stmt.unifier) {
        std::vector<ResolvedOverload> defUni;
        for (auto& m : matched) if (m.method->unifier == "0") defUni.push_back(std::move(m));
        if (defUni.size() == 1) matched = std::move(defUni);
    }
    if (matched.empty()) {
        reportError("Arguments to 'construct " + std::string(stmt.baseName) + "' do not match any constructor", span);
    } else if (matched.size() > 1) {
        reportError("Ambiguous constructor in 'construct " + std::string(stmt.baseName) + "'", span);
    } else {
        ctx_.resolvedConstructs[&stmt] = matched.front().method;
    }
}

void TypeChecker::checkProvideStmt(const frontend::ProvideStmt& stmt) {
    std::vector<ActiveProvide> entries;
    entries.reserve(stmt.entries.size());
    for (const auto& e : stmt.entries) {
        const TypeID valType = e.value ? checkExpr(*e.value) : kErrorType;
        entries.push_back(ActiveProvide{
            .path = e.path,
            .type = valType,
            .expr = e.value.get(),
            .span = e.span
        });
    }
    provideScopes_.push_back(std::move(entries));
    checkStmt(*stmt.body);
    provideScopes_.pop_back();
}

void TypeChecker::checkArenaStmt(const frontend::ArenaStmt& stmt) {
    const TypeID szType = checkExpr(*stmt.sizeExpr, kIntType);
    if (szType != kErrorType && !ctx_.types.isInteger(szType)) {
        reportError("'arena' size must be an integer expression", stmt.sizeExpr->span);
    }
    ++arenaDepth_;
    checkStmt(*stmt.body);
    --arenaDepth_;
}

void TypeChecker::checkTupleUnpackStmt(const frontend::Stmt& stmtNode,
                                       const frontend::TupleUnpackStmt& stmt,
                                       const std::vector<frontend::Mark>&  ,
                                       core::Span span) {
    const bool fullSplit = ctx_.fullSplitStmts.contains(&stmtNode);

    const TypeID rhsType = checkExpr(*stmt.initializer);
    if (rhsType == kErrorType) return;

    const TypeInfo& info = ctx_.types.get(rhsType);
    if (info.kind != TypeKind::Tuple) {
        reportError("Cannot unpack non-tuple type '" + info.name + "'", span);
        return;
    }

    const size_t nTargets = stmt.targets.size();
    const size_t nElems = info.elements.size();

    if (nTargets > nElems) {
        reportError("Tuple unpacking has " + std::to_string(nTargets) +
                    " variables, but tuple '" + info.name + "' only has " + std::to_string(nElems) + " elements", span);
        return;
    }
    if (fullSplit && nTargets != nElems) {
        reportError("'*full-split' requires unpacking all " + std::to_string(nElems) +
                    " tuple elements, got " + std::to_string(nTargets), span);
        return;
    }

    std::vector<TypeID> targetTypes;
    targetTypes.reserve(nTargets);

    for (size_t i = 0; i < nTargets; ++i) {
        TypeID inferred = info.elements[i];
        if (i + 1 == nTargets && nTargets < nElems) {
            std::vector<TypeID> rem(info.elements.begin() + static_cast<ptrdiff_t>(i), info.elements.end());
            inferred = ctx_.types.getOrCreateTuple(std::move(rem));
        }

        TypeID varType = inferred;
        if (stmt.targets[i].type) {
            varType = resolveTypeRef(*stmt.targets[i].type);
            if (!isAssignableWithHierarchy(varType, inferred)) {
                reportError("Tuple element " + std::to_string(i) + " of type '" + ctx_.types.get(inferred).name +
                            "' cannot be unpacked into '" + ctx_.types.get(varType).name + "'",
                            stmt.targets[i].span);
            }
        }

        targetTypes.push_back(varType);
        declareLocal(LocalSymbol{
            .name = stmt.targets[i].name,
            .type = varType,
            .color = ctx_.types.isValueType(varType) ? MemoryColor::Value :
                     ((currentMethod_ && currentMethod_->isNoGc) ? MemoryColor::Scoped : MemoryColor::Safe),
            .isLock = false,
            .isParam = false,
            .slotIndex = nextSlot_++,
            .declSpan = stmt.targets[i].span
        });
    }

    ctx_.tupleUnpackTypes[&stmt] = std::move(targetTypes);
}

void TypeChecker::checkFieldInits(TypeID targetType,
                                  const std::vector<frontend::CallArg>& inits,
                                  core::Span span) {
    if (inits.empty() || targetType == kErrorType) return;
    const TypeID baseType = ctx_.types.unwrapExact(targetType);
    const ClassSymbol* cls = findClassByType(baseType);
    if (!cls || cls->isEnum) {
        reportError("Field initializer block '{ ... }' requires a class or frame type, got '" +
                    ctx_.types.get(targetType).name + "'", span);
        for (const auto& a : inits) {
            if (a.value) (void)checkExpr(*a.value);
        }
        return;
    }
    bool hasExplicitCtor = false;
    for (const auto& m : cls->methods) {
        if (m.decl && m.decl->isConstructor) {
            hasExplicitCtor = true;
            break;
        }
    }
    std::unordered_set<std::string_view> seenFields;
    for (const auto& a : inits) {
        const TypeID valType = a.value ? checkExpr(*a.value) : kErrorType;
        if (!a.name) continue;
        if (!seenFields.insert(*a.name).second) {
            reportError("Duplicate field '" + std::string(*a.name) + "' in initializer block", a.span);
            continue;
        }
        const FieldSig* f = findFieldInHierarchy(baseType, *a.name);
        if (!f) {
            reportError("Type '" + ctx_.types.get(baseType).name + "' has no field named '" +
                        std::string(*a.name) + "'", a.span);
            continue;
        }
        if (f->isClassManage) {
            reportError("Cannot initialize static ('class-manage') field '" + std::string(*a.name) +
                        "' in initializer block", a.span);
            continue;
        }
        if (f->isLock && hasExplicitCtor) {
            reportError("Cannot modify 'lock' field '" + std::string(*a.name) +
                        "' in initializer block because '" + ctx_.types.get(baseType).name +
                        "' declares an explicit constructor; pass values via 'new' constructor arguments", a.span);
            continue;
        }
        if (valType != kErrorType && !isAssignableWithHierarchy(f->type, valType)) {
            reportError("Cannot initialize field '" + std::string(*a.name) + "' of type '" +
                        ctx_.types.get(f->type).name + "' with '" + ctx_.types.get(valType).name + "'", a.span);
        }
    }
}

TypeID TypeChecker::checkCopyExpr(const frontend::CopyExpr& expr) {
    bool isDirectIdent = false;
    const frontend::Expr* op = expr.operand.get();
    while (op) {
        if (const auto* grp = std::get_if<frontend::GroupingExpr>(&op->node)) {
            op = grp->inner.get();
        } else {
            isDirectIdent = std::holds_alternative<frontend::IdentExpr>(op->node);
            break;
        }
    }
    struct CopyDepthGuard {
        uint32_t& d;
        bool active;
        ~CopyDepthGuard() { if (active) --d; }
    } copyGuard{inCopyOperandDepth_, isDirectIdent};
    if (isDirectIdent) ++inCopyOperandDepth_;
    const TypeID t = checkExpr(*expr.operand);
    if (!expr.fieldInits.empty()) {
        checkFieldInits(t, expr.fieldInits, expr.operand ? expr.operand->span : core::Span{});
    }
    return t;
}

TypeID TypeChecker::checkWaitExpr(const frontend::WaitExpr& expr, core::Span span) {
    const TypeID opType = checkExpr(*expr.operand);
    if (opType == kErrorType) return kErrorType;
    const TypeInfo& info = ctx_.types.get(opType);
    if (info.kind != TypeKind::Incoming) {
        reportError("'wait' requires an 'Incoming<T>' value, got '" + info.name + "'", span);
        return kErrorType;
    }
    return info.inner;
}

void TypeChecker::markConcurrencyMoveIfNeeded(const frontend::Expr& argExpr, TypeID argType) {
    if (argType == kErrorType || ctx_.types.isValueType(argType) || isHandleType(argType)) return;
    const frontend::Expr* cur = &argExpr;
    while (const auto* grp = std::get_if<frontend::GroupingExpr>(&cur->node)) {
        cur = grp->inner.get();
    }
    if (const auto* id = std::get_if<frontend::IdentExpr>(&cur->node)) {
        if (LocalSymbol* sym = resolveLocal(id->name)) {
            const ClassSymbol* cls = findClassByType(argType);
            const bool hasPhases = cls && !cls->phases.empty();
            if (sym->color == MemoryColor::Scoped || hasPhases) {
                sym->isMoved = true;
                invalidateBoolFactsFor(sym->name);
            }
        }
    }
}

std::optional<TypeID> TypeChecker::checkConcurrencyMethod(TypeID objType,
                                                          std::string_view methodName,
                                                          const std::vector<frontend::CallArg>& args,
                                                          const std::vector<TypeID>& argTypes,
                                                          core::Span span) {
    TypeID baseObjType = ctx_.types.unwrapExact(objType);
    if (ctx_.types.get(baseObjType).kind == TypeKind::NonNull) {
        baseObjType = ctx_.types.get(baseObjType).inner;
    }
    const TypeInfo& info = ctx_.types.get(baseObjType);
    if (info.kind == TypeKind::Channel) {
        if (methodName == "send") {
            if (args.size() != 1) {
                reportError("'Channel.send' expects 1 argument, got " + std::to_string(args.size()), span);
            } else if (!isAssignableWithHierarchy(info.inner, argTypes[0])) {
                reportError("'Channel<" + ctx_.types.get(info.inner).name + ">.send' expects '" +
                            ctx_.types.get(info.inner).name + "', got '" +
                            ctx_.types.get(argTypes[0]).name + "'", args[0].span);
            } else {
                markConcurrencyMoveIfNeeded(*args[0].value, argTypes[0]);
            }
            return kNoneType;
        }
        if (methodName == "receive") {
            if (!args.empty()) reportError("'Channel.receive' takes no arguments", span);
            return info.inner;
        }
        if (methodName == "tryReceive") {
            if (!args.empty()) reportError("'Channel.tryReceive' takes no arguments", span);
            return ctx_.types.getOrCreateNullable(info.inner);
        }
        if (methodName == "close") {
            if (!args.empty()) reportError("'Channel.close' takes no arguments", span);
            return kNoneType;
        }
        if (methodName == "isClosed") {
            if (!args.empty()) reportError("'Channel.isClosed' takes no arguments", span);
            return kBoolType;
        }
        if (methodName == "size") {
            if (!args.empty()) reportError("'Channel.size' takes no arguments", span);
            return kIntType;
        }
        return std::nullopt;
    }
    if (info.kind == TypeKind::RawPointer) {
        if (methodName == "isNull") {
            if (!args.empty()) reportError("'RawPointer.isNull' takes no arguments", span);
            return kBoolType;
        }
        if (methodName == "address") {
            if (!args.empty()) reportError("'RawPointer.address' takes no arguments", span);
            return kUlongType;
        }
        if (methodName == "read") {
            if (!args.empty()) reportError("'RawPointer.read' takes no arguments", span);
            return info.inner;
        }
        if (methodName == "write") {
            if (args.size() != 1) {
                reportError("'RawPointer.write' expects 1 argument", span);
            } else if (!isAssignableWithHierarchy(info.inner, argTypes[0])) {
                reportError("'RawPointer<" + ctx_.types.get(info.inner).name + ">.write' expects '" +
                            ctx_.types.get(info.inner).name + "', got '" +
                            ctx_.types.get(argTypes[0]).name + "'", args[0].span);
            }
            return kNoneType;
        }
        if (methodName == "offset") {
            if (args.size() != 1) {
                reportError("'RawPointer.offset' expects 1 integer argument", span);
            } else if (!ctx_.types.isInteger(argTypes[0])) {
                reportError("'RawPointer.offset' expects an integer, got '" +
                            ctx_.types.get(argTypes[0]).name + "'", args[0].span);
            }
            return objType;
        }
        if (methodName == "free") {
            if (!args.empty()) reportError("'RawPointer.free' takes no arguments", span);
            return kNoneType;
        }
        return std::nullopt;
    }
    if (info.kind == TypeKind::Shared) {
        if (methodName == "clone") {
            if (!args.empty()) reportError("'Shared.clone' takes no arguments", span);
            return objType;
        }
        if (methodName == "get") {
            if (!args.empty()) reportError("'Shared.get' takes no arguments", span);
            return info.inner;
        }
        if (methodName == "refCount") {
            if (!args.empty()) reportError("'Shared.refCount' takes no arguments", span);
            return kIntType;
        }
        return std::nullopt;
    }
    if (info.kind == TypeKind::Incoming) {
        auto checkOptionalPool = [&](size_t poolIdx, std::string_view mname) {
            if (args.size() > poolIdx) {
                const TypeID pT = argTypes[poolIdx];
                bool ok = false;
                if (const ClassSymbol* pCls = findClassByType(pT); pCls && pCls->decl) {
                    if (pCls->decl->name == "ThreadPool" || pCls->decl->name == "Executor") ok = true;
                }
                if (!ok) {
                    reportError("'Incoming." + std::string(mname) + "' optional executor argument must be 'ThreadPool' or 'Executor'",
                                args[poolIdx].span);
                }
            }
        };
        if (methodName == "wait") {
            if (!args.empty()) reportError("'Incoming.wait' takes no arguments", span);
            return info.inner;
        }
        if (methodName == "waitTimeout") {
            if (args.size() != 1) reportError("'Incoming.waitTimeout' expects 1 timeout (ms) argument", span);
            return info.inner;
        }
        if (methodName == "orTimeout") {
            if (args.size() != 1) reportError("'Incoming.orTimeout' expects 1 timeout (ms) argument", span);
            return objType;
        }
        if (methodName == "isReady") {
            if (!args.empty()) reportError("'Incoming.isReady' takes no arguments", span);
            return kBoolType;
        }
        if (methodName == "isFailed") {
            if (!args.empty()) reportError("'Incoming.isFailed' takes no arguments", span);
            return kBoolType;
        }
        if (methodName == "cancel") {
            if (!args.empty()) reportError("'Incoming.cancel' takes no arguments", span);
            return kBoolType;
        }
        if (methodName == "isCancelled") {
            if (!args.empty()) reportError("'Incoming.isCancelled' takes no arguments", span);
            return kBoolType;
        }
        if (methodName == "complete") {
            if (info.inner == kNoneType) {
                if (!args.empty()) reportError("'Incoming<none>.complete' takes no arguments", span);
            } else if (args.size() != 1) {
                reportError("'Incoming.complete' expects 1 argument, got " + std::to_string(args.size()), span);
            } else if (!isAssignableWithHierarchy(info.inner, argTypes[0])) {
                reportError("'Incoming<" + ctx_.types.get(info.inner).name + ">.complete' expects '" +
                            ctx_.types.get(info.inner).name + "', got '" +
                            ctx_.types.get(argTypes[0]).name + "'", args[0].span);
            }
            return kBoolType;
        }
        if (methodName == "fail") {
            if (args.size() != 1) {
                reportError("'Incoming.fail' expects 1 string message argument", span);
            } else if (argTypes[0] != kStringType) {
                reportError("'Incoming.fail' expects 'string', got '" +
                            ctx_.types.get(argTypes[0]).name + "'", args[0].span);
            }
            return kBoolType;
        }
        if (methodName == "then") {
            if (args.empty() || args.size() > 2) {
                reportError("'Incoming.then' expects 1 or 2 arguments (fn[, pool])", span);
                return ctx_.types.getOrCreateIncoming(kAnyType);
            }
            checkOptionalPool(1, "then");
            TypeID retInner = kAnyType;
            if (const ClassSymbol* fCls = findClassByType(argTypes[0])) {
                for (const auto& m : fCls->methods) {
                    if (m.name == "apply") { retInner = m.returnType; break; }
                }
            }
            if (retInner == kAnyType && args[0].value) {
                if (const auto* lam = std::get_if<frontend::LambdaExpr>(&args[0].value->node);
                    lam && !lam->methods.empty()) {
                    if (lam->methods[0].exprBody) {
                        if (auto eit = ctx_.exprTypes.find(lam->methods[0].exprBody.get());
                            eit != ctx_.exprTypes.end() && eit->second != kErrorType && eit->second != kNoneType) {
                            retInner = ctx_.types.materialize(eit->second);
                        }
                    } else if (lam->methods[0].body) {
                        std::function<TypeID(const frontend::Stmt*)> findRet = [&](const frontend::Stmt* st) -> TypeID {
                            if (!st) return kErrorType;
                            if (const auto* rs = std::get_if<frontend::ReturnStmt>(&st->node)) {
                                if (!rs->values.empty() && rs->values[0]) {
                                    if (auto eit = ctx_.exprTypes.find(rs->values[0].get());
                                        eit != ctx_.exprTypes.end() && eit->second != kErrorType && eit->second != kNoneType) {
                                        return ctx_.types.materialize(eit->second);
                                    }
                                }
                                return kNoneType;
                            }
                            if (const auto* blk = std::get_if<frontend::BlockStmt>(&st->node)) {
                                for (const auto& s : blk->statements) {
                                    const TypeID r = findRet(s.get());
                                    if (r != kErrorType) return r;
                                }
                            } else if (const auto* iff = std::get_if<frontend::IfStmt>(&st->node)) {
                                for (const auto& br : iff->branches) {
                                    const TypeID r = findRet(br.body.get());
                                    if (r != kErrorType) return r;
                                }
                                if (const TypeID r = findRet(iff->elseBranch.get()); r != kErrorType) return r;
                            }
                            return kErrorType;
                        };
                        const TypeID blkRet = findRet(lam->methods[0].body.get());
                        if (blkRet != kErrorType) retInner = blkRet;
                    }
                }
            }
            return ctx_.types.getOrCreateIncoming(retInner);
        }
        if (methodName == "thenCompose") {
            if (args.empty() || args.size() > 2) {
                reportError("'Incoming.thenCompose' expects 1 or 2 arguments (fn[, pool])", span);
                return ctx_.types.getOrCreateIncoming(kAnyType);
            }
            checkOptionalPool(1, "thenCompose");
            TypeID retInner = kAnyType;
            if (const ClassSymbol* fCls = findClassByType(argTypes[0])) {
                for (const auto& m : fCls->methods) {
                    if (m.name == "apply") {
                        const TypeInfo& rInfo = ctx_.types.get(m.returnType);
                        if (rInfo.kind == TypeKind::Incoming) retInner = rInfo.inner;
                        else reportError("'Incoming.thenCompose' callback must return 'Incoming<U>'", args[0].span);
                        break;
                    }
                }
            }
            return ctx_.types.getOrCreateIncoming(retInner);
        }
        if (methodName == "thenAccept") {
            if (args.empty() || args.size() > 2) {
                reportError("'Incoming.thenAccept' expects 1 or 2 arguments (consumer[, pool])", span);
            }
            checkOptionalPool(1, "thenAccept");
            return ctx_.types.getOrCreateIncoming(kNoneType);
        }
        if (methodName == "catchError") {
            if (args.empty() || args.size() > 2) {
                reportError("'Incoming.catchError' expects 1 or 2 arguments (handler[, pool])", span);
            }
            checkOptionalPool(1, "catchError");
            return objType;
        }
        if (methodName == "whenComplete") {
            if (args.empty() || args.size() > 2) {
                reportError("'Incoming.whenComplete' expects 1 or 2 arguments (biConsumer[, pool])", span);
            }
            checkOptionalPool(1, "whenComplete");
            return objType;
        }
        if (methodName == "handle") {
            if (args.empty() || args.size() > 2) {
                reportError("'Incoming.handle' expects 1 or 2 arguments (biFunction[, pool])", span);
                return ctx_.types.getOrCreateIncoming(kAnyType);
            }
            checkOptionalPool(1, "handle");
            TypeID retInner = kAnyType;
            if (const ClassSymbol* fCls = findClassByType(argTypes[0])) {
                for (const auto& m : fCls->methods) {
                    if (m.name == "apply") { retInner = m.returnType; break; }
                }
            }
            if (retInner == kAnyType && args[0].value) {
                if (const auto* lam = std::get_if<frontend::LambdaExpr>(&args[0].value->node);
                    lam && !lam->methods.empty()) {
                    if (lam->methods[0].exprBody) {
                        if (auto eit = ctx_.exprTypes.find(lam->methods[0].exprBody.get());
                            eit != ctx_.exprTypes.end() && eit->second != kErrorType && eit->second != kNoneType) {
                            retInner = ctx_.types.materialize(eit->second);
                        }
                    } else if (lam->methods[0].body) {
                        std::function<TypeID(const frontend::Stmt*)> findRet = [&](const frontend::Stmt* st) -> TypeID {
                            if (!st) return kErrorType;
                            if (const auto* rs = std::get_if<frontend::ReturnStmt>(&st->node)) {
                                if (!rs->values.empty() && rs->values[0]) {
                                    if (auto eit = ctx_.exprTypes.find(rs->values[0].get());
                                        eit != ctx_.exprTypes.end() && eit->second != kErrorType && eit->second != kNoneType) {
                                        return ctx_.types.materialize(eit->second);
                                    }
                                }
                                return kNoneType;
                            }
                            if (const auto* blk = std::get_if<frontend::BlockStmt>(&st->node)) {
                                for (const auto& s : blk->statements) {
                                    const TypeID r = findRet(s.get());
                                    if (r != kErrorType) return r;
                                }
                            } else if (const auto* iff = std::get_if<frontend::IfStmt>(&st->node)) {
                                for (const auto& br : iff->branches) {
                                    const TypeID r = findRet(br.body.get());
                                    if (r != kErrorType) return r;
                                }
                                if (const TypeID r = findRet(iff->elseBranch.get()); r != kErrorType) return r;
                            }
                            return kErrorType;
                        };
                        const TypeID blkRet = findRet(lam->methods[0].body.get());
                        if (blkRet != kErrorType) retInner = blkRet;
                    }
                }
            }
            return ctx_.types.getOrCreateIncoming(retInner);
        }
        if (methodName == "thenCombine") {
            if (args.size() < 2 || args.size() > 3) {
                reportError("'Incoming.thenCombine' expects 2 or 3 arguments (other, biFunction[, pool])", span);
                return ctx_.types.getOrCreateIncoming(kAnyType);
            }
            if (ctx_.types.get(argTypes[0]).kind != TypeKind::Incoming) {
                reportError("'Incoming.thenCombine' first argument must be 'Incoming<U>'", args[0].span);
            }
            checkOptionalPool(2, "thenCombine");
            TypeID retInner = kAnyType;
            if (const ClassSymbol* fCls = findClassByType(argTypes[1])) {
                for (const auto& m : fCls->methods) {
                    if (m.name == "apply") { retInner = m.returnType; break; }
                }
            }
            return ctx_.types.getOrCreateIncoming(retInner);
        }
        return std::nullopt;
    }
    return std::nullopt;
}

TypeID TypeChecker::checkExceptionalWrapExpr(const frontend::ExceptionalWrapExpr& expr,
                                             core::Span  ,
                                             TypeID expectedType) {
    TypeID innerExpected = expectedType;
    if (ctx_.types.get(expectedType).kind == TypeKind::Exceptional) {
        innerExpected = ctx_.types.get(expectedType).inner;
    }
    ++tryDepth_;
    const TypeID innerType = checkExpr(*expr.inner, innerExpected);
    --tryDepth_;
    if (innerType == kErrorType) return kErrorType;
    return ctx_.types.getOrCreateExceptional(innerType);
}

void TypeChecker::markTemplateLambdaCapturesUsed(const frontend::LambdaExpr& expr) {
    std::vector<std::unordered_set<std::string_view>> localShadowStack;
    auto isShadowed = [&](std::string_view name) -> bool {
        for (const auto& s : localShadowStack) {
            if (s.contains(name)) return true;
        }
        return false;
    };
    std::function<void(const frontend::Stmt*)> walkStmt;
    auto walkExpr = [&](auto&& selfE, const frontend::Expr* ex) -> void {
        if (!ex) return;
        std::visit(Overloaded{
            [&](const frontend::IdentExpr& id) {
                if (id.name == "this" || isShadowed(id.name)) return;
                if (LocalSymbol* sym = resolveLocal(id.name)) {
                    sym->isUsed = true;
                }
            },
            [&](const frontend::GroupingExpr& g) { selfE(selfE, g.inner.get()); },
            [&](const frontend::UnaryExpr& u) { selfE(selfE, u.operand.get()); },
            [&](const frontend::BinaryExpr& b) { selfE(selfE, b.left.get()); selfE(selfE, b.right.get()); },
            [&](const frontend::TernaryExpr& t) { selfE(selfE, t.condition.get()); selfE(selfE, t.thenExpr.get()); selfE(selfE, t.elseExpr.get()); },
            [&](const frontend::MemberExpr& m) { selfE(selfE, m.object.get()); },
            [&](const frontend::IndexExpr& ix) { selfE(selfE, ix.object.get()); selfE(selfE, ix.index.get()); },
            [&](const frontend::CallExpr& c) {
                selfE(selfE, c.callee.get());
                for (const auto& a : c.args) selfE(selfE, a.value.get());
            },
            [&](const frontend::CastExpr& c) { selfE(selfE, c.expr.get()); },
            [&](const frontend::ArrayLiteralExpr& a) { for (const auto& el : a.elements) selfE(selfE, el.get()); },
            [&](const frontend::TupleExpr& te)       { for (const auto& el : te.elements) selfE(selfE, el.get()); },
            [&](const frontend::CopyExpr& c) {
                selfE(selfE, c.operand.get());
                for (const auto& a : c.fieldInits) selfE(selfE, a.value.get());
            },
            [&](const frontend::NewExpr& n) {
                selfE(selfE, n.arraySize.get());
                for (const auto& a : n.fieldInits) selfE(selfE, a.value.get());
            },
            [&](const frontend::WaitExpr& w) { selfE(selfE, w.operand.get()); },
            [&](const frontend::FunExpr& f) { selfE(selfE, f.target.get()); },
            [&](const frontend::ExceptionalWrapExpr& ew) { selfE(selfE, ew.inner.get()); },
            [&](const frontend::CascadeExpr& cas) {
                selfE(selfE, cas.target.get());
                selfE(selfE, cas.assignRhs.get());
                for (const auto& a : cas.args) selfE(selfE, a.value.get());
            },
            [&](const frontend::RangeExpr& r) { selfE(selfE, r.start.get()); selfE(selfE, r.end.get()); },
            [&](const frontend::WhenExpr& w) {
                selfE(selfE, w.subject.get());
                for (const auto& br : w.branches) {
                    selfE(selfE, br.guard.get());
                    selfE(selfE, br.exprBody.get());
                    if (walkStmt) walkStmt(br.body.get());
                }
            },
            [&](const frontend::LambdaExpr& lam) {
                for (const auto& lm : lam.methods) {
                    localShadowStack.emplace_back(lm.params.begin(), lm.params.end());
                    selfE(selfE, lm.exprBody.get());
                    if (walkStmt) walkStmt(lm.body.get());
                    localShadowStack.pop_back();
                }
            },
            [&](const auto&) {}
        }, ex->node);
    };
    walkStmt = [&](const frontend::Stmt* st) -> void {
        if (!st) return;
        std::visit(Overloaded{
            [&](const frontend::BlockStmt& b) {
                localShadowStack.emplace_back();
                for (const auto& s : b.statements) walkStmt(s.get());
                localShadowStack.pop_back();
            },
            [&](const frontend::VarDeclStmt& v) {
                if (v.initializer) walkExpr(walkExpr, v.initializer.get());
                if (!localShadowStack.empty()) localShadowStack.back().insert(v.name);
            },
            [&](const frontend::ExprStmt& e) { walkExpr(walkExpr, e.expr.get()); },
            [&](const frontend::IfStmt& i) {
                for (const auto& br : i.branches) {
                    walkExpr(walkExpr, br.condition.get());
                    walkStmt(br.body.get());
                }
                walkStmt(i.elseBranch.get());
                walkStmt(i.afterBranch.get());
            },
            [&](const frontend::WhileStmt& w) { walkExpr(walkExpr, w.condition.get()); walkStmt(w.body.get()); },
            [&](const frontend::DoWhileStmt& w) { walkStmt(w.body.get()); walkExpr(walkExpr, w.condition.get()); },
            [&](const frontend::ForCStmt& fc) {
                localShadowStack.emplace_back();
                walkStmt(fc.init.get());
                walkExpr(walkExpr, fc.condition.get());
                walkExpr(walkExpr, fc.step.get());
                walkStmt(fc.body.get());
                localShadowStack.pop_back();
            },
            [&](const frontend::ForInStmt& fi) {
                walkExpr(walkExpr, fi.startOrIterable.get());
                walkExpr(walkExpr, fi.rangeEnd.get());
                walkExpr(walkExpr, fi.step.get());
                localShadowStack.emplace_back();
                localShadowStack.back().insert(fi.varName);
                walkStmt(fi.body.get());
                localShadowStack.pop_back();
            },
            [&](const frontend::TryStmt& tr) {
                walkStmt(tr.body.get());
                for (const auto& cb : tr.catches) {
                    walkExpr(walkExpr, cb.condition.get());
                    walkStmt(cb.body.get());
                }
                walkStmt(tr.elseBranch.get());
                walkStmt(tr.afterBranch.get());
            },
            [&](const frontend::ArenaStmt& ar) { walkExpr(walkExpr, ar.sizeExpr.get()); walkStmt(ar.body.get()); },
            [&](const frontend::DeleteStmt& dl) { walkExpr(walkExpr, dl.target.get()); },
            [&](const frontend::WhenStmt& ws) {
                walkExpr(walkExpr, ws.subject.get());
                for (const auto& br : ws.branches) {
                    walkExpr(walkExpr, br.guard.get());
                    walkExpr(walkExpr, br.exprBody.get());
                    walkStmt(br.body.get());
                }
            },
            [&](const frontend::TupleUnpackStmt& tu) {
                walkExpr(walkExpr, tu.initializer.get());
                if (!localShadowStack.empty()) {
                    for (const auto& tg : tu.targets) localShadowStack.back().insert(tg.name);
                }
            },
            [&](const frontend::ReturnStmt& r) { for (const auto& v : r.values) walkExpr(walkExpr, v.get()); },
            [&](const frontend::DeferStmt& d) { walkStmt(d.body.get()); },
            [&](const frontend::EnsureStmt& e) { walkExpr(walkExpr, e.condition.get()); },
            [&](const auto&) {}
        }, st->node);
    };
    for (const auto& lm : expr.methods) {
        localShadowStack.emplace_back(lm.params.begin(), lm.params.end());
        walkExpr(walkExpr, lm.exprBody.get());
        walkStmt(lm.body.get());
        localShadowStack.pop_back();
    }
}

TypeID TypeChecker::tryResolveMethodRef(const frontend::Expr& exprNode,
                                          TypeID ownerType,
                                          std::string_view methodName,
                                          TypeID expectedType,
                                          bool allowInstance,
                                          bool allowStatic,
                                          bool isImplicitThis) {
    if (expectedType == kErrorType) return kErrorType;
    TypeID innerExpected = ctx_.types.unwrapExact(expectedType);
    if (ctx_.types.get(innerExpected).kind == TypeKind::Nullable) {
        innerExpected = ctx_.types.unwrapExact(ctx_.types.get(innerExpected).inner);
    }
    const ClassSymbol* targetContract = findClassByType(innerExpected);
    if (!targetContract || !targetContract->isContract) return kErrorType;

    std::vector<const MethodSig*> requiredMethods;
    auto collectEmbody = [&](auto&& self, const ClassSymbol* cs) -> void {
        if (!cs) return;
        for (const TypeID b : cs->bases) self(self, findClassByType(b));
        for (const auto& m : cs->methods) {
            if (m.isEmbody) requiredMethods.push_back(&m);
        }
    };
    collectEmbody(collectEmbody, targetContract);
    if (requiredMethods.size() != 1) return kErrorType;
    const MethodSig* contractSig = requiredMethods[0];

    const auto cands = collectMethodCandidates(ownerType, methodName, std::nullopt);
    for (const MethodSig* cand : cands) {
        if (!cand) continue;
        if (cand->isClassManage && !allowStatic) continue;
        if (!cand->isClassManage && !allowInstance) continue;
        if (cand->params.size() != contractSig->params.size()) continue;
        bool paramsOk = true;
        for (size_t i = 0; i < cand->params.size(); ++i) {
            if (!isAssignableWithHierarchy(cand->params[i].type, contractSig->params[i].type)) {
                paramsOk = false;
                break;
            }
        }
        if (!paramsOk) continue;
        if (contractSig->returnType != kNoneType &&
            !isAssignableWithHierarchy(contractSig->returnType, cand->returnType)) {
            continue;
        }
        ctx_.methodRefTargets[&exprNode] = SemaContext::MethodRefTarget{
            .targetContractType = innerExpected,
            .contractMethod = contractSig,
            .targetMethod = cand,
            .ownerClassType = ownerType,
            .isImplicitThis = isImplicitThis,
            .isStatic = cand->isClassManage
        };
        return innerExpected;
    }
    return kErrorType;
}

TypeID TypeChecker::checkLambdaExpr(const frontend::LambdaExpr& expr, core::Span span, TypeID expectedType) {
    const ClassSymbol* targetContract = findClassByType(expectedType);
    if (!targetContract || !targetContract->isContract) {
        reportError("Lambda expression requires an expected 'lambda-contract' or 'contract' type", span);
        return kErrorType;
    }
    if (targetContract->fqn == "kinet.core.CodeBlock" ||
        targetContract->fqn == "kinet.core.CodePredicate" ||
        targetContract->fqn == "kinet.core.CodeExpr") {
        markTemplateLambdaCapturesUsed(expr);
        ctx_.lambdaTargets[&expr] = expectedType;
        return expectedType;
    }

    std::vector<const MethodSig*> requiredMethods;
    auto collectEmbody = [&](auto&& self, const ClassSymbol* cs) -> void {
        if (!cs) return;
        for (const TypeID b : cs->bases) self(self, findClassByType(b));
        for (const auto& m : cs->methods) {
            if (m.isEmbody) requiredMethods.push_back(&m);
        }
    };
    collectEmbody(collectEmbody, targetContract);

    if (expr.methods.size() == 1 && !expr.methods[0].name.has_value()) {
        if (requiredMethods.size() != 1) {
            reportError("Single unnamed lambda requires a contract with 1 abstract method, but '" +
                        std::string(targetContract->decl->name) + "' has " + std::to_string(requiredMethods.size()), span);
            return kErrorType;
        }
        const MethodSig* sig = requiredMethods[0];
        const auto& lm = expr.methods[0];
        if (lm.params.size() != sig->params.size()) {
            reportError("Lambda expects " + std::to_string(sig->params.size()) +
                        " parameter(s), got " + std::to_string(lm.params.size()), lm.span);
            return kErrorType;
        }
        lambdaScopeStack_.push_back(scopes_.size());
        pushScope();
        for (size_t i = 0; i < lm.params.size(); ++i) {
            declareLocal(LocalSymbol{
                .name = lm.params[i],
                .type = sig->params[i].type,
                .color = ctx_.types.isValueType(sig->params[i].type) ? MemoryColor::Value : MemoryColor::BorrowLink,
                .isLock = false,
                .isParam = true,
                .isUsed = true,
                .slotIndex = nextSlot_++,
                .declSpan = lm.span
            });
        }
        MethodSig* savedMethod = currentMethod_;
        MethodSig synthSig = *sig;
        if (!synthSig.isNoGc && ((savedMethod && savedMethod->isNoGc) || (currentClass_ && currentClass_->isNoGc))) {
            synthSig.isNoGc = true;
        }
        currentMethod_ = &synthSig;
        if (lm.exprBody) {
            const TypeID rt = checkExpr(*lm.exprBody, sig->returnType);
            if (sig->returnType != kNoneType && !isAssignableWithHierarchy(sig->returnType, rt)) {
                reportError("Lambda return type mismatch: expected '" + ctx_.types.get(sig->returnType).name +
                            "', got '" + ctx_.types.get(rt).name + "'", lm.exprBody->span);
            }
        } else if (lm.body) {
            checkStmt(*lm.body);
        }
        currentMethod_ = savedMethod;
        popScope();
        lambdaScopeStack_.pop_back();
    } else {
        std::unordered_set<std::string_view> implemented;
        for (const auto& lm : expr.methods) {
            if (!lm.name) {
                reportError("Multi-method lambda entries must be named (`methodName: [args] => ...`)", lm.span);
                continue;
            }
            const MethodSig* sig = nullptr;
            for (const MethodSig* rm : requiredMethods) {
                if (rm->name == *lm.name) { sig = rm; break; }
            }
            if (!sig) {
                reportError("Contract '" + std::string(targetContract->decl->name) +
                            "' has no abstract method '" + std::string(*lm.name) + "'", lm.span);
                continue;
            }
            implemented.insert(*lm.name);
            if (lm.params.size() != sig->params.size()) {
                reportError("Lambda method '" + std::string(*lm.name) + "' expects " +
                            std::to_string(sig->params.size()) + " parameter(s), got " +
                            std::to_string(lm.params.size()), lm.span);
                continue;
            }
            lambdaScopeStack_.push_back(scopes_.size());
            pushScope();
            for (size_t i = 0; i < lm.params.size(); ++i) {
                declareLocal(LocalSymbol{
                    .name = lm.params[i],
                    .type = sig->params[i].type,
                    .color = ctx_.types.isValueType(sig->params[i].type) ? MemoryColor::Value : MemoryColor::BorrowLink,
                    .isLock = false,
                    .isParam = true,
                    .isUsed = true,
                    .slotIndex = nextSlot_++,
                    .declSpan = lm.span
                });
            }
            MethodSig* savedMethod = currentMethod_;
            MethodSig synthSig = *sig;
            currentMethod_ = &synthSig;
            if (lm.exprBody) {
                const TypeID rt = checkExpr(*lm.exprBody, sig->returnType);
                if (sig->returnType != kNoneType && !isAssignableWithHierarchy(sig->returnType, rt)) {
                    reportError("Lambda method '" + std::string(*lm.name) + "' expects '" +
                                ctx_.types.get(sig->returnType).name + "', got '" +
                                ctx_.types.get(rt).name + "'", lm.exprBody->span);
                }
            } else if (lm.body) {
                checkStmt(*lm.body);
            }
            currentMethod_ = savedMethod;
            popScope();
            lambdaScopeStack_.pop_back();
        }
        for (const MethodSig* rm : requiredMethods) {
            if (!implemented.contains(rm->name)) {
                reportError("Lambda does not implement required method '" + std::string(rm->name) +
                            "' of '" + std::string(targetContract->decl->name) + "'", span);
            }
        }
    }

    ctx_.lambdaTargets[&expr] = expectedType;
    return expectedType;
}

TypeID TypeChecker::checkLoopExpr(const frontend::LoopExpr& expr, core::Span span, TypeID expectedType) {
    checkStmt(*expr.loop);
    if (expectedType == kBoolType) return kBoolType;
    if (expectedType == kIntType)  return kIntType;
    if (expectedType != kErrorType && expectedType != kAnyType) {
        reportError("Loop expression produces 'bool' or 'int', cannot assign to '" +
                    ctx_.types.get(expectedType).name + "'", span);
        return kErrorType;
    }
    return kLoopResultType;
}

const FieldSig* TypeChecker::findFieldInHierarchy(TypeID receiverType, std::string_view name) const noexcept {
    std::unordered_set<TypeID> visited;
    auto findRec = [&](auto&& self, TypeID tid) -> const FieldSig* {
        const TypeID base = ctx_.types.unwrapExact(tid);
        const TypeInfo& info = ctx_.types.get(base);
        if (info.kind == TypeKind::Intersection) {
            for (const TypeID elem : info.elements) {
                if (const FieldSig* found = self(self, elem)) return found;
            }
            return nullptr;
        }
        if (!visited.insert(base).second) return nullptr;
        const ClassSymbol* cls = findClassByType(base);
        if (!cls) return nullptr;
        if (auto it = cls->fields.find(name); it != cls->fields.end()) return &it->second;
        for (const TypeID b : cls->bases) {
            if (const FieldSig* found = self(self, b)) return found;
        }
        return nullptr;
    };
    return findRec(findRec, receiverType);
}

bool TypeChecker::checkMemberVisibility(TypeID ownerTypeId,
                                        std::string_view ownerName,
                                        const std::string& accessModifier,
                                        std::string_view memberName,
                                        core::Span span) {
    if (accessModifier.empty() || accessModifier == "public") return true;
    const TypeID cleanOwner = ctx_.types.unwrapExact(ownerTypeId);
    if (cleanOwner == kErrorType) return true;
    const ClassSymbol* ownerCls = findClassByType(cleanOwner);
    if (ownerCls && (ownerCls->isContract || ownerCls->isFrame || ownerCls->isEnum ||
                     ownerCls->isMark || ownerCls->isTemplate || ownerCls->isLambdaContract)) {
        return true;
    }
    if (accessModifier == "private") {
        if (currentClass_ && ctx_.types.unwrapExact(currentClass_->typeId) == cleanOwner) return true;
    } else if (accessModifier == "protected") {
        if (currentClass_) {
            const TypeID curTid = ctx_.types.unwrapExact(currentClass_->typeId);
            if (curTid == cleanOwner || isSubtypeOf(curTid, cleanOwner)) return true;
        }
    } else if (accessModifier == "package-protected") {
        if (currentClass_ && ownerCls && currentClass_->namespaceName == ownerCls->namespaceName) return true;
    } else if (accessModifier == "project-protected") {
        if (currentClass_ && ownerCls) {
            const bool curStd = currentClass_->namespaceName == "kinet" ||
                                currentClass_->namespaceName.rfind("kinet.", 0) == 0;
            const bool ownStd = ownerCls->namespaceName == "kinet" ||
                                ownerCls->namespaceName.rfind("kinet.", 0) == 0;
            if (curStd == ownStd) return true;
        }
    } else if (accessModifier == "api-protected") {
        if (currentClass_ && ownerCls) {
            if (ctx_.types.unwrapExact(currentClass_->typeId) == cleanOwner) return true;
            const bool curStd = currentClass_->namespaceName == "kinet" ||
                                currentClass_->namespaceName.rfind("kinet.", 0) == 0;
            const bool ownStd = ownerCls->namespaceName == "kinet" ||
                                ownerCls->namespaceName.rfind("kinet.", 0) == 0;
            if (curStd != ownStd) return true;
        }
    } else {
        return true;
    }
    reportError("Cannot access " + accessModifier + " member '" + std::string(memberName) +
                "' of '" + std::string(ownerName) + "'", span);
    return false;
}

std::vector<const MethodSig*> TypeChecker::collectMethodCandidates(
    TypeID receiverType,
    std::string_view name,
    std::optional<std::string_view> unifier) const {
    std::vector<const MethodSig*> result;
    std::unordered_set<const MethodSig*> seen;
    std::unordered_set<std::string> overriddenKeys;
    std::unordered_set<TypeID> visitedTypes;

    auto collectFrom = [&](auto&& self, TypeID tid) -> void {
        const TypeID base = ctx_.types.unwrapExact(tid);
        const TypeInfo& info = ctx_.types.get(base);
        if (info.kind == TypeKind::Intersection) {
            for (const TypeID elem : info.elements) self(self, elem);
            return;
        }
        if (!visitedTypes.insert(base).second) return;
        if (auto eit = ctx_.extensionMethods.find(info.name); eit != ctx_.extensionMethods.end()) {
            for (const MethodSig* em : eit->second) {
                if (em && em->name == name && (!unifier || em->unifier == *unifier) && seen.insert(em).second) {
                    result.push_back(em);
                }
            }
        }
        const ClassSymbol* cls = findClassByType(base);
        if (!cls) return;

        const size_t beforeCount = result.size();
        std::vector<std::string> currentClassKeys;
        for (const auto& m : cls->methods) {
            if (m.overrideQualifier.has_value()) continue;
            if (m.name == name && (!unifier || m.unifier == *unifier)) {
                std::string sigKey = std::string(m.name) + "^" + std::string(m.unifier) + "#";
                for (size_t i = 0; i < m.params.size(); ++i) {
                    if (i > 0) sigKey.push_back(',');
                    sigKey += std::to_string(m.params[i].type);
                }
                if (overriddenKeys.contains(sigKey)) continue;
                if (seen.insert(&m).second) {
                    result.push_back(&m);
                    currentClassKeys.push_back(std::move(sigKey));
                }
            }
        }
        for (auto& k : currentClassKeys) {
            overriddenKeys.insert(std::move(k));
        }
        if (name == "constructor" && result.size() > beforeCount) return;
        for (const TypeID b : cls->bases) self(self, b);
    };

    collectFrom(collectFrom, receiverType);
    return result;
}

std::optional<TypeChecker::ResolvedOverload> TypeChecker::matchOverloadArgs(
    const MethodSig& sig,
    const std::vector<frontend::CallArg>& args,
    const std::vector<TypeID>& argTypes,
    TypeID receiverType) {
    const size_t nParams = sig.params.size();
    std::vector<bool> bound(nParams, false);
    ResolvedOverload res;
    res.method = &sig;
    res.argToParam.assign(args.size(), -1);

    auto argAssignable = [&](TypeID paramType, const frontend::Expr& argExpr, TypeID argType) -> bool {
        if (receiverType != kErrorType) paramType = substituteSelf(paramType, receiverType);
        const TypeInfo& pInfo = ctx_.types.get(paramType);
        if (pInfo.kind == TypeKind::Phased &&
            ctx_.types.get(argType).kind != TypeKind::Phased) {
            if (const auto* id = std::get_if<frontend::IdentExpr>(&argExpr.node)) {
                for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
                    if (auto found = it->find(id->name); found != it->end()) {
                        if (found->second.currentPhaseMask != 0) {
                            return isAssignableWithHierarchy(pInfo.inner, argType) &&
                                   ((found->second.currentPhaseMask & ~pInfo.phaseMask) == 0);
                        }
                        break;
                    }
                }
            } else if (std::holds_alternative<frontend::NewExpr>(argExpr.node)) {
                return isAssignableWithHierarchy(pInfo.inner, argType) && ((1u & ~pInfo.phaseMask) == 0);
            }
        }
        return isAssignableWithHierarchy(paramType, argType);
    };

    const bool hasNamed = std::any_of(args.begin(), args.end(),
                                      [](const frontend::CallArg& a) { return a.name.has_value(); });
    if (!hasNamed && nParams > 0 &&
        ctx_.types.get(sig.params.back().type).kind == TypeKind::Array &&
        args.size() >= nParams - 1) {
        const size_t fixedCount = nParams - 1;
        bool fixedOk = true;
        for (size_t i = 0; i < fixedCount; ++i) {
            if (isDefaultArgPlaceholder(*args[i].value)) {
                if (!sig.params[i].hasDefault) { fixedOk = false; break; }
            } else if (!argAssignable(sig.params[i].type, *args[i].value, argTypes[i])) {
                fixedOk = false;
                break;
            }
            res.argToParam[i] = static_cast<int>(i);
        }

        const TypeID elemType = ctx_.types.get(sig.params.back().type).inner;
        const bool singleDirectArray =
            (args.size() == nParams) &&
            argAssignable(sig.params.back().type, *args.back().value, argTypes.back());

        if (fixedOk && !singleDirectArray) {
            bool varargsOk = true;
            for (size_t i = fixedCount; i < args.size(); ++i) {
                if (!argAssignable(elemType, *args[i].value, argTypes[i])) {
                    varargsOk = false;
                    break;
                }
                res.argToParam[i] = static_cast<int>(fixedCount);
            }
            if (varargsOk) {
                res.packTrailingVararg = true;
                return res;
            }
        }
    }

    res.argToParam.assign(args.size(), -1);
    size_t posCursor = 0;
    for (size_t i = 0; i < args.size(); ++i) {
        size_t pIdx = nParams;
        if (args[i].name) {
            for (size_t p = 0; p < nParams; ++p) {
                if (sig.params[p].name == *args[i].name) { pIdx = p; break; }
            }
        } else {
            while (posCursor < nParams && sig.params[posCursor].isProvided) ++posCursor;
            pIdx = posCursor++;
        }

        if (pIdx >= nParams || bound[pIdx] || sig.params[pIdx].isProvided) return std::nullopt;

        const auto& param = sig.params[pIdx];
        if (isDefaultArgPlaceholder(*args[i].value)) {
            if (!param.hasDefault) return std::nullopt;
        } else if (!argAssignable(param.type, *args[i].value, argTypes[i])) {
            return std::nullopt;
        }

        bound[pIdx] = true;
        res.argToParam[i] = static_cast<int>(pIdx);
    }

    for (size_t p = 0; p < nParams; ++p) {
        if (!bound[p] && !sig.params[p].hasDefault && !sig.params[p].isProvided) return std::nullopt;
    }
    return res;
}

frontend::TypeRef TypeChecker::buildTypeRefFromTypeID(TypeID tid, core::Span span) const {
    const TypeInfo& info = ctx_.types.get(tid);
    frontend::TypeRef ref;
    ref.span = span;
    if (info.kind == TypeKind::Nullable) {
        ref = buildTypeRefFromTypeID(info.inner, span);
        ref.isNullable = true;
        return ref;
    }
    if (info.kind == TypeKind::NonNull) {
        ref = buildTypeRefFromTypeID(info.inner, span);
        ref.isNonNull = true;
        return ref;
    }
    if (info.kind == TypeKind::Array) {
        ref = buildTypeRefFromTypeID(info.inner, span);
        ref.isArray = true;
        return ref;
    }
    if (info.kind == TypeKind::Exceptional) {
        ref = buildTypeRefFromTypeID(info.inner, span);
        ref.isExceptional = true;
        return ref;
    }
    if (info.kind == TypeKind::Exact) {
        ref = buildTypeRefFromTypeID(info.inner, span);
        ref.isExactType = true;
        return ref;
    }
    if (info.kind == TypeKind::Tuple) {
        ref.isTuple = true;
        for (const TypeID el : info.elements) ref.typeArgs.push_back(buildTypeRefFromTypeID(el, span));
        return ref;
    }
    if (info.kind == TypeKind::Self) {
        ref.name = "this";
        return ref;
    }
    if (info.kind == TypeKind::Intersection) {
        ref.isIntersection = true;
        for (const TypeID el : info.elements) ref.typeArgs.push_back(buildTypeRefFromTypeID(el, span));
        return ref;
    }
    if (info.kind == TypeKind::Union) {
        ref.isUnion = true;
        for (const TypeID el : info.elements) ref.typeArgs.push_back(buildTypeRefFromTypeID(el, span));
        return ref;
    }
    if (info.kind == TypeKind::Channel || info.kind == TypeKind::Shared ||
        info.kind == TypeKind::Incoming || info.kind == TypeKind::RawPointer) {
        if (info.kind == TypeKind::Channel) ref.name = "Channel";
        else if (info.kind == TypeKind::Shared) ref.name = "Shared";
        else if (info.kind == TypeKind::Incoming) ref.name = "Incoming";
        else ref.name = "RawPointer";
        ref.typeArgs.push_back(buildTypeRefFromTypeID(info.inner, span));
        return ref;
    }
    if (const ClassSymbol* sym = findClassByType(tid); sym && sym->genericOrigin != kErrorType) {
        if (const ClassSymbol* orig = findClassByType(sym->genericOrigin); orig && orig->decl) {
            ref.name = orig->decl->name;
            for (const TypeID ga : sym->genericArgTypes) ref.typeArgs.push_back(buildTypeRefFromTypeID(ga, span));
            return ref;
        }
    }
    ref.name = info.name;
    return ref;
}

bool TypeChecker::inferMethodGenericArgs(const MethodSig& tmpl,
                                         const std::vector<TypeID>& argTypes,
                                         TypeID expectedType,
                                         std::vector<TypeID>& outArgs) const {
    if (!tmpl.decl || tmpl.decl->genericParams.empty()) return false;
    std::unordered_map<std::string_view, TypeID> bound;

    auto unify = [&](auto&& self, TypeID pat, TypeID act) -> void {
        if (pat == kErrorType || act == kErrorType) return;
        const TypeInfo& pInfo = ctx_.types.get(pat);
        const TypeInfo& aInfo = ctx_.types.get(act);
        if (pInfo.kind == TypeKind::GenericParam) {
            const TypeID mat = (act == kUntypedIntType) ? kIntType
                : ((act == kUntypedFloatType) ? kDoubleType
                : ((act == kLoopResultType) ? kBoolType : act));
            if (!bound.contains(pInfo.name) && mat != kErrorType && mat != kNullType) {
                bound.emplace(pInfo.name, mat);
            }
            return;
        }
        if (pInfo.kind == aInfo.kind &&
            (pInfo.kind == TypeKind::Array || pInfo.kind == TypeKind::Nullable ||
             pInfo.kind == TypeKind::NonNull || pInfo.kind == TypeKind::Exceptional ||
             pInfo.kind == TypeKind::Channel || pInfo.kind == TypeKind::Shared ||
             pInfo.kind == TypeKind::Incoming || pInfo.kind == TypeKind::RawPointer)) {
            self(self, pInfo.inner, aInfo.inner);
            return;
        }
        if (pInfo.kind == TypeKind::Nullable) {
            self(self, pInfo.inner, (aInfo.kind == TypeKind::NonNull) ? aInfo.inner : act);
            return;
        }
        if (pInfo.kind == TypeKind::NonNull) {
            self(self, pInfo.inner, (aInfo.kind == TypeKind::NonNull) ? aInfo.inner : act);
            return;
        }
        if (pInfo.kind == aInfo.kind &&
            (pInfo.kind == TypeKind::Tuple || pInfo.kind == TypeKind::Union) &&
            pInfo.elements.size() == aInfo.elements.size()) {
            for (size_t i = 0; i < pInfo.elements.size(); ++i) {
                self(self, pInfo.elements[i], aInfo.elements[i]);
            }
            return;
        }
        if (const ClassSymbol* pCls = findClassByType(pat), *aCls = findClassByType(act);
            pCls && aCls && pCls->genericOrigin != kErrorType &&
            pCls->genericOrigin == aCls->genericOrigin &&
            pCls->genericArgTypes.size() == aCls->genericArgTypes.size()) {
            for (size_t i = 0; i < pCls->genericArgTypes.size(); ++i) {
                self(self, pCls->genericArgTypes[i], aCls->genericArgTypes[i]);
            }
        }
    };

    const size_t n = std::min(tmpl.params.size(), argTypes.size());
    for (size_t i = 0; i < n; ++i) {
        unify(unify, tmpl.params[i].type, argTypes[i]);
    }
    if (expectedType != kErrorType && expectedType != kAnyType) {
        unify(unify, tmpl.returnType, expectedType);
    }

    outArgs.clear();
    outArgs.reserve(tmpl.decl->genericParams.size());
    for (const auto& gp : tmpl.decl->genericParams) {
        auto it = bound.find(gp.name);
        if (it == bound.end()) return false;
        outArgs.push_back(it->second);
    }
    return true;
}

const MethodSig* TypeChecker::instantiateGenericMethod(ClassSymbol& owner,
                                                       const MethodSig& tmpl,
                                                       const std::vector<TypeID>& typeArgs,
                                                       core::Span span) {
    if (!tmpl.decl) return nullptr;
    for (const auto& ms : owner.methods) {
        if (ms.isGenericInstance && ms.genericOriginId == tmpl.uniqueId && ms.genericArgTypes == typeArgs) {
            return &ms;
        }
    }

    frontend::AstCloner::TypeSubstMap subst;
    for (size_t i = 0; i < tmpl.decl->genericParams.size() && i < typeArgs.size(); ++i) {
        subst.emplace(tmpl.decl->genericParams[i].name, buildTypeRefFromTypeID(typeArgs[i], span));
    }

    auto clonedDecl = std::make_unique<frontend::MethodDecl>(
        frontend::AstCloner::cloneMethodDecl(*tmpl.decl, subst, false));
    const frontend::MethodDecl* declPtr = clonedDecl.get();
    ctx_.ownedMethodDecls.push_back(std::move(clonedDecl));

    MethodSig inst;
    inst.uniqueId = ctx_.nextMethodUid++;
    inst.decl = declPtr;
    inst.ownerClass = tmpl.ownerClass;
    inst.name = tmpl.name;
    inst.accessModifier = tmpl.accessModifier;
    inst.unifier = ctx_.internString("$gm" + std::to_string(nextGenericMethodId_++));
    inst.isLock = tmpl.isLock;
    inst.isEmbody = false;
    inst.isNoGc = tmpl.isNoGc;
    inst.isClassManage = tmpl.isClassManage;
    inst.isLazy = tmpl.isLazy;
    inst.isAsync = tmpl.isAsync;
    inst.isExtern = tmpl.isExtern;
    inst.externLib = tmpl.externLib;
    inst.isAutoProviding = tmpl.isAutoProviding;
    inst.inferReturnType = tmpl.inferReturnType;
    inst.requiredPhaseMask = tmpl.requiredPhaseMask;
    inst.overrideQualifier = tmpl.overrideQualifier;
    inst.extensionTargetTypeId = tmpl.extensionTargetTypeId;
    inst.isGenericInstance = true;
    inst.genericOriginId = tmpl.uniqueId;
    inst.genericArgTypes = typeArgs;
    inst.ownerTypeId = owner.typeId;

    ClassSymbol* savedCls = currentClass_;
    currentClass_ = &owner;
    if (!tmpl.decl->genericConstraints.empty()) {
        for (const auto& inh : tmpl.decl->genericConstraints) {
            for (size_t gi = 0; gi < tmpl.decl->genericParams.size() && gi < typeArgs.size(); ++gi) {
                if (tmpl.decl->genericParams[gi].name != inh.target) continue;
                for (const auto& baseRef : inh.bases) {
                    const TypeID boundTid = resolveTypeRef(baseRef);
                    if (boundTid != kErrorType && !isAssignableWithHierarchy(boundTid, typeArgs[gi])) {
                        reportError("Type argument '" + ctx_.types.get(typeArgs[gi]).name +
                                    "' does not satisfy constraint '" + ctx_.types.get(boundTid).name +
                                    "' for generic parameter '" + std::string(inh.target) + "'", span);
                        currentClass_ = savedCls;
                        return nullptr;
                    }
                }
            }
        }
    }
    const bool savedInSig = inSignatureType_;
    inSignatureType_ = true;
    if (declPtr->returnTypes.empty()) {
        inst.returnType = kNoneType;
    } else if (declPtr->returnTypes.size() == 1) {
        inst.returnType = resolveTypeRef(declPtr->returnTypes[0]);
    } else {
        std::vector<TypeID> elems;
        elems.reserve(declPtr->returnTypes.size());
        for (const auto& rt : declPtr->returnTypes) elems.push_back(resolveTypeRef(rt));
        inst.returnType = ctx_.types.getOrCreateTuple(std::move(elems));
    }
    if (declPtr->isLazy && inst.returnType != kNoneType && inst.returnType != kErrorType) {
        inst.returnType = ctx_.types.getOrCreateLazy(inst.returnType);
    }
    if (declPtr->isAsync && inst.returnType != kErrorType) {
        inst.returnType = ctx_.types.getOrCreateIncoming(inst.returnType);
    }

    for (const auto& p : declPtr->params) {
        const TypeID pType = resolveTypeRef(p.type);
        ParamMode mode = ParamMode::Safe;
        if (p.isLink) mode = ParamMode::BorrowLink;
        else if (p.isCopy) mode = ParamMode::Copy;
        else if (p.memoryColor) {
            switch (*p.memoryColor) {
                case frontend::TokenKind::KwScoped: mode = ParamMode::MoveScoped; break;
                case frontend::TokenKind::KwManual: mode = ParamMode::Manual; break;
                default: mode = ParamMode::Safe; break;
            }
        } else if (ctx_.types.isValueType(pType)) {
            mode = ParamMode::Value;
        } else {
            mode = (inst.isNoGc || effectiveClassColor(pType) == MemoryColor::Scoped) ? ParamMode::BorrowLink : ParamMode::Safe;
        }
        inst.params.push_back(ParamSig{
            .name = p.name,
            .type = pType,
            .mode = mode,
            .isLock = p.isLock,
            .isProvided = p.isProvided,
            .hasDefault = (p.defaultValue != nullptr)
        });
    }
    inSignatureType_ = savedInSig;

    owner.methods.push_back(std::move(inst));
    MethodSig* stored = &owner.methods.back();
    MethodSig* savedMethod = currentMethod_;
    const auto savedScopes = std::move(scopes_);
    const auto savedNarrowed = std::move(narrowedScopes_);
    const auto savedFacts = std::move(lockBoolFacts_);
    const auto savedProvides = std::move(provideScopes_);
    const uint32_t savedLoop = loopDepth_;
    const uint32_t savedTry = tryDepth_;
    const uint32_t savedArena = arenaDepth_;
    const uint32_t savedSlot = nextSlot_;

    checkMethod(owner, *stored);
    checkedMethods_.insert(stored);

    currentMethod_ = savedMethod;
    scopes_ = std::move(savedScopes);
    narrowedScopes_ = std::move(savedNarrowed);
    lockBoolFacts_ = std::move(savedFacts);
    provideScopes_ = std::move(savedProvides);
    loopDepth_ = savedLoop;
    tryDepth_ = savedTry;
    arenaDepth_ = savedArena;
    nextSlot_ = savedSlot;
    currentClass_ = savedCls;
    return stored;
}

TypeID TypeChecker::invokeMethodOnReceiver(const frontend::Expr* callSite,
                                           TypeID receiverType,
                                           std::string_view methodName,
                                           std::optional<std::string_view> unifier,
                                           const std::vector<frontend::CallArg>& args,
                                           const std::vector<TypeID>& argTypes,
                                           TypeID expectedType,
                                           core::Span span,
                                           const std::vector<frontend::TypeRef>* explicitGenericArgs) {
    const auto candidates = collectMethodCandidates(receiverType, methodName, unifier);
    if (candidates.empty()) {
        reportError("Unknown method '" + std::string(methodName) + "' on type '" +
                    ctx_.types.get(receiverType).name + "'", span);
        return kErrorType;
    }

    std::vector<ResolvedOverload> matched;
    for (const MethodSig* cand : candidates) {
        if (cand->isGenericInstance) continue;
        if (cand->decl && !cand->decl->genericParams.empty()) {
            std::vector<TypeID> gArgs;
            if (explicitGenericArgs) {
                if (explicitGenericArgs->size() != cand->decl->genericParams.size()) continue;
                bool ok = true;
                for (const auto& tr : *explicitGenericArgs) {
                    const TypeID t = resolveTypeRef(tr);
                    if (t == kErrorType) { ok = false; break; }
                    gArgs.push_back(t);
                }
                if (!ok) continue;
            } else {
                if (!inferMethodGenericArgs(*cand, argTypes, expectedType, gArgs)) continue;
            }
            const TypeID ownerTid = cand->ownerTypeId != kErrorType ? cand->ownerTypeId : receiverType;
            ClassSymbol* ownerCls = const_cast<ClassSymbol*>(ctx_.findClassByType(ownerTid));
            if (!ownerCls) continue;
            const MethodSig* inst = instantiateGenericMethod(*ownerCls, *cand, gArgs, span);
            if (!inst) continue;
            if (auto m = matchOverloadArgs(*inst, args, argTypes, receiverType)) matched.push_back(std::move(*m));
            continue;
        }
        if (explicitGenericArgs) continue;
        if (auto m = matchOverloadArgs(*cand, args, argTypes, receiverType)) matched.push_back(std::move(*m));
    }

    if (matched.empty()) {
        std::string msg = "No overload of '" + std::string(methodName) + "' matches the provided arguments; candidates:";
        for (const MethodSig* c : candidates) {
            msg += " " + std::string(c->name) + "(";
            for (size_t i = 0; i < c->params.size(); ++i) {
                if (i > 0) msg += ", ";
                msg += ctx_.types.get(c->params[i].type).name;
            }
            msg += ")->" + ctx_.types.get(c->returnType).name + ";";
        }
        reportError(std::move(msg), span);
        return kErrorType;
    }

    if (matched.size() > 1 && expectedType != kErrorType && expectedType != kAnyType) {
        std::vector<ResolvedOverload> byReturn;
        for (auto& m : matched) {
            const TypeID mr = substituteSelf(m.method->returnType, receiverType);
            if (mr == expectedType ||
                isAssignableWithHierarchy(expectedType, mr)) {
                byReturn.push_back(std::move(m));
            }
        }
        if (!byReturn.empty()) matched = std::move(byReturn);
    }

    if (matched.size() > 1 && !unifier) {
        std::vector<ResolvedOverload> defUni;
        for (auto& m : matched) {
            if (m.method->unifier == "0") defUni.push_back(std::move(m));
        }
        if (defUni.size() == 1) matched = std::move(defUni);
    }

    if (matched.size() > 1) {
        reportError("Ambiguous call to overloaded method '" + std::string(methodName) +
                    "'; specify expected return type or use 'as Type'", span);
        return kErrorType;
    }

    const ResolvedOverload& chosen = matched.front();
    const MethodSig* method = chosen.method;
    const TypeID ownerTid = method->ownerTypeId != kErrorType ? method->ownerTypeId : receiverType;
    checkMemberVisibility(ownerTid,
                          !method->ownerClass.empty() ? method->ownerClass : ctx_.types.get(receiverType).name,
                          method->accessModifier, method->name, span);
    if (callSite) {
        ctx_.resolvedCalls[callSite] = method;
        if (chosen.packTrailingVararg) ctx_.varargCallSites[callSite] = true;
    }

    if (method->ownerClass == "Class" && method->name == "newInstance" && args.empty()) {
        const TypeInfo& expInfo = ctx_.types.get(expectedType);
        if (expectedType == kErrorType || expInfo.kind != TypeKind::Nullable) {
            reportError("newInstance requires an explicit nullable target type", span);
            return kErrorType;
        }
        const TypeID innerTid = ctx_.types.unwrapExact(expInfo.inner);
        const TypeInfo& innerInfo = ctx_.types.get(innerTid);
        if ((innerInfo.kind != TypeKind::Class && innerInfo.kind != TypeKind::Contract) ||
            innerInfo.name == "Class" || innerInfo.name == "Types" ||
            innerInfo.name == "RuntimeField" || innerInfo.name == "RuntimeMethod" || innerInfo.name == "RuntimeParam") {
            reportError("newInstance target type must be a nullable class or contract, got '" + expInfo.name + "'", span);
            return kErrorType;
        }
        return expectedType;
    }

    std::vector<ProvidedBinding> provBindings;
    for (const auto& param : method->params) {
        if (!param.isProvided) continue;
        bool resolved = false;

        for (auto sit = provideScopes_.rbegin(); sit != provideScopes_.rend() && !resolved; ++sit) {
            const ActiveProvide* qualifiedMatch = nullptr;
            const ActiveProvide* shortMatch = nullptr;
            for (const auto& ap : *sit) {
                if (ap.path.size() >= 3 &&
                    ap.path[ap.path.size() - 3] == method->ownerClass &&
                    ap.path[ap.path.size() - 2] == method->name &&
                    ap.path.back() == param.name) {
                    qualifiedMatch = &ap;
                    break;
                }
                if (ap.path.size() == 2 &&
                    ap.path[0] == method->name &&
                    ap.path[1] == param.name) {
                    qualifiedMatch = &ap;
                    break;
                }
                if (ap.path.size() == 1 && ap.path[0] == param.name) {
                    shortMatch = &ap;
                }
            }
            const ActiveProvide* chosenProv = qualifiedMatch ? qualifiedMatch : shortMatch;
            if (chosenProv) {
                if (!isAssignableWithHierarchy(param.type, chosenProv->type)) {
                    reportError("Provided value for '" + std::string(param.name) + "' has type '" +
                                ctx_.types.get(chosenProv->type).name + "', expected '" +
                                ctx_.types.get(param.type).name + "' (use qualified path Class.method.param to disambiguate)",
                                span);
                } else {
                    provBindings.push_back(ProvidedBinding{
                        .paramName = param.name,
                        .provideExpr = chosenProv->expr,
                        .localName = {}
                    });
                }
                resolved = true;
            }
        }

        if (!resolved && currentMethod_) {
            for (const auto& ep : currentMethod_->params) {
                if (ep.isProvided && ep.name == param.name && isAssignableWithHierarchy(param.type, ep.type)) {
                    provBindings.push_back(ProvidedBinding{
                        .paramName = param.name,
                        .provideExpr = nullptr,
                        .localName = ep.name
                    });
                    resolved = true;
                    break;
                }
            }
        }

        if (!resolved && currentMethod_ && currentMethod_->isAutoProviding) {
            currentMethod_->params.push_back(param);
            declareLocal(LocalSymbol{
                .name = param.name,
                .type = param.type,
                .color = ctx_.types.isValueType(param.type) ? MemoryColor::Value : MemoryColor::BorrowLink,
                .isLock = param.isLock,
                .isParam = true,
                .isUsed = true,
                .slotIndex = nextSlot_++,
                .declSpan = span
            });
            provBindings.push_back(ProvidedBinding{
                .paramName = param.name,
                .provideExpr = nullptr,
                .localName = param.name
            });
            resolved = true;
        }

        if (!resolved) {
            reportError("Missing provided variable '" + std::string(param.name) + "' of type '" +
                        ctx_.types.get(param.type).name + "' required by '" + std::string(method->name) + "'", span);
        }
    }
    if (callSite && !provBindings.empty()) {
        ctx_.providedBindings[callSite] = std::move(provBindings);
    }

    const ClassSymbol* ownerCls = findClassByType(method->ownerTypeId);
    const bool isLambdaContractCall = method->isEmbody && ownerCls && ownerCls->decl && ownerCls->decl->isLambdaContract;
    const bool isCoreValueMethod = (method->name == "equals" || method->name == "hashCode" || method->name == "toString");
    if (ctx_.props.noGcLint && currentMethod_ && currentMethod_->isNoGc && !method->isNoGc && !isLambdaContractCall && !isCoreValueMethod) {
        reportWarning("Calling GC method '" + std::string(method->name) +
                      "' from '*no-gc' context", span);
    }

    for (size_t i = 0; i < args.size(); ++i) {
        const int pIdx = chosen.argToParam[i];
        if (pIdx < 0 || isDefaultArgPlaceholder(*args[i].value)) continue;

        const auto& param = method->params[static_cast<size_t>(pIdx)];
        if (ctx_.types.get(argTypes[i]).kind == TypeKind::Exceptional &&
            ctx_.types.get(param.type).kind != TypeKind::Exceptional) {
            warnIfUncheckedExceptional(*args[i].value, args[i].span);
            markExceptionalHandled(*args[i].value);
        }
        const bool isExplicitCopyArg = std::holds_alternative<frontend::CopyExpr>(args[i].value->node);
        const MemoryColor argColor = isExplicitCopyArg ? (param.mode == ParamMode::Safe ? MemoryColor::Safe : MemoryColor::Scoped) : inferExprColor(*args[i].value, argTypes[i]);
        ParamMode effectiveMode = param.mode;
        if (isLambdaContractCall && currentMethod_ && currentMethod_->isNoGc && effectiveMode == ParamMode::Safe) {
            effectiveMode = ParamMode::BorrowLink;
        }
        if (checkColorCompatible(effectiveMode, argColor, argTypes[i], args[i].span)) {
            if (param.mode == ParamMode::MoveScoped && argColor == MemoryColor::Scoped) {
                if (const auto* argIdent = std::get_if<frontend::IdentExpr>(&args[i].value->node)) {
                    if (LocalSymbol* sym = resolveLocal(argIdent->name)) {
                        sym->isMoved = true;
                        invalidateBoolFactsFor(sym->name);
                    }
                }
            }
        }
    }

    return substituteSelf(method->returnType, receiverType);
}

void TypeChecker::pushScope() {
    scopes_.emplace_back();
    narrowedScopes_.emplace_back();
}

void TypeChecker::popScope() {
    if (scopes_.empty()) return;
    for (const auto& [name, sym] : scopes_.back()) {
        if (sym.color == MemoryColor::Scoped && !sym.isMoved && !sym.isDeleted &&
            !sym.isParam && sym.currentPhaseMask != 0) {
            if (const ClassSymbol* cls = findClassByType(sym.type); cls && !cls->phases.empty()) {
                if ((sym.currentPhaseMask & ~cls->terminalPhaseMask) != 0) {
                    reportError("Scoped phased variable '" + std::string(name) +
                                "' left scope in non-terminal phase @" +
                                formatPhaseMask(*cls, sym.currentPhaseMask), sym.declSpan);
                }
            }
        }
        if (sym.isCheckRequired && !sym.isChecked && !sym.isParam) {
            reportError("Required check missing for '" + std::string(name) +
                        "' (marked with checkRequired)", sym.declSpan);
        }
        if (!sym.isParam && !sym.isUsed) {
            reportWarning("Unused local variable '" + std::string(name) + "'", sym.declSpan);
        }
    }
    scopes_.pop_back();
    if (!narrowedScopes_.empty()) narrowedScopes_.pop_back();
}

LocalSymbol* TypeChecker::resolveLocal(std::string_view name) noexcept {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        if (auto found = it->find(name); found != it->end()) return &found->second;
    }
    return nullptr;
}

TypeID TypeChecker::getEffectiveLocalType(const LocalSymbol& sym) const noexcept {
    for (auto it = narrowedScopes_.rbegin(); it != narrowedScopes_.rend(); ++it) {
        if (auto found = it->find(sym.name); found != it->end()) return found->second;
    }
    return sym.type;
}

LocalSymbol* TypeChecker::declareLocal(LocalSymbol sym) {
    if (scopes_.empty()) pushScope();
    if (LocalSymbol* existing = resolveLocal(sym.name)) {
        reportError("Variable '" + std::string(sym.name) +
                    "' is already declared in this method (shadowing is not allowed)",
                    sym.declSpan, existing->declSpan, "previously declared here");
        return existing;
    }
    const auto [it, _] = scopes_.back().emplace(sym.name, std::move(sym));
    return &it->second;
}

void TypeChecker::applyNarrowingInCurrentScope(std::string_view varName, TypeID targetType) {
    if (narrowedScopes_.empty() || targetType == kErrorType) return;
    TypeID cur = kErrorType;
    if (const LocalSymbol* sym = resolveLocal(varName)) {
        cur = getEffectiveLocalType(*sym);
    } else if (currentClass_) {
        if (const FieldSig* f = findFieldInHierarchy(currentClass_->typeId, varName)) {
            cur = f->type;
            for (auto it = narrowedScopes_.rbegin(); it != narrowedScopes_.rend(); ++it) {
                if (auto found = it->find(varName); found != it->end()) {
                    cur = found->second;
                    break;
                }
            }
        }
    }
    if (cur == kErrorType) return;

    const TypeKind curKind = ctx_.types.get(cur).kind;
    if (curKind == TypeKind::Union || curKind == TypeKind::Nullable ||
        ctx_.types.get(targetType).kind == TypeKind::NonNull) {
        narrowedScopes_.back()[varName] = targetType;
    } else {
        narrowedScopes_.back()[varName] = ctx_.types.getOrCreateIntersection(cur, targetType);
    }
}

void TypeChecker::invalidateBoolFactsFor(std::string_view varName) {
    lockBoolFacts_.erase(varName);
    for (auto it = lockBoolFacts_.begin(); it != lockBoolFacts_.end();) {
        if (it->second.varName == varName) it = lockBoolFacts_.erase(it);
        else ++it;
    }
    for (auto& frame : narrowedScopes_) frame.erase(varName);
}

std::optional<TypeChecker::NarrowingFact> TypeChecker::extractPositiveNarrowing(
    const frontend::Expr& cond, bool& isNegated) {
    isNegated = false;
    const frontend::Expr* cur = &cond;

    while (true) {
        if (const auto* grp = std::get_if<frontend::GroupingExpr>(&cur->node)) {
            cur = grp->inner.get();
            continue;
        }
        if (const auto* un = std::get_if<frontend::UnaryExpr>(&cur->node);
            un && !un->isPostfix && un->op == frontend::TokenKind::Bang) {
            isNegated = !isNegated;
            cur = un->operand.get();
            continue;
        }
        break;
    }

    if (const auto* cast = std::get_if<frontend::CastExpr>(&cur->node); cast && !cast->binding) {
        if (const auto* id = std::get_if<frontend::IdentExpr>(&cast->expr->node)) {
            const TypeID target = resolveTypeRef(cast->targetType);
            if (target != kErrorType) return NarrowingFact{.varName = id->name, .targetType = target};
        }
    } else if (const auto* id = std::get_if<frontend::IdentExpr>(&cur->node)) {
        if (auto it = lockBoolFacts_.find(id->name); it != lockBoolFacts_.end()) return it->second;
    } else if (const auto* bin = std::get_if<frontend::BinaryExpr>(&cur->node);
               bin && (bin->op == frontend::TokenKind::BangEq || bin->op == frontend::TokenKind::EqEq)) {
        auto unwrapGroup = [](const frontend::Expr* e) noexcept {
            while (e) {
                if (const auto* grp = std::get_if<frontend::GroupingExpr>(&e->node)) {
                    e = grp->inner.get();
                } else {
                    break;
                }
            }
            return e;
        };
        auto isNullLit = [&](const frontend::Expr* e) noexcept {
            e = unwrapGroup(e);
            if (!e) return false;
            const auto* lit = std::get_if<frontend::LiteralExpr>(&e->node);
            return lit && lit->kind == frontend::TokenKind::KwNull;
        };
        const frontend::Expr* identSide = nullptr;
        if (isNullLit(bin->right.get())) identSide = unwrapGroup(bin->left.get());
        else if (isNullLit(bin->left.get())) identSide = unwrapGroup(bin->right.get());

        if (identSide) {
            if (const auto* id = std::get_if<frontend::IdentExpr>(&identSide->node)) {
                TypeID effType = kErrorType;
                if (const LocalSymbol* sym = resolveLocal(id->name)) {
                    effType = getEffectiveLocalType(*sym);
                } else if (currentClass_) {
                    if (const FieldSig* f = findFieldInHierarchy(currentClass_->typeId, id->name)) {
                        effType = f->type;
                        for (auto it = narrowedScopes_.rbegin(); it != narrowedScopes_.rend(); ++it) {
                            if (auto found = it->find(id->name); found != it->end()) {
                                effType = found->second;
                                break;
                            }
                        }
                    }
                }
                if (effType != kErrorType) {
                    const TypeInfo& info = ctx_.types.get(effType);
                    if (info.kind == TypeKind::Nullable && info.inner != kErrorType) {
                        if (bin->op == frontend::TokenKind::EqEq) isNegated = !isNegated;
                        return NarrowingFact{.varName = id->name, .targetType = ctx_.types.getOrCreateNonNull(info.inner)};
                    }
                    if (info.kind != TypeKind::Nullable && info.kind != TypeKind::NonNull &&
                        effType != kNullType) {
                        if (bin->op == frontend::TokenKind::EqEq) isNegated = !isNegated;
                        return NarrowingFact{.varName = id->name, .targetType = ctx_.types.getOrCreateNonNull(effType)};
                    }
                }
            }
        }
    }
    return std::nullopt;
}

void TypeChecker::extractPositiveNarrowings(const frontend::Expr& cond, std::vector<NarrowingFact>& outFacts) {
    const frontend::Expr* cur = &cond;
    while (const auto* grp = std::get_if<frontend::GroupingExpr>(&cur->node)) {
        cur = grp->inner.get();
    }
    if (const auto* bin = std::get_if<frontend::BinaryExpr>(&cur->node);
        bin && bin->op == frontend::TokenKind::AndAnd) {
        extractPositiveNarrowings(*bin->left, outFacts);
        extractPositiveNarrowings(*bin->right, outFacts);
        return;
    }
    bool isNegated = false;
    if (auto fact = extractPositiveNarrowing(*cur, isNegated); fact && !isNegated) {
        outFacts.push_back(*fact);
    }
}

bool TypeChecker::isHandleType(TypeID type) const noexcept {
    if (type == kErrorType) return false;
    TypeID base = ctx_.types.unwrapExact(type);
    if (const TypeInfo& info = ctx_.types.get(base); info.kind == TypeKind::Nullable) {
        base = ctx_.types.unwrapExact(info.inner);
    }
    if (const TypeInfo& tInfo = ctx_.types.get(base);
        tInfo.kind == TypeKind::Channel || tInfo.kind == TypeKind::Shared || tInfo.kind == TypeKind::Incoming) {
        return true;
    }
    const ClassSymbol* cls = findClassByType(base);
    if (!cls || cls->namespaceName != "kinet.core" || !cls->decl) return false;
    const std::string_view n = cls->decl->name;
    return n == "TaskScope" ||
           n == "Tasks" ||
           n == "ReflectTarget" ||
           n == "ParamMeta" ||
           n == "FieldMeta" ||
           n == "MethodMeta" ||
           n == "TypeMeta" ||
           n == "RuntimeParam" ||
           n == "RuntimeField" ||
           n == "RuntimeMethod" ||
           n == "Class" ||
           n == "Types" ||
           n == "CodeBlock" ||
           n == "CodePredicate" ||
           n == "CodeExpr" ||
           n == "CompileTarget" ||
           n == "CompileProject" ||
           n == "LockableCompileTarget" ||
           n == "ClassManageableCompileTarget" ||
           n == "NoGcCompileTarget" ||
           n == "CheckRequireCompileTarget" ||
           n == "AsyncThreadCompileTarget" ||
           n == "CompileClass" ||
           n == "CompileField" ||
           n == "CompileMethod" ||
           n == "CompileParam" ||
           n == "CompileVar" ||
           n == "CompileStmt" ||
           n == "CompileArgument" ||
           n == "CompileArgumentBuilder" ||
           n == "CompileMethodBuilder" ||
           n == "CompileFieldBuilder" ||
           n == "CompileConstructorBuilder" ||
           n == "CompileDestructorBuilder" ||
           n == "CompileClassBuilder";
}

bool TypeChecker::isLockTarget(const frontend::Expr& expr) const noexcept {
    if (const auto* ident = std::get_if<frontend::IdentExpr>(&expr.node)) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            if (auto found = it->find(ident->name); found != it->end()) return found->second.isLock;
        }
        if (currentClass_) {
            if (const FieldSig* f = findFieldInHierarchy(currentClass_->typeId, ident->name)) {
                return f->isLock;
            }
        }
    } else if (const auto* mem = std::get_if<frontend::MemberExpr>(&expr.node)) {
        if (auto it = ctx_.exprTypes.find(mem->object.get()); it != ctx_.exprTypes.end()) {
            const TypeInfo& info = ctx_.types.get(it->second);
            const TypeID base = (info.kind == TypeKind::Nullable) ? info.inner : it->second;
            if (const FieldSig* f = findFieldInHierarchy(base, mem->member)) return f->isLock;
        }
    }
    return false;
}

bool TypeChecker::isSubtypeOf(TypeID sub, TypeID super) const noexcept {
    if (sub == super) return true;
    std::unordered_set<TypeID> visited;
    auto checkRec = [&](auto&& self, TypeID cur) -> bool {
        if (cur == super) return true;
        const TypeID baseCur = ctx_.types.unwrapExact(cur);
        if (!visited.insert(baseCur).second) return false;
        const ClassSymbol* cls = findClassByType(baseCur);
        if (!cls) return false;
        for (const TypeID base : cls->bases) {
            if (base == super || self(self, base)) return true;
        }
        return false;
    };
    return checkRec(checkRec, sub);
}

bool TypeChecker::containsSelfType(TypeID tid) const noexcept {
    if (tid == kSelfType) return true;
    if (tid == kErrorType) return false;
    const TypeInfo& info = ctx_.types.get(tid);
    switch (info.kind) {
        case TypeKind::Self:
            return true;
        case TypeKind::Nullable:
        case TypeKind::NonNull:
        case TypeKind::Exceptional:
        case TypeKind::Lazy:
        case TypeKind::Array:
        case TypeKind::Channel:
        case TypeKind::Shared:
        case TypeKind::Incoming:
        case TypeKind::RawPointer:
        case TypeKind::Exact:
        case TypeKind::Phased:
            return containsSelfType(info.inner);
        case TypeKind::Tuple:
        case TypeKind::Union:
        case TypeKind::Intersection:
            for (const TypeID e : info.elements) {
                if (containsSelfType(e)) return true;
            }
            return false;
        default:
            return false;
    }
}

TypeID TypeChecker::substituteSelf(TypeID tid, TypeID selfType) {
    if (selfType == kErrorType || !containsSelfType(tid)) return tid;
    selfType = ctx_.types.unwrapExact(selfType);
    if (ctx_.types.get(selfType).kind == TypeKind::NonNull) {
        selfType = ctx_.types.get(selfType).inner;
    }
    if (tid == kSelfType) return selfType;
    const TypeInfo& info = ctx_.types.get(tid);
    switch (info.kind) {
        case TypeKind::Self:        return selfType;
        case TypeKind::Nullable:    return ctx_.types.getOrCreateNullable(substituteSelf(info.inner, selfType));
        case TypeKind::NonNull:     return ctx_.types.getOrCreateNonNull(substituteSelf(info.inner, selfType));
        case TypeKind::Exceptional: return ctx_.types.getOrCreateExceptional(substituteSelf(info.inner, selfType));
        case TypeKind::Lazy:        return ctx_.types.getOrCreateLazy(substituteSelf(info.inner, selfType));
        case TypeKind::Array:       return ctx_.types.getOrCreateArray(substituteSelf(info.inner, selfType));
        case TypeKind::Channel:     return ctx_.types.getOrCreateChannel(substituteSelf(info.inner, selfType));
        case TypeKind::Shared:      return ctx_.types.getOrCreateShared(substituteSelf(info.inner, selfType));
        case TypeKind::Incoming:    return ctx_.types.getOrCreateIncoming(substituteSelf(info.inner, selfType));
        case TypeKind::RawPointer:  return ctx_.types.getOrCreateRawPointer(substituteSelf(info.inner, selfType));
        case TypeKind::Exact:       return ctx_.types.getOrCreateExact(substituteSelf(info.inner, selfType));
        case TypeKind::Tuple: {
            std::vector<TypeID> elems;
            elems.reserve(info.elements.size());
            for (const TypeID e : info.elements) elems.push_back(substituteSelf(e, selfType));
            return ctx_.types.getOrCreateTuple(std::move(elems));
        }
        case TypeKind::Union: {
            std::vector<TypeID> elems;
            elems.reserve(info.elements.size());
            for (const TypeID e : info.elements) elems.push_back(substituteSelf(e, selfType));
            return ctx_.types.getOrCreateUnion(std::move(elems));
        }
        case TypeKind::Intersection: {
            TypeID acc = kErrorType;
            for (const TypeID e : info.elements) {
                const TypeID sub = substituteSelf(e, selfType);
                acc = (acc == kErrorType) ? sub : ctx_.types.getOrCreateIntersection(acc, sub);
            }
            return acc;
        }
        default:
            return tid;
    }
}

bool TypeChecker::typesMatchWithSelf(TypeID a, TypeID aSelf, TypeID b, TypeID bSelf) const noexcept {
    if (a == kSelfType) a = aSelf;
    if (b == kSelfType) b = bSelf;
    if (a == b) return true;
    const TypeInfo& ia = ctx_.types.get(a);
    const TypeInfo& ib = ctx_.types.get(b);
    if (ia.kind != ib.kind) return false;
    switch (ia.kind) {
        case TypeKind::Nullable:
        case TypeKind::NonNull:
        case TypeKind::Exceptional:
        case TypeKind::Lazy:
        case TypeKind::Array:
        case TypeKind::Channel:
        case TypeKind::Shared:
        case TypeKind::Incoming:
        case TypeKind::RawPointer:
        case TypeKind::Exact:
            return typesMatchWithSelf(ia.inner, aSelf, ib.inner, bSelf);
        case TypeKind::Tuple:
        case TypeKind::Union:
        case TypeKind::Intersection:
            if (ia.elements.size() != ib.elements.size()) return false;
            for (size_t i = 0; i < ia.elements.size(); ++i) {
                if (!typesMatchWithSelf(ia.elements[i], aSelf, ib.elements[i], bSelf)) return false;
            }
            return true;
        default:
            return false;
    }
}

bool TypeChecker::isAssignableWithHierarchy(TypeID target, TypeID source) const noexcept {
    if (ctx_.types.isAssignable(target, source)) return true;

    const TypeInfo& t = ctx_.types.get(target);
    const TypeInfo& s = ctx_.types.get(source);
    if (t.kind == TypeKind::Exact) return false;

    if (t.kind == TypeKind::Intersection) {
        for (const TypeID elem : t.elements) {
            if (!isAssignableWithHierarchy(elem, source)) return false;
        }
        return true;
    }
    if (s.kind == TypeKind::Intersection) {
        for (const TypeID elem : s.elements) {
            if (isAssignableWithHierarchy(target, elem)) return true;
        }
        return false;
    }

    if (t.kind == TypeKind::Nullable || t.kind == TypeKind::Exceptional) {
        return source == kNullType || isAssignableWithHierarchy(t.inner, source);
    }
    if (t.kind == TypeKind::NonNull) {
        return s.kind == TypeKind::NonNull && isAssignableWithHierarchy(t.inner, s.inner);
    }
    if (s.kind == TypeKind::NonNull) {
        return isAssignableWithHierarchy(target, s.inner);
    }
    if (s.kind == TypeKind::Nullable) {
        return isAssignableWithHierarchy(target, s.inner);
    }

    auto isGenericNullabilityCompatible = [&](auto&& selfGen, TypeID tId, TypeID sId) -> bool {
        auto isNullabilityCompatibleArg = [&](auto&& selfArg, TypeID tArg, TypeID sArg) -> bool {
            if (tArg == sArg) return true;
            const TypeInfo& ta = ctx_.types.get(tArg);
            const TypeInfo& sa = ctx_.types.get(sArg);
            if (ta.kind == TypeKind::Nullable) {
                if (sa.kind == TypeKind::Nullable) return selfArg(selfArg, ta.inner, sa.inner);
                if (sa.kind == TypeKind::NonNull)  return selfArg(selfArg, ta.inner, sa.inner);
                return selfArg(selfArg, ta.inner, sArg);
            }
            if (ta.kind == TypeKind::NonNull) {
                return sa.kind == TypeKind::NonNull && selfArg(selfArg, ta.inner, sa.inner);
            }
            if (sa.kind == TypeKind::Nullable) return selfArg(selfArg, tArg, sa.inner);
            if (sa.kind == TypeKind::NonNull)  return selfArg(selfArg, tArg, sa.inner);
            return selfGen(selfGen, tArg, sArg);
        };

        const ClassSymbol* tCls = findClassByType(tId);
        const ClassSymbol* sCls = findClassByType(sId);
        if (!tCls || !sCls || tCls->genericOrigin == kErrorType) return false;

        std::unordered_set<TypeID> visited;
        auto walkBases = [&](auto&& selfWalk, const ClassSymbol* cand) -> bool {
            if (!cand || !visited.insert(cand->typeId).second) return false;
            if (cand->genericOrigin == tCls->genericOrigin &&
                cand->genericArgTypes.size() == tCls->genericArgTypes.size()) {
                bool ok = true;
                for (size_t i = 0; i < tCls->genericArgTypes.size(); ++i) {
                    if (!isNullabilityCompatibleArg(isNullabilityCompatibleArg,
                                                    tCls->genericArgTypes[i],
                                                    cand->genericArgTypes[i])) {
                        ok = false;
                        break;
                    }
                }
                if (ok) return true;
            }
            for (const TypeID bId : cand->bases) {
                if (selfWalk(selfWalk, findClassByType(bId))) return true;
            }
            return false;
        };
        return walkBases(walkBases, sCls);
    };

    if (t.kind == TypeKind::Array && s.kind == TypeKind::Array) {
        if (t.inner == s.inner) return true;
        auto isNullabilityCompatibleElem = [&](auto&& selfElem, TypeID tEl, TypeID sEl) -> bool {
            if (tEl == sEl) return true;
            const TypeInfo& ta = ctx_.types.get(tEl);
            const TypeInfo& sa = ctx_.types.get(sEl);
            if (ta.kind == TypeKind::Nullable) {
                if (sa.kind == TypeKind::Nullable || sa.kind == TypeKind::NonNull) {
                    return selfElem(selfElem, ta.inner, sa.inner);
                }
                return selfElem(selfElem, ta.inner, sEl);
            }
            if (ta.kind == TypeKind::NonNull) {
                return sa.kind == TypeKind::NonNull && selfElem(selfElem, ta.inner, sa.inner);
            }
            if (sa.kind == TypeKind::Nullable || sa.kind == TypeKind::NonNull) {
                return selfElem(selfElem, tEl, sa.inner);
            }
            return false;
        };
        return isNullabilityCompatibleElem(isNullabilityCompatibleElem, t.inner, s.inner);
    }
    if (t.kind == TypeKind::Tuple && s.kind == TypeKind::Tuple) {
        if (t.elements.size() != s.elements.size()) return false;
        for (size_t i = 0; i < t.elements.size(); ++i) {
            if (!isAssignableWithHierarchy(t.elements[i], s.elements[i])) return false;
        }
        return true;
    }
    if (s.kind == TypeKind::Union) {
        for (const TypeID se : s.elements) {
            if (!isAssignableWithHierarchy(target, se)) return false;
        }
        return true;
    }
    if (t.kind == TypeKind::Union) {
        for (const TypeID te : t.elements) {
            if (isAssignableWithHierarchy(te, source)) return true;
        }
        return false;
    }
    if (t.kind == TypeKind::Template) {
        if (const ClassSymbol* tmpl = findClassByType(target)) {
            if (satisfiesTemplate(source, *tmpl)) return true;
        }
    }
    if (isGenericNullabilityCompatible(isGenericNullabilityCompatible, target, source)) {
        return true;
    }
    return isSubtypeOf(source, target);
}

MemoryColor TypeChecker::inferExprColor(const frontend::Expr& expr, TypeID type) const noexcept {
    if (ctx_.types.isValueType(type) || isHandleType(type)) return MemoryColor::Value;
    if (const auto* ident = std::get_if<frontend::IdentExpr>(&expr.node)) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            if (auto found = it->find(ident->name); found != it->end()) return found->second.color;
        }
        if (currentClass_) {
            if (const FieldSig* f = findFieldInHierarchy(currentClass_->typeId, ident->name)) {
                if (f->memoryColor) return *f->memoryColor;
                return (currentMethod_ && currentMethod_->isNoGc) ? MemoryColor::Scoped : MemoryColor::Safe;
            }
        }
    } else if (const auto* cas = std::get_if<frontend::CascadeExpr>(&expr.node)) {
        return inferExprColor(*cas->target, type);
    } else if (const auto* mem = std::get_if<frontend::MemberExpr>(&expr.node)) {
        if (auto it = ctx_.exprTypes.find(mem->object.get()); it != ctx_.exprTypes.end()) {
            const TypeInfo& info = ctx_.types.get(it->second);
            const TypeID base = (info.kind == TypeKind::Nullable) ? info.inner : it->second;
            if (const FieldSig* f = findFieldInHierarchy(base, mem->member)) {
                if (f->memoryColor) return *f->memoryColor;
            }
        }
    }
    if (auto clsCol = effectiveClassColor(type)) return *clsCol;
    return (currentMethod_ && currentMethod_->isNoGc) ? MemoryColor::Scoped : MemoryColor::Safe;
}

bool TypeChecker::checkColorCompatible(ParamMode expected,
                                       MemoryColor actual,
                                       TypeID argType,
                                       core::Span span) {
    if (argType == kErrorType || ctx_.types.isValueType(argType) || isHandleType(argType)) return true;
    if (expected == ParamMode::BorrowLink || expected == ParamMode::Copy) return true;

    if (expected == ParamMode::Safe && actual != MemoryColor::Safe) {
        reportError("Cannot pass non-GC object to 'safe' parameter without explicit 'copy'", span);
        return false;
    }
    if (expected == ParamMode::MoveScoped && actual != MemoryColor::Scoped) {
        reportError("Cannot pass non-scoped object to 'scoped' parameter without explicit 'copy'", span);
        return false;
    }
    if (expected == ParamMode::Manual && actual != MemoryColor::Manual) {
        reportError("Cannot pass non-manual object to 'manual' parameter", span);
        return false;
    }
    return true;
}

void TypeChecker::validateAndTransferOwnership(MemoryColor targetColor,
                                               const frontend::Expr& rhs,
                                               TypeID rhsType,
                                               core::Span span) {
    if (rhsType == kErrorType || ctx_.types.isValueType(rhsType) || isHandleType(rhsType) || targetColor == MemoryColor::BorrowLink) {
        return;
    }
    const frontend::Expr* root = &rhs;
    while (const auto* cas = std::get_if<frontend::CascadeExpr>(&root->node)) {
        root = cas->target.get();
    }
    if (std::holds_alternative<frontend::NewExpr>(root->node) ||
        std::holds_alternative<frontend::ArrayLiteralExpr>(root->node) ||
        std::holds_alternative<frontend::CopyExpr>(root->node)) {
        return;
    }
    if (const auto* call = std::get_if<frontend::CallExpr>(&root->node);
        call && std::holds_alternative<frontend::NewExpr>(call->callee->node)) {
        return;
    }

    const MemoryColor rhsColor = inferExprColor(*root, rhsType);
    if (targetColor == MemoryColor::Scoped) {
        if (rhsColor == MemoryColor::Safe) {
            reportError("Cannot move 'safe' (GC) object into 'scoped' variable without explicit 'copy'", span);
            return;
        }
        if (rhsColor == MemoryColor::Scoped) {
            if (const auto* ident = std::get_if<frontend::IdentExpr>(&rhs.node)) {
                if (LocalSymbol* sym = resolveLocal(ident->name)) {
                    sym->isMoved = true;
                    invalidateBoolFactsFor(sym->name);
                }
            }
        }
    } else if (targetColor == MemoryColor::Safe && rhsColor != MemoryColor::Safe) {
        reportError("Cannot assign non-GC object to 'safe' variable without explicit 'copy'", span);
    }
}

void TypeChecker::checkObviousInfiniteLoop(const frontend::Expr& cond,
                                           const frontend::Stmt& body,
                                           const frontend::Stmt* init,
                                           const frontend::Expr* step,
                                           bool allowInfinite,
                                           core::Span span) {
    if (!checkInfiniteLoops_ || allowInfinite) return;

    const auto constCond = evalConstBoolExpr(cond);
    if (constCond == false) {
        return;
    }

    LoopScanInfo info;
    scanStmtForLoopExit(body, info, loopDepth_, 0u);
    if (step) scanExprForMutations(*step, info);

    if (constCond == true) {
        if (!info.hasExit) {
            reportError("Infinite loop detected: condition is always true and loop has no reachable 'break' or 'return'", span);
        }
        return;
    }

    if (info.hasExit) return;

    std::unordered_set<std::string_view> condIdents;
    bool condHasCall = false;
    collectExprIdents(cond, condIdents, condHasCall);
    if (condHasCall) return;

    auto isSafeFromExternalMutation = [&](std::string_view name) -> bool {
        if (!info.hasCall) return true;
        if (info.hasLambda) return false;
        const LocalSymbol* loc = resolveLocal(name);
        return loc != nullptr && !info.passedToCall.contains(name);
    };

    bool allCondVarsSafeAndUnmutated = !condIdents.empty();
    for (const std::string_view v : condIdents) {
        if (info.mutated.contains(v) || !isSafeFromExternalMutation(v)) {
            allCondVarsSafeAndUnmutated = false;
            break;
        }
    }
    if (allCondVarsSafeAndUnmutated) {
        reportError("Infinite loop detected: condition is never modified and loop has no 'break' or 'return'", span);
        return;
    }

    // Monotonic divergence analysis for simple comparisons: v < bound, v <= bound, v > bound, v >= bound, v != bound
    if (const auto* bin = std::get_if<frontend::BinaryExpr>(&unwrapGrouping(&cond)->node)) {
        auto extractVarAndBound = [&](frontend::TokenKind& outOp,
                                      std::string_view& outVar,
                                      const frontend::Expr*& outBound) -> bool {
            const frontend::Expr* l = unwrapGrouping(bin->left.get());
            const frontend::Expr* r = unwrapGrouping(bin->right.get());
            if (!l || !r) return false;
            if (const auto* lid = std::get_if<frontend::IdentExpr>(&l->node)) {
                outOp = bin->op;
                outVar = lid->name;
                outBound = r;
                return true;
            }
            if (const auto* rid = std::get_if<frontend::IdentExpr>(&r->node)) {
                outVar = rid->name;
                outBound = l;
                switch (bin->op) {
                    case frontend::TokenKind::Less:      outOp = frontend::TokenKind::Greater; return true;
                    case frontend::TokenKind::LessEq:    outOp = frontend::TokenKind::GreaterEq; return true;
                    case frontend::TokenKind::Greater:   outOp = frontend::TokenKind::Less; return true;
                    case frontend::TokenKind::GreaterEq: outOp = frontend::TokenKind::LessEq; return true;
                    case frontend::TokenKind::BangEq:    outOp = frontend::TokenKind::BangEq; return true;
                    default: return false;
                }
            }
            return false;
        };

        frontend::TokenKind cmpOp = frontend::TokenKind::Eof;
        std::string_view loopVar;
        const frontend::Expr* boundExpr = nullptr;
        if (extractVarAndBound(cmpOp, loopVar, boundExpr) && isSafeFromExternalMutation(loopVar)) {
            std::unordered_set<std::string_view> boundIdents;
            bool boundHasCall = false;
            collectExprIdents(*boundExpr, boundIdents, boundHasCall);
            bool boundInvariant = !boundHasCall && !boundIdents.contains(loopVar);
            for (const std::string_view bv : boundIdents) {
                if (info.mutated.contains(bv) || !isSafeFromExternalMutation(bv)) {
                    boundInvariant = false;
                    break;
                }
            }
            if (boundInvariant) {
                auto dit = info.deltas.find(loopVar);
                if (dit != info.deltas.end() && !dit->second.hasNonAdditive) {
                    const DeltaTrack& dt = dit->second;
                    if ((cmpOp == frontend::TokenKind::Less || cmpOp == frontend::TokenKind::LessEq) &&
                        !dt.hasPositive && (dt.hasNegative || dt.hasZero)) {
                        reportError("Infinite loop detected: loop variable '" + std::string(loopVar) +
                                    "' never progresses toward termination bound", span);
                        return;
                    }
                    if ((cmpOp == frontend::TokenKind::Greater || cmpOp == frontend::TokenKind::GreaterEq) &&
                        !dt.hasNegative && (dt.hasPositive || dt.hasZero)) {
                        reportError("Infinite loop detected: loop variable '" + std::string(loopVar) +
                                    "' never progresses toward termination bound", span);
                        return;
                    }
                    if (cmpOp == frontend::TokenKind::BangEq && init &&
                        !dt.multipleDistinctDeltas && dt.singleConstDelta && *dt.singleConstDelta != 0) {
                        std::optional<int64_t> initVal;
                        if (const auto* vd = std::get_if<frontend::VarDeclStmt>(&init->node);
                            vd && vd->name == loopVar && vd->initializer) {
                            initVal = evalConstIntExpr(*vd->initializer);
                        } else if (const auto* es = std::get_if<frontend::ExprStmt>(&init->node)) {
                            if (const auto* ab = std::get_if<frontend::BinaryExpr>(&es->expr->node);
                                ab && ab->op == frontend::TokenKind::Assign) {
                                if (const auto* aid = std::get_if<frontend::IdentExpr>(&ab->left->node);
                                    aid && aid->name == loopVar) {
                                    initVal = evalConstIntExpr(*ab->right);
                                }
                            }
                        }
                        const auto boundVal = evalConstIntExpr(*boundExpr);
                        if (initVal && boundVal) {
                            const int64_t diff = *boundVal - *initVal;
                            const int64_t stepVal = *dt.singleConstDelta;
                            if ((diff > 0 && stepVal < 0) || (diff < 0 && stepVal > 0) || (diff % stepVal != 0)) {
                                reportError("Infinite loop detected: loop variable '" + std::string(loopVar) +
                                            "' skips over termination value", span);
                                return;
                            }
                        }
                    }
                }
            }
        }
    }
}

bool TypeChecker::matchesTargetMark(const std::vector<frontend::Mark>& marks) const {
    const frontend::Mark* targetMark = nullptr;
    for (const auto& m : marks) {
        if (m.name == "Target" || m.name == "target") {
            targetMark = &m;
            break;
        }
    }
    if (!targetMark) return true;
    const std::string_view curOs = targetSpec_.osName();
    for (const auto& arg : targetMark->args) {
        if (!arg.value) continue;
        std::string_view raw;
        if (const auto* mem = std::get_if<frontend::MemberExpr>(&arg.value->node)) {
            raw = mem->member;
        } else if (const auto* id = std::get_if<frontend::IdentExpr>(&arg.value->node)) {
            raw = id->name;
        } else if (const auto* lit = std::get_if<frontend::LiteralExpr>(&arg.value->node);
                   lit && lit->kind == frontend::TokenKind::StringLiteral) {
            raw = lit->value;
            if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
                raw = raw.substr(1, raw.size() - 2);
            }
        }
        if (raw.empty()) continue;
        std::string low;
        low.reserve(raw.size());
        for (char c : raw) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        if (low == curOs) return true;
        if (low == "darwin" && curOs == "macos") return true;
        if ((low == "win" || low == "win32") && curOs == "windows") return true;
    }
    return false;
}

const ClassSymbol* TypeChecker::findClassByType(TypeID id) const noexcept {
    return ctx_.findClassByType(id);
}

void TypeChecker::reportError(std::string message,
                              core::Span span,
                              std::optional<core::Span> secondarySpan,
                              std::string secondaryLabel) {
    std::string ctxLbl;
    if (currentClass_ && currentClass_->decl && currentMethod_) {
        ctxLbl = "in " + std::string(currentClass_->decl->name) + "::" + std::string(currentMethod_->name);
    } else if (currentClass_ && currentClass_->decl) {
        ctxLbl = "in type " + std::string(currentClass_->decl->name);
    }
    ctx_.diagnostics.push_back(SemaDiagnostic{
        .message = std::move(message),
        .span = span,
        .isWarning = false,
        .contextLabel = std::move(ctxLbl),
        .secondarySpan = secondarySpan,
        .secondaryLabel = std::move(secondaryLabel)
    });
}

void TypeChecker::reportWarning(std::string message, core::Span span) {
    std::string ctxLbl;
    if (currentClass_ && currentClass_->decl && currentMethod_) {
        ctxLbl = "in " + std::string(currentClass_->decl->name) + "::" + std::string(currentMethod_->name);
    }
    ctx_.diagnostics.push_back(SemaDiagnostic{
        .message = std::move(message),
        .span = span,
        .isWarning = !ctx_.props.strictWarnings,
        .contextLabel = std::move(ctxLbl)
    });
}

}