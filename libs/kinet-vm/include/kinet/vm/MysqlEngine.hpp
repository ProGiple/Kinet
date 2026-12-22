#pragma once

#include "kinet/core/Platform.hpp"

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kinet::vm::db {

struct MYSQL;
struct MYSQL_RES;
using MYSQL_ROW = char**;

struct MysqlApi {
    using FnInit = MYSQL* (*)(MYSQL*);
    using FnRealConnect = MYSQL* (*)(MYSQL*, const char*, const char*, const char*, const char*, unsigned int, const char*, unsigned long);
    using FnClose = void (*)(MYSQL*);
    using FnError = const char* (*)(MYSQL*);
    using FnQuery = int (*)(MYSQL*, const char*);
    using FnRealQuery = int (*)(MYSQL*, const char*, unsigned long);
    using FnAffectedRows = uint64_t (*)(MYSQL*);
    using FnInsertId = uint64_t (*)(MYSQL*);
    using FnStoreResult = MYSQL_RES* (*)(MYSQL*);
    using FnFreeResult = void (*)(MYSQL_RES*);
    using FnNumFields = unsigned int (*)(MYSQL_RES*);
    using FnFetchFieldDirect = void* (*)(MYSQL_RES*, unsigned int);
    using FnFetchRow = MYSQL_ROW (*)(MYSQL_RES*);
    using FnFetchLengths = unsigned long* (*)(MYSQL_RES*);
    using FnRealEscapeString = unsigned long (*)(MYSQL*, char*, const char*, unsigned long);
    using FnAutocommit = char (*)(MYSQL*, char);
    using FnCommit = char (*)(MYSQL*);
    using FnRollback = char (*)(MYSQL*);

    void* lib = nullptr;
    bool loaded = false;
    std::string loadError{};

    FnInit init = nullptr;
    FnRealConnect realConnect = nullptr;
    FnClose close = nullptr;
    FnError error = nullptr;
    FnQuery query = nullptr;
    FnRealQuery realQuery = nullptr;
    FnAffectedRows affectedRows = nullptr;
    FnInsertId insertId = nullptr;
    FnStoreResult storeResult = nullptr;
    FnFreeResult freeResult = nullptr;
    FnNumFields numFields = nullptr;
    FnFetchFieldDirect fetchFieldDirect = nullptr;
    FnFetchRow fetchRow = nullptr;
    FnFetchLengths fetchLengths = nullptr;
    FnRealEscapeString realEscapeString = nullptr;
    FnAutocommit autocommit = nullptr;
    FnCommit commit = nullptr;
    FnRollback rollback = nullptr;

    static const MysqlApi& instance() {
        static MysqlApi api = []() {
            MysqlApi a;
            const char* candidates[] = {
#ifdef _WIN32
                "libmariadb.dll",
                "libmysql.dll",
#elif defined(__APPLE__)
                "libmariadb.dylib",
                "libmysqlclient.dylib",
#else
                "libmariadb.so.3",
                "libmysqlclient.so.21",
                "libmysqlclient.so",
                "libmariadb.so",
#endif
            };
            for (const char* name : candidates) {
                a.lib = core::platform::openLibrary(name);
                if (a.lib) break;
            }
            if (!a.lib) {
                a.loadError = "Failed to load mariadb/mysqlclient runtime library";
                return a;
            }
            auto loadSym = [&](auto& dst, const char* sym) -> bool {
                dst = reinterpret_cast<std::decay_t<decltype(dst)>>(core::platform::findSymbol(a.lib, sym));
                if (!dst) {
                    a.loadError = std::string("Missing MySQL symbol: ") + sym;
                    return false;
                }
                return true;
            };
            if (!loadSym(a.init, "mysql_init") ||
                !loadSym(a.realConnect, "mysql_real_connect") ||
                !loadSym(a.close, "mysql_close") ||
                !loadSym(a.error, "mysql_error") ||
                !loadSym(a.query, "mysql_query") ||
                !loadSym(a.realQuery, "mysql_real_query") ||
                !loadSym(a.affectedRows, "mysql_affected_rows") ||
                !loadSym(a.insertId, "mysql_insert_id") ||
                !loadSym(a.storeResult, "mysql_store_result") ||
                !loadSym(a.freeResult, "mysql_free_result") ||
                !loadSym(a.numFields, "mysql_num_fields") ||
                !loadSym(a.fetchFieldDirect, "mysql_fetch_field_direct") ||
                !loadSym(a.fetchRow, "mysql_fetch_row") ||
                !loadSym(a.fetchLengths, "mysql_fetch_lengths") ||
                !loadSym(a.realEscapeString, "mysql_real_escape_string") ||
                !loadSym(a.autocommit, "mysql_autocommit") ||
                !loadSym(a.commit, "mysql_commit") ||
                !loadSym(a.rollback, "mysql_rollback")) {
                return a;
            }
            a.loaded = true;
            return a;
        }();
        return api;
    }
};

struct MysqlConnParams {
    std::string host = "127.0.0.1";
    int port = 3306;
    std::string user = "root";
    std::string password{};
    std::string database{};
};

inline bool parseMysqlUrl(std::string_view url, MysqlConnParams& out) {
    if (url.starts_with("mysql://")) url.remove_prefix(8);
    else if (url.starts_with("mariadb://")) url.remove_prefix(10);
    else return false;

    const size_t slashPos = url.find('/');
    std::string_view authAndHost = (slashPos == std::string_view::npos) ? url : url.substr(0, slashPos);
    if (slashPos != std::string_view::npos) {
        std::string_view dbPart = url.substr(slashPos + 1);
        const size_t qPos = dbPart.find('?');
        out.database = std::string(qPos == std::string_view::npos ? dbPart : dbPart.substr(0, qPos));
    }

    const size_t atPos = authAndHost.rfind('@');
    std::string_view hostPort = authAndHost;
    if (atPos != std::string_view::npos) {
        const std::string_view auth = authAndHost.substr(0, atPos);
        hostPort = authAndHost.substr(atPos + 1);
        const size_t colonAuth = auth.find(':');
        if (colonAuth == std::string_view::npos) {
            out.user = std::string(auth);
        } else {
            out.user = std::string(auth.substr(0, colonAuth));
            out.password = std::string(auth.substr(colonAuth + 1));
        }
    }

    const size_t colonHost = hostPort.rfind(':');
    if (colonHost == std::string_view::npos) {
        if (!hostPort.empty()) out.host = std::string(hostPort);
    } else {
        if (colonHost > 0) out.host = std::string(hostPort.substr(0, colonHost));
        const std::string portStr(hostPort.substr(colonHost + 1));
        if (!portStr.empty()) out.port = std::atoi(portStr.c_str());
    }
    return true;
}

struct MysqlDbState {
    MYSQL* handle = nullptr;
    bool closed = false;
    uint64_t lastAffected = 0;

    void close() {
        if (!closed && handle) {
            const auto& api = MysqlApi::instance();
            if (api.loaded) api.close(handle);
            handle = nullptr;
        }
        closed = true;
    }

    ~MysqlDbState() { close(); }
};

struct MysqlResultState {
    std::shared_ptr<MysqlDbState> db{};
    MYSQL_RES* res = nullptr;
    MYSQL_ROW curRow = nullptr;
    unsigned long* curLengths = nullptr;
    unsigned int numCols = 0;
    bool closed = false;
    bool colsCached = false;
    std::vector<std::string> colNames{};
    std::unordered_map<std::string, int> colMap{};

    void cacheColumns() {
        if (colsCached || !res) return;
        const auto& api = MysqlApi::instance();
        numCols = api.numFields(res);
        colNames.reserve(numCols);
        for (unsigned int i = 0; i < numCols; ++i) {
            // `name` (`char*`) is the first member of `MYSQL_FIELD` across MySQL/MariaDB ABIs.
            void* fieldPtr = api.fetchFieldDirect(res, i);
            const char* cname = fieldPtr ? *reinterpret_cast<const char* const*>(fieldPtr) : nullptr;
            std::string nameStr = cname ? std::string(cname) : std::string{};
            colMap.emplace(nameStr, static_cast<int>(i));
            colNames.push_back(std::move(nameStr));
        }
        colsCached = true;
    }

    int findColumn(std::string_view name) {
        cacheColumns();
        if (auto it = colMap.find(std::string(name)); it != colMap.end()) return it->second;
        return -1;
    }

    void close() {
        if (!closed && res) {
            const auto& api = MysqlApi::instance();
            if (api.loaded) api.freeResult(res);
            res = nullptr;
        }
        curRow = nullptr;
        curLengths = nullptr;
        closed = true;
    }

    ~MysqlResultState() { close(); }
};

struct MysqlBoundParam {
    enum class Kind { Null, Int, Double, Bool, String };
    Kind kind = Kind::Null;
    int64_t iVal = 0;
    double dVal = 0.0;
    std::string sVal{};
};

struct MysqlStmtState {
    std::shared_ptr<MysqlDbState> db{};
    std::string sqlTemplate{};
    std::vector<MysqlBoundParam> params{};
    bool closed = false;

    void setParam(int oneBasedIdx, MysqlBoundParam p) {
        if (oneBasedIdx <= 0 || oneBasedIdx > 65535) return;
        const size_t idx = static_cast<size_t>(oneBasedIdx - 1);
        if (idx >= params.size()) params.resize(idx + 1);
        params[idx] = std::move(p);
    }

    std::string buildSql() const {
        if (!db || !db->handle) return sqlTemplate;
        const auto& api = MysqlApi::instance();
        std::string out;
        out.reserve(sqlTemplate.size() + 32);
        size_t paramIdx = 0;
        bool inSingle = false;
        bool inDouble = false;
        bool inLineComment = false;
        bool inBlockComment = false;
        for (size_t i = 0; i < sqlTemplate.size(); ++i) {
            const char c = sqlTemplate[i];
            if (inLineComment) {
                out.push_back(c);
                if (c == '\n') inLineComment = false;
                continue;
            }
            if (inBlockComment) {
                out.push_back(c);
                if (c == '*' && i + 1 < sqlTemplate.size() && sqlTemplate[i + 1] == '/') {
                    out.push_back(sqlTemplate[++i]);
                    inBlockComment = false;
                }
                continue;
            }
            if (inSingle) {
                out.push_back(c);
                if (c == '\\' && i + 1 < sqlTemplate.size()) {
                    out.push_back(sqlTemplate[++i]);
                } else if (c == '\'') {
                    if (i + 1 < sqlTemplate.size() && sqlTemplate[i + 1] == '\'') {
                        out.push_back(sqlTemplate[++i]);
                    } else {
                        inSingle = false;
                    }
                }
                continue;
            }
            if (inDouble) {
                out.push_back(c);
                if (c == '\\' && i + 1 < sqlTemplate.size()) {
                    out.push_back(sqlTemplate[++i]);
                } else if (c == '"') {
                    if (i + 1 < sqlTemplate.size() && sqlTemplate[i + 1] == '"') {
                        out.push_back(sqlTemplate[++i]);
                    } else {
                        inDouble = false;
                    }
                }
                continue;
            }
            if (c == '-' && i + 1 < sqlTemplate.size() && sqlTemplate[i + 1] == '-') {
                inLineComment = true;
                out.push_back(c);
                out.push_back(sqlTemplate[++i]);
                continue;
            }
            if (c == '#') {
                inLineComment = true;
                out.push_back(c);
                continue;
            }
            if (c == '/' && i + 1 < sqlTemplate.size() && sqlTemplate[i + 1] == '*') {
                inBlockComment = true;
                out.push_back(c);
                out.push_back(sqlTemplate[++i]);
                continue;
            }
            if (c == '\'') {
                inSingle = true;
                out.push_back(c);
            } else if (c == '"') {
                inDouble = true;
                out.push_back(c);
            } else if (c == '?' && !inSingle && !inDouble) {
                if (paramIdx < params.size()) {
                    const auto& p = params[paramIdx];
                    switch (p.kind) {
                        case MysqlBoundParam::Kind::Null:
                            out += "NULL";
                            break;
                        case MysqlBoundParam::Kind::Int:
                            out += std::to_string(p.iVal);
                            break;
                        case MysqlBoundParam::Kind::Bool:
                            out += (p.iVal != 0 ? "1" : "0");
                            break;
                        case MysqlBoundParam::Kind::Double: {
                            if (!std::isfinite(p.dVal)) {
                                out += "NULL";
                            } else {
                                std::ostringstream oss;
                                oss << p.dVal;
                                out += oss.str();
                            }
                            break;
                        }
                        case MysqlBoundParam::Kind::String: {
                            std::string esc(p.sVal.size() * 2 + 1, '\0');
                            const unsigned long escLen = api.realEscapeString(
                                db->handle, esc.data(), p.sVal.data(), static_cast<unsigned long>(p.sVal.size()));
                            if (escLen == static_cast<unsigned long>(-1)) {
                                out += "NULL";
                            } else {
                                esc.resize(escLen);
                                out.push_back('\'');
                                out += esc;
                                out.push_back('\'');
                            }
                            break;
                        }
                    }
                } else {
                    out += "NULL";
                }
                ++paramIdx;
            } else {
                out.push_back(c);
            }
        }
        return out;
    }

    void close() { closed = true; }
};

struct MysqlTxState {
    std::shared_ptr<MysqlDbState> db{};
    bool finished = false;

    bool commit(std::string& errOut) {
        if (finished || !db || db->closed || !db->handle) {
            errOut = "Transaction is already closed";
            return false;
        }
        const auto& api = MysqlApi::instance();
        const char rc = api.commit(db->handle);
        api.autocommit(db->handle, 1);
        finished = true;
        if (rc != 0) {
            errOut = api.error(db->handle);
            return false;
        }
        return true;
    }

    bool rollback(std::string& errOut) {
        if (finished) return true;
        finished = true;
        if (!db || db->closed || !db->handle) return true;
        const auto& api = MysqlApi::instance();
        const char rc = api.rollback(db->handle);
        api.autocommit(db->handle, 1);
        if (rc != 0) {
            errOut = api.error(db->handle);
            return false;
        }
        return true;
    }

    ~MysqlTxState() {
        std::string ignored;
        rollback(ignored);
    }
};

} // namespace kinet::vm::db
