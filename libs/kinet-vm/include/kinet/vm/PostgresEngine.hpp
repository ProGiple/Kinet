#pragma once

#include "kinet/core/Platform.hpp"

#include <cctype>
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

struct PGconn;
struct PGresult;

struct PgApi {
    using FnConnectdb = PGconn* (*)(const char* conninfo);
    using FnStatus = int (*)(const PGconn* conn);
    using FnErrorMessage = const char* (*)(const PGconn* conn);
    using FnFinish = void (*)(PGconn* conn);
    using FnExec = PGresult* (*)(PGconn* conn, const char* query);
    using FnExecParams = PGresult* (*)(PGconn* conn, const char* command, int nParams,
                                       const unsigned int* paramTypes,
                                       const char* const* paramValues,
                                       const int* paramLengths,
                                       const int* paramFormats,
                                       int resultFormat);
    using FnResultStatus = int (*)(const PGresult* res);
    using FnResultErrorMessage = const char* (*)(const PGresult* res);
    using FnClear = void (*)(PGresult* res);
    using FnNtuples = int (*)(const PGresult* res);
    using FnNfields = int (*)(const PGresult* res);
    using FnFname = const char* (*)(const PGresult* res, int column_number);
    using FnGetisnull = int (*)(const PGresult* res, int tup_num, int field_num);
    using FnGetvalue = const char* (*)(const PGresult* res, int tup_num, int field_num);
    using FnCmdTuples = const char* (*)(PGresult* res);

    static constexpr int CONNECTION_OK = 0;
    static constexpr int PGRES_COMMAND_OK = 1;
    static constexpr int PGRES_TUPLES_OK = 2;

    core::platform::DynLibHandle lib = nullptr;
    bool loaded = false;
    std::string loadError{};

    FnConnectdb connectdb = nullptr;
    FnStatus status = nullptr;
    FnErrorMessage errorMessage = nullptr;
    FnFinish finish = nullptr;
    FnExec exec = nullptr;
    FnExecParams execParams = nullptr;
    FnResultStatus resultStatus = nullptr;
    FnResultErrorMessage resultErrorMessage = nullptr;
    FnClear clear = nullptr;
    FnNtuples ntuples = nullptr;
    FnNfields nfields = nullptr;
    FnFname fname = nullptr;
    FnGetisnull getisnull = nullptr;
    FnGetvalue getvalue = nullptr;
    FnCmdTuples cmdTuples = nullptr;

    static const PgApi& instance() {
        static PgApi api = []() {
            PgApi a;
            const char* candidates[] = {
#ifdef _WIN32
                "libpq.dll",
#elif defined(__APPLE__)
                "libpq.5.dylib",
                "libpq.dylib",
#else
                "libpq.so.5",
                "libpq.so",
#endif
            };
            for (const char* name : candidates) {
                a.lib = core::platform::openLibrary(name);
                if (a.lib) break;
            }
            if (!a.lib) {
                a.loadError = "Failed to load libpq (install PostgreSQL client library)";
                return a;
            }
            auto loadSym = [&](auto& dst, const char* sym) -> bool {
                dst = reinterpret_cast<std::decay_t<decltype(dst)>>(core::platform::findSymbol(a.lib, sym));
                if (!dst) {
                    a.loadError = std::string("Missing libpq symbol: ") + sym;
                    return false;
                }
                return true;
            };
            if (!loadSym(a.connectdb, "PQconnectdb") ||
                !loadSym(a.status, "PQstatus") ||
                !loadSym(a.errorMessage, "PQerrorMessage") ||
                !loadSym(a.finish, "PQfinish") ||
                !loadSym(a.exec, "PQexec") ||
                !loadSym(a.execParams, "PQexecParams") ||
                !loadSym(a.resultStatus, "PQresultStatus") ||
                !loadSym(a.resultErrorMessage, "PQresultErrorMessage") ||
                !loadSym(a.clear, "PQclear") ||
                !loadSym(a.ntuples, "PQntuples") ||
                !loadSym(a.nfields, "PQnfields") ||
                !loadSym(a.fname, "PQfname") ||
                !loadSym(a.getisnull, "PQgetisnull") ||
                !loadSym(a.getvalue, "PQgetvalue") ||
                !loadSym(a.cmdTuples, "PQcmdTuples")) {
                return a;
            }
            a.loaded = true;
            return a;
        }();
        return api;
    }
};

struct PgConnParams {
    std::string host = "127.0.0.1";
    int port = 5432;
    std::string user = "postgres";
    std::string password{};
    std::string database = "postgres";
};

