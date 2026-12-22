#pragma once

#include "kinet/core/Platform.hpp"

#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace kinet::vm::db {

struct sqlite3;
struct sqlite3_stmt;

constexpr int kSqliteOk = 0;
constexpr int kSqliteRow = 100;
constexpr int kSqliteDone = 101;
constexpr int kSqliteNull = 5;

struct SqliteApi {
    using FnOpen = int (*)(const char*, sqlite3**);
    using FnClose = int (*)(sqlite3*);
    using FnErrmsg = const char* (*)(sqlite3*);
    using FnExec = int (*)(sqlite3*, const char*, int (*)(void*, int, char**, char**), void*, char**);
    using FnFree = void (*)(void*);
    using FnChanges = int (*)(sqlite3*);
    using FnLastInsertRowid = int64_t (*)(sqlite3*);
    using FnPrepareV2 = int (*)(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
    using FnStep = int (*)(sqlite3_stmt*);
    using FnReset = int (*)(sqlite3_stmt*);
    using FnClearBindings = int (*)(sqlite3_stmt*);
    using FnFinalize = int (*)(sqlite3_stmt*);
    using FnBindInt = int (*)(sqlite3_stmt*, int, int);
    using FnBindInt64 = int (*)(sqlite3_stmt*, int, int64_t);
    using FnBindDouble = int (*)(sqlite3_stmt*, int, double);
    using FnBindText = int (*)(sqlite3_stmt*, int, const char*, int, void (*)(void*));
    using FnBindNull = int (*)(sqlite3_stmt*, int);
    using FnColumnCount = int (*)(sqlite3_stmt*);
    using FnColumnName = const char* (*)(sqlite3_stmt*, int);
    using FnColumnType = int (*)(sqlite3_stmt*, int);
    using FnColumnInt = int (*)(sqlite3_stmt*, int);
    using FnColumnInt64 = int64_t (*)(sqlite3_stmt*, int);
    using FnColumnDouble = double (*)(sqlite3_stmt*, int);
    using FnColumnText = const unsigned char* (*)(sqlite3_stmt*, int);
    using FnColumnBytes = int (*)(sqlite3_stmt*, int);

    void* lib = nullptr;
    bool loaded = false;
    std::string loadError{};

    FnOpen open = nullptr;
    FnClose close = nullptr;
    FnErrmsg errmsg = nullptr;
    FnExec exec = nullptr;
    FnFree freeFn = nullptr;
    FnChanges changes = nullptr;
    FnLastInsertRowid lastInsertRowid = nullptr;
    FnPrepareV2 prepareV2 = nullptr;
    FnStep step = nullptr;
    FnReset reset = nullptr;
    FnClearBindings clearBindings = nullptr;
    FnFinalize finalize = nullptr;
    FnBindInt bindInt = nullptr;
    FnBindInt64 bindInt64 = nullptr;
    FnBindDouble bindDouble = nullptr;
    FnBindText bindText = nullptr;
    FnBindNull bindNull = nullptr;
    FnColumnCount columnCount = nullptr;
    FnColumnName columnName = nullptr;
    FnColumnType columnType = nullptr;
    FnColumnInt columnInt = nullptr;
    FnColumnInt64 columnInt64 = nullptr;
    FnColumnDouble columnDouble = nullptr;
    FnColumnText columnText = nullptr;
    FnColumnBytes columnBytes = nullptr;

    static const SqliteApi& instance() {
        static SqliteApi api = []() {
            SqliteApi a;
            const char* candidates[] = {
#ifdef _WIN32
                "sqlite3.dll",
                "libsqlite3-0.dll",
#elif defined(__APPLE__)
                "libsqlite3.dylib",
#else
                "libsqlite3.so.0",
                "libsqlite3.so",
#endif
            };
            for (const char* name : candidates) {
                a.lib = core::platform::openLibrary(name);
                if (a.lib) break;
            }
            if (!a.lib) {
                a.loadError = "Failed to load sqlite3 runtime library";
                return a;
            }
            auto loadSym = [&](auto& dst, const char* sym) -> bool {
                dst = reinterpret_cast<std::decay_t<decltype(dst)>>(core::platform::findSymbol(a.lib, sym));
                if (!dst) {
                    a.loadError = std::string("Missing SQLite symbol: ") + sym;
                    return false;
                }
                return true;
            };
            if (!loadSym(a.open, "sqlite3_open") ||
                !loadSym(a.errmsg, "sqlite3_errmsg") ||
                !loadSym(a.exec, "sqlite3_exec") ||
                !loadSym(a.freeFn, "sqlite3_free") ||
                !loadSym(a.changes, "sqlite3_changes") ||
                !loadSym(a.lastInsertRowid, "sqlite3_last_insert_rowid") ||
                !loadSym(a.prepareV2, "sqlite3_prepare_v2") ||
                !loadSym(a.step, "sqlite3_step") ||
                !loadSym(a.reset, "sqlite3_reset") ||
                !loadSym(a.clearBindings, "sqlite3_clear_bindings") ||
                !loadSym(a.finalize, "sqlite3_finalize") ||
                !loadSym(a.bindInt, "sqlite3_bind_int") ||
                !loadSym(a.bindInt64, "sqlite3_bind_int64") ||
                !loadSym(a.bindDouble, "sqlite3_bind_double") ||
                !loadSym(a.bindText, "sqlite3_bind_text") ||
                !loadSym(a.bindNull, "sqlite3_bind_null") ||
                !loadSym(a.columnCount, "sqlite3_column_count") ||
                !loadSym(a.columnName, "sqlite3_column_name") ||
                !loadSym(a.columnType, "sqlite3_column_type") ||
                !loadSym(a.columnInt, "sqlite3_column_int") ||
                !loadSym(a.columnInt64, "sqlite3_column_int64") ||
                !loadSym(a.columnDouble, "sqlite3_column_double") ||
                !loadSym(a.columnText, "sqlite3_column_text") ||
                !loadSym(a.columnBytes, "sqlite3_column_bytes")) {
                return a;
            }
            a.close = reinterpret_cast<FnClose>(core::platform::findSymbol(a.lib, "sqlite3_close_v2"));
            if (!a.close) loadSym(a.close, "sqlite3_close");
            a.loaded = (a.close != nullptr);
            return a;
        }();
        return api;
    }
};

struct SqliteDbState {
    sqlite3* handle = nullptr;
    bool closed = false;