inline bool parsePostgresUrl(std::string_view url, PgConnParams& out) {
    if (url.starts_with("postgresql://")) url.remove_prefix(13);
    else if (url.starts_with("postgres://")) url.remove_prefix(11);
    else return false;

    const size_t slashPos = url.find('/');
    std::string_view authAndHost = (slashPos == std::string_view::npos) ? url : url.substr(0, slashPos);
    if (slashPos != std::string_view::npos) {
        std::string_view dbPart = url.substr(slashPos + 1);
        const size_t qPos = dbPart.find('?');
        out.database = std::string((qPos == std::string_view::npos) ? dbPart : dbPart.substr(0, qPos));
    }
    const size_t atPos = authAndHost.rfind('@');
    std::string_view hostPort = authAndHost;
    if (atPos != std::string_view::npos) {
        const std::string_view auth = authAndHost.substr(0, atPos);
        hostPort = authAndHost.substr(atPos + 1);
        const size_t colPos = auth.find(':');
        if (colPos != std::string_view::npos) {
            out.user = std::string(auth.substr(0, colPos));
            out.password = std::string(auth.substr(colPos + 1));
        } else {
            out.user = std::string(auth);
        }
    }
    const size_t hpCol = hostPort.rfind(':');
    if (hpCol != std::string_view::npos) {
        out.host = std::string(hostPort.substr(0, hpCol));
        const std::string portStr(hostPort.substr(hpCol + 1));
        if (!portStr.empty()) out.port = std::atoi(portStr.c_str());
    } else if (!hostPort.empty()) {
        out.host = std::string(hostPort);
    }
    return true;
}