    void close() {
        if (!closed && handle) {
            const auto& api = SqliteApi::instance();
            if (api.loaded) api.close(handle);
            handle = nullptr;
        }
        closed = true;
    }

    ~SqliteDbState() { close(); }
};

struct SqliteStmtState {
    std::shared_ptr<SqliteDbState> db{};
    sqlite3_stmt* stmt = nullptr;
    bool closed = false;
    bool hasRow = false;
    bool colsCached = false;
    std::unordered_map<std::string, int> colMap{};

    void close() {
        if (!closed && stmt) {
            const auto& api = SqliteApi::instance();
            if (api.loaded) api.finalize(stmt);
            stmt = nullptr;
        }
        hasRow = false;
        closed = true;
    }

    int findColumn(std::string_view name) {
        if (!stmt || closed) return -1;
        if (!colsCached) {
            const auto& api = SqliteApi::instance();
            const int cnt = api.columnCount(stmt);
            for (int i = 0; i < cnt; ++i) {
                const char* cn = api.columnName(stmt, i);
                if (cn) colMap.emplace(std::string(cn), i);
            }
            colsCached = true;
        }
        if (auto it = colMap.find(std::string(name)); it != colMap.end()) {
            return it->second;
        }
        return -1;
    }

    ~SqliteStmtState() { close(); }
};

struct SqliteTxState {
    std::shared_ptr<SqliteDbState> db{};
    bool finished = false;

    bool commit(std::string& errOut) {
        if (finished || !db || db->closed || !db->handle) {
            errOut = "Transaction is already closed";
            return false;
        }
        const auto& api = SqliteApi::instance();
        if (!api.loaded || !api.exec) {
            errOut = "SQLite API is not loaded";
            finished = true;
            return false;
        }
        char* errMsg = nullptr;
        const int rc = api.exec(db->handle, "COMMIT", nullptr, nullptr, &errMsg);
        finished = true;
        if (rc != kSqliteOk) {
            errOut = errMsg ? errMsg : api.errmsg(db->handle);
            if (errMsg) api.freeFn(errMsg);
            return false;
        }
        if (errMsg) api.freeFn(errMsg);
        return true;
    }

    bool rollback(std::string& errOut) {
        if (finished) return true;
        finished = true;
        if (!db || db->closed || !db->handle) return true;
        const auto& api = SqliteApi::instance();
        if (!api.loaded || !api.exec) return false;
        char* errMsg = nullptr;
        const int rc = api.exec(db->handle, "ROLLBACK", nullptr, nullptr, &errMsg);
        if (rc != kSqliteOk) {
            errOut = errMsg ? errMsg : api.errmsg(db->handle);
            if (errMsg) api.freeFn(errMsg);
            return false;
        }
        if (errMsg) api.freeFn(errMsg);
        return true;
    }

    ~SqliteTxState() {
        std::string ignored;
        rollback(ignored);
    }
};

} // namespace kinet::vm::db