inline std::string convertQMarksToPgParams(std::string_view sql) {
    std::string out;
    out.reserve(sql.size() + 16);
    bool inSingle = false;
    bool inDouble = false;
    bool inLineComment = false;
    int idx = 1;
    for (size_t i = 0; i < sql.size(); ++i) {
        const char ch = sql[i];
        if (inLineComment) {
            out.push_back(ch);
            if (ch == '\n') inLineComment = false;
            continue;
        }
        if (inSingle) {
            out.push_back(ch);
            if (ch == '\'') {
                if (i + 1 < sql.size() && sql[i + 1] == '\'') {
                    out.push_back(sql[++i]);
                } else {
                    inSingle = false;
                }
            }
            continue;
        }
        if (inDouble) {
            out.push_back(ch);
            if (ch == '"') {
                if (i + 1 < sql.size() && sql[i + 1] == '"') {
                    out.push_back(sql[++i]);
                } else {
                    inDouble = false;
                }
            }
            continue;
        }
        if (ch == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
            inLineComment = true;
            out.push_back(ch);
            out.push_back(sql[++i]);
            continue;
        }
        if (ch == '\'') {
            inSingle = true;
            out.push_back(ch);
        } else if (ch == '"') {
            inDouble = true;
            out.push_back(ch);
        } else if (ch == '?') {
            out.push_back('$');
            out += std::to_string(idx++);
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

struct PgDbState {
    PGconn* conn = nullptr;
    bool closed = false;
    int64_t lastInsertId = 0;
    int lastChanges = 0;

    ~PgDbState() { close(); }

    void close() {
        if (!closed && conn) {
            const auto& api = PgApi::instance();
            if (api.finish) api.finish(conn);
        }
        conn = nullptr;
        closed = true;
    }
};

struct PgResultState {
    PGresult* res = nullptr;
    int curRow = -1;
    int numRows = 0;
    int numCols = 0;
    bool closed = false;
    std::unordered_map<std::string, int> colNameMap{};

    ~PgResultState() { close(); }

    void close() {
        if (!closed && res) {
            const auto& api = PgApi::instance();
            if (api.clear) api.clear(res);
        }
        res = nullptr;
        closed = true;
    }

    int findCol(std::string_view name) const {
        auto it = colNameMap.find(std::string(name));
        return (it != colNameMap.end()) ? it->second : -1;
    }
};

struct PgStmtState {
    std::shared_ptr<PgDbState> db{};
    std::string pgSql{};
    std::vector<std::string> paramValues{};
    std::vector<bool> paramIsNull{};
    bool closed = false;

    void ensureParamSize(int oneBasedIdx) {
        if (oneBasedIdx <= 0 || oneBasedIdx > 65535) return;
        const size_t n = static_cast<size_t>(oneBasedIdx);
        if (paramValues.size() < n) {
            paramValues.resize(n);
            paramIsNull.resize(n, true);
        }
    }

    bool executeUpdate(int& outChanges, std::string& outErr) {
        if (closed || !db || db->closed || !db->conn) {
            outErr = "PostgreSQL statement is closed";
            return false;
        }
        const auto& api = PgApi::instance();
        std::vector<const char*> ptrs(paramValues.size(), nullptr);
        for (size_t i = 0; i < paramValues.size(); ++i) {
            if (!paramIsNull[i]) ptrs[i] = paramValues[i].c_str();
        }
        PGresult* res = api.execParams(
            db->conn, pgSql.c_str(), static_cast<int>(ptrs.size()),
            nullptr, ptrs.empty() ? nullptr : ptrs.data(), nullptr, nullptr, 0);
        if (!res) {
            outErr = api.errorMessage ? api.errorMessage(db->conn) : "PQexecParams failed";
            return false;
        }
        const int st = api.resultStatus(res);
        if (st != PgApi::PGRES_COMMAND_OK && st != PgApi::PGRES_TUPLES_OK) {
            outErr = api.resultErrorMessage ? api.resultErrorMessage(res) : "PostgreSQL query failed";
            api.clear(res);
            return false;
        }
        const char* tup = api.cmdTuples ? api.cmdTuples(res) : "";
        outChanges = (tup && *tup) ? std::atoi(tup) : 0;
        db->lastChanges = outChanges;
        api.clear(res);
        return true;
    }

    std::shared_ptr<PgResultState> executeQuery(std::string& outErr) {
        if (closed || !db || db->closed || !db->conn) {
            outErr = "PostgreSQL statement is closed";
            return nullptr;
        }
        const auto& api = PgApi::instance();
        std::vector<const char*> ptrs(paramValues.size(), nullptr);
        for (size_t i = 0; i < paramValues.size(); ++i) {
            if (!paramIsNull[i]) ptrs[i] = paramValues[i].c_str();
        }
        PGresult* res = api.execParams(
            db->conn, pgSql.c_str(), static_cast<int>(ptrs.size()),
            nullptr, ptrs.empty() ? nullptr : ptrs.data(), nullptr, nullptr, 0);
        if (!res) {
            outErr = api.errorMessage ? api.errorMessage(db->conn) : "PQexecParams failed";
            return nullptr;
        }
        const int st = api.resultStatus(res);
        if (st != PgApi::PGRES_TUPLES_OK && st != PgApi::PGRES_COMMAND_OK) {
            outErr = api.resultErrorMessage ? api.resultErrorMessage(res) : "PostgreSQL query failed";
            api.clear(res);
            return nullptr;
        }
        auto rs = std::make_shared<PgResultState>();
        rs->res = res;
        rs->numRows = api.ntuples(res);
        rs->numCols = api.nfields(res);
        for (int c = 0; c < rs->numCols; ++c) {
            const char* fn = api.fname(res, c);
            if (fn) rs->colNameMap.emplace(fn, c);
        }
        return rs;
    }
};

struct PgTxState {
    std::shared_ptr<PgDbState> db{};
    bool active = false;

    ~PgTxState() {
        if (active && db && !db->closed && db->conn) {
            const auto& api = PgApi::instance();
            if (api.exec) {
                if (PGresult* r = api.exec(db->conn, "ROLLBACK")) api.clear(r);
            }
            active = false;
        }
    }

    bool commit(std::string& outErr) {
        if (!active) return true;
        if (!db || db->closed || !db->conn) {
            active = false;
            outErr = "PostgreSQL connection is closed";
            return false;
        }
        const auto& api = PgApi::instance();
        if (!api.loaded || !api.exec) {
            active = false;
            outErr = "PostgreSQL API is not loaded";
            return false;
        }
        PGresult* r = api.exec(db->conn, "COMMIT");
        if (!r || api.resultStatus(r) != PgApi::PGRES_COMMAND_OK) {
            outErr = r ? api.resultErrorMessage(r) : "PostgreSQL COMMIT failed";
            if (r) api.clear(r);
            return false;
        }
        api.clear(r);
        active = false;
        return true;
    }

    bool rollback(std::string& outErr) {
        if (!active) return true;
        if (!db || db->closed || !db->conn) {
            active = false;
            return true;
        }
        const auto& api = PgApi::instance();
        if (!api.loaded || !api.exec) {
            active = false;
            return false;
        }
        PGresult* r = api.exec(db->conn, "ROLLBACK");
        if (!r || api.resultStatus(r) != PgApi::PGRES_COMMAND_OK) {
            outErr = r ? api.resultErrorMessage(r) : "PostgreSQL ROLLBACK failed";
            if (r) api.clear(r);
            return false;
        }
        api.clear(r);
        active = false;
        return true;
    }
};

} // namespace kinet::vm::db
