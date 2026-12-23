#include "kinet/ir/Serializer.hpp"
#include "kinet/vm/Vm.hpp"
#include "kinet/vm/HttpEngine.hpp"
#include "kinet/vm/SqliteEngine.hpp"
#include "kinet/vm/MysqlEngine.hpp"
#include "kinet/vm/CryptoEngine.hpp"
#include "kinet/core/Platform.hpp"
#include "kinet/core/Target.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <regex>
#include <sstream>
#include <thread>
#include <unordered_map>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <process.h>
#endif

namespace kinet::vm {

namespace {

inline constexpr uint64_t kReflectTagMask   = 0xFFFF000000000000ULL;
inline constexpr uint64_t kReflectIdxMask   = 0x0000FFFFFFFFFFFFULL;
inline constexpr uint64_t kTagField         = 1ULL << 48;
inline constexpr uint64_t kTagMethod        = 2ULL << 48;
inline constexpr uint64_t kTagParam         = 3ULL << 48;

inline int64_t asI64(uint64_t v) noexcept { return std::bit_cast<int64_t>(v); }
inline uint64_t fromI64(int64_t v) noexcept { return std::bit_cast<uint64_t>(v); }
inline double asF64(uint64_t v) noexcept { return std::bit_cast<double>(v); }
inline uint64_t fromF64(double v) noexcept { return std::bit_cast<uint64_t>(v); }

inline ObjectHeader* asObjPtr(uint64_t v) noexcept {
    return reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(v));
}

inline uint64_t fromObjPtr(ObjectHeader* p) noexcept {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
}

std::string_view formatDoubleBuf(double v, char* buf, size_t cap) noexcept {
    const auto [ptr, ec] = std::to_chars(buf, buf + cap, v);
    if (ec == std::errc{}) {
        return std::string_view(buf, static_cast<size_t>(ptr - buf));
    }
    return "0";
}

inline uint64_t readPackedBits(const uint64_t* slots, const ir::BitFieldDesc& bf) noexcept {
    const uint32_t wordIdx = bf.bitOffset / 64u;
    const uint32_t bitInWord = bf.bitOffset % 64u;
    const uint8_t width = bf.bitWidth;
    if (width == 0 || width > 64u) return 0;

    uint64_t raw = slots[wordIdx] >> bitInWord;
    if (bitInWord + width > 64u) {
        raw |= (slots[wordIdx + 1u] << (64u - bitInWord));
    }

    if (width < 64u) {
        const uint64_t mask = (uint64_t(1) << width) - 1u;
        raw &= mask;
        if (bf.isSigned && (raw & (uint64_t(1) << (width - 1u))) != 0) {
            raw |= ~mask;
        }
    }
    return raw;
}

inline void writePackedBits(uint64_t* slots, const ir::BitFieldDesc& bf, uint64_t val) noexcept {
    const uint32_t wordIdx = bf.bitOffset / 64u;
    const uint32_t bitInWord = bf.bitOffset % 64u;
    const uint8_t width = bf.bitWidth;
    if (width == 0 || width > 64u) return;
    const uint64_t mask = (width == 64u) ? ~uint64_t(0) : ((uint64_t(1) << width) - 1u);
    const uint64_t maskedVal = val & mask;

    const uint64_t loMask = mask << bitInWord;
    slots[wordIdx] = (slots[wordIdx] & ~loMask) | (maskedVal << bitInWord);
    if (bitInWord + width > 64u) {
        const uint32_t hiBits = (bitInWord + width) - 64u;
        const uint64_t hiMask = (uint64_t(1) << hiBits) - 1u;
        slots[wordIdx + 1u] = (slots[wordIdx + 1u] & ~hiMask) | (maskedVal >> (64u - bitInWord));
    }
}

int64_t ipow(int64_t base, int64_t exp) noexcept {
    uint64_t result = 1;
    uint64_t e = static_cast<uint64_t>(exp);
    uint64_t b = static_cast<uint64_t>(base);
    while (e > 0) {
        if ((e & 1u) != 0) result *= b;
        b *= b;
        e >>= 1u;
    }
    return static_cast<int64_t>(result);
}

bool validateBytecodeModule(const ir::BytecodeModule& mod, std::string& outErr) {
    using namespace ir;
    if (mod.initFuncIdx && *mod.initFuncIdx >= mod.functions.size()) {
        outErr = "Invalid initFuncIdx in bytecode module";
        return false;
    }
    for (const auto& rb : mod.runtimeBootstrap) {
        if (rb.funcIdx >= mod.functions.size()) {
            outErr = "Invalid runtimeBootstrap funcIdx in bytecode module";
            return false;
        }
    }
    for (const auto& cls : mod.classes) {
        for (const auto& bf : cls.bitFields) {
            if (bf.bitWidth == 0 || bf.bitWidth > 64u) {
                outErr = "Invalid bitfield width in class '" + cls.name + "'";
                return false;
            }
            const uint32_t endWord = (static_cast<uint32_t>(bf.bitOffset) + bf.bitWidth - 1u) / 64u;
            if (endWord >= cls.totalSlots) {
                outErr = "Bitfield out of bounds in class '" + cls.name + "'";
                return false;
            }
        }
        for (const uint16_t fnIdx : cls.vtable) {
            if (fnIdx != 0xFFFFu && fnIdx >= mod.functions.size()) {
                outErr = "Invalid vtable function index in class '" + cls.name + "'";
                return false;
            }
        }
        if (cls.zeroArgCtorFuncIdx != 0xFFFFu && cls.zeroArgCtorFuncIdx >= mod.functions.size()) {
            outErr = "Invalid zeroArgCtorFuncIdx in class '" + cls.name + "'";
            return false;
        }
    }
    for (const auto& fn : mod.functions) {
        for (const uint8_t r : fn.refRegSlots) {
            if (r >= fn.maxRegs) {
                outErr = "refRegSlot out of bounds in '" + fn.name + "'";
                return false;
            }
        }
        for (const auto& u : fn.unionRegSlots) {
            if (static_cast<uint16_t>(u.tagReg) + 1u >= fn.maxRegs) {
                outErr = "unionRegSlot out of bounds in '" + fn.name + "'";
                return false;
            }
        }
        const size_t codeLen = fn.code.size();
        for (size_t ip = 0; ip < codeLen; ++ip) {
            const uint32_t inst = fn.code[ip];
            const OpCode op = decodeOp(inst);
            if (static_cast<uint8_t>(op) >= static_cast<uint8_t>(OpCode::Count)) {
                outErr = "Invalid opcode in function '" + fn.name + "'";
                return false;
            }
            const uint8_t a = decodeA(inst);
            const uint8_t b = decodeB(inst);
            const uint8_t c = decodeC(inst);
            auto checkReg = [&](uint16_t reg) -> bool {
                if (reg >= fn.maxRegs) {
                    outErr = "Register index out of bounds in '" + fn.name + "'";
                    return false;
                }
                return true;
            };
            switch (op) {
                case OpCode::LoadI16:
                case OpCode::LoadBool:
                case OpCode::LoadNull:
                    if (!checkReg(a)) return false;
                    break;
                case OpCode::LoadKI64:
                    if (!checkReg(a)) return false;
                    if (decodeBx(inst) >= mod.constants.ints.size()) {
                        outErr = "Int constant index out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::LoadKF64:
                    if (!checkReg(a)) return false;
                    if (decodeBx(inst) >= mod.constants.floats.size()) {
                        outErr = "Float constant index out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::LoadKStr:
                    if (!checkReg(static_cast<uint16_t>(a) + kStringSlots - 1u)) return false;
                    if (decodeBx(inst) >= mod.constants.strings.size()) {
                        outErr = "String constant index out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::NewObjSafe:
                case OpCode::NewObjOwned:
                case OpCode::NewObjArena:
                    if (!checkReg(a)) return false;
                    if (decodeBx(inst) >= mod.classes.size()) {
                        outErr = "Class index out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::Call:
                    if (!checkReg(a)) return false;
                    if (decodeBx(inst) >= mod.functions.size()) {
                        outErr = "Call function index out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::CallExtern:
                    if (!checkReg(a)) return false;
                    if (decodeBx(inst) >= mod.externFuncs.size()) {
                        outErr = "CallExtern index out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::LoadGlobal:
                case OpCode::SetGlobal:
                    if (!checkReg(a)) return false;
                    if (decodeBx(inst) >= mod.globalSlots) {
                        outErr = "Global slot out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::Jmp:
                case OpCode::JmpIfFalse:
                case OpCode::JmpIfTrue: {
                    if (op != OpCode::Jmp && !checkReg(a)) return false;
                    const ptrdiff_t target = static_cast<ptrdiff_t>(ip + 1) + decodeSBx(inst);
                    if (target < 0 || static_cast<size_t>(target) >= codeLen) {
                        outErr = "Jump target out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                }
                case OpCode::MovN:
                    if (c > 0 && (!checkReg(static_cast<uint16_t>(a) + c - 1u) || !checkReg(static_cast<uint16_t>(b) + c - 1u))) return false;
                    break;
                case OpCode::StrClone:
                case OpCode::StrEq:
                case OpCode::StrConcat:
                case OpCode::GetFieldStr:
                case OpCode::SetFieldStr:
                    if (!checkReg(static_cast<uint16_t>(a) + (op == OpCode::SetFieldStr ? 0u : kStringSlots - 1u))) return false;
                    if ((op == OpCode::StrClone || op == OpCode::StrEq || op == OpCode::StrConcat || op == OpCode::SetFieldStr) &&
                        !checkReg(static_cast<uint16_t>(b) + (op == OpCode::GetFieldStr ? 0u : kStringSlots - 1u))) return false;
                    if (op == OpCode::StrConcat && !checkReg(static_cast<uint16_t>(c) + kStringSlots - 1u)) return false;
                    break;
                case OpCode::AddI64: case OpCode::SubI64: case OpCode::MulI64:
                case OpCode::DivI64: case OpCode::ModI64: case OpCode::PowI64:
                case OpCode::BandI64: case OpCode::BorI64: case OpCode::ShlI64: case OpCode::ShrI64:
                case OpCode::AddF64: case OpCode::SubF64: case OpCode::MulF64: case OpCode::DivF64:
                case OpCode::CmpEqI64: case OpCode::CmpNeI64: case OpCode::CmpLtI64:
                case OpCode::CmpLeI64: case OpCode::CmpGtI64: case OpCode::CmpGeI64:
                case OpCode::CmpEqF64: case OpCode::CmpLtF64: case OpCode::CmpLeF64:
                case OpCode::ArrGet: case OpCode::ArrSet:
                    if (!checkReg(a) || !checkReg(b) || !checkReg(c)) return false;
                    break;
                case OpCode::Mov: case OpCode::NegI64: case OpCode::NegF64:
                case OpCode::NotBool: case OpCode::I64ToF64: case OpCode::F64ToI64:
                case OpCode::GetField: case OpCode::SetField:
                case OpCode::ArrLen:
                case OpCode::AddI64Imm: case OpCode::SubI64Imm:
                case OpCode::CmpLtI64Imm: case OpCode::CmpLeI64Imm:
                    if (!checkReg(a) || !checkReg(b)) return false;
                    break;
                case OpCode::Ret:
                    if (b > 0 && !checkReg(static_cast<uint16_t>(a) + b - 1u)) return false;
                    break;
                case OpCode::HostCall:
                case OpCode::CallVirtual:
                case OpCode::FreeObj:
                case OpCode::Throw:
                case OpCode::PrintI64:
                case OpCode::PrintF64:
                case OpCode::PrintBool:
                    if (!checkReg(a)) return false;
                    break;
                case OpCode::PrintStr:
                    if (!checkReg(static_cast<uint16_t>(a) + kStringSlots - 1u)) return false;
                    break;
                case OpCode::NewArr:
                case OpCode::PromoteArenaObj:
                    if (!checkReg(a) || !checkReg(b)) return false;
                    break;
                default:
                    break;
            }
        }
        for (const auto& eh : fn.exceptionHandlers) {
            if (eh.tryStart > codeLen || eh.tryEnd > codeLen || eh.handlerIp >= codeLen) {
                outErr = "Exception handler IP out of bounds in '" + fn.name + "'";
                return false;
            }
            if (!eh.isUnwind && eh.errReg >= fn.maxRegs) {
                outErr = "Exception handler errReg out of bounds in '" + fn.name + "'";
                return false;
            }
        }
    }
    return true;
}

}

struct VirtualMachine::ConcurrencyRuntime {
    struct OnceLockEntry {
        bool locked = false;
        std::condition_variable cv{};
    };

    struct ChannelBox {
        uint8_t elemKind = 0;
        uint8_t elemSlots = 1;
        std::mutex mtx{};
        std::condition_variable cv{};
        std::deque<std::vector<uint64_t>> queue{};
        bool closed = false;
        std::atomic<uint32_t> refCount{1};
    };

    struct SharedBox {
        uint8_t elemKind = 0;
        uint8_t elemSlots = 1;
        std::vector<uint64_t> data{};
        std::atomic<uint32_t> refCount{1};
    };

    struct ThreadBox {
        std::thread worker{};
        std::atomic<bool> started{false};
        std::atomic<bool> running{false};
        ObjectHeader* actionObj = nullptr;
        bool ownsAction = false;
        std::mutex joinMtx{};
        bool joined = false;
        std::string workerError{};
        ObjectHeader* workerEx = nullptr;
    };

    struct TaskScopeBox {
        std::mutex mtx{};
        std::vector<std::thread> workers{};
        std::vector<std::pair<ObjectHeader*, bool>> ownedActions{};
        std::string firstError{};
        ObjectHeader* firstEx = nullptr;
    };

    struct IncomingBox {
        uint8_t elemKind = 0;
        uint8_t elemSlots = 1;
        std::thread worker{};
        std::mutex mtx{};
        std::condition_variable cv{};
        std::atomic<bool> ready{false};
        bool completed = false;
        bool cancelled = false;
        std::vector<uint64_t> resultSlots{};
        ObjectHeader* thrownEx = nullptr;
        std::string error{};
        std::atomic<uint32_t> refCount{1};
        std::mutex joinMtx{};
        bool joined = false;
        std::vector<std::function<void()>> continuations{};

        bool completeWith(std::vector<uint64_t> slots) {
            std::vector<std::function<void()>> cbs;
            {
                std::lock_guard<std::mutex> lk(mtx);
                if (completed) return false;
                completed = true;
                resultSlots = std::move(slots);
                ready.store(true, std::memory_order_release);
                cbs.swap(continuations);
            }
            cv.notify_all();
            for (auto& cb : cbs) cb();
            return true;
        }

        bool failWith(ObjectHeader* ex, std::string msg, bool markCancelled = false) {
            std::vector<std::function<void()>> cbs;
            {
                std::lock_guard<std::mutex> lk(mtx);
                if (completed) return false;
                completed = true;
                cancelled = markCancelled;
                thrownEx = ex;
                error = std::move(msg);
                ready.store(true, std::memory_order_release);
                cbs.swap(continuations);
            }
            cv.notify_all();
            for (auto& cb : cbs) cb();
            return true;
        }

        void onReady(std::function<void()> cb) {
            bool runNow = false;
            {
                std::lock_guard<std::mutex> lk(mtx);
                if (completed) {
                    runNow = true;
                } else {
                    continuations.push_back(std::move(cb));
                }
            }
            if (runNow) cb();
        }

        void waitForReady() {
            {
                std::lock_guard<std::mutex> jlk(joinMtx);
                if (worker.joinable()) worker.join();
                joined = true;
            }
            if (!ready.load(std::memory_order_acquire)) {
                std::unique_lock<std::mutex> lk(mtx);
                cv.wait(lk, [&]() { return ready.load(std::memory_order_acquire); });
            }
        }
    };

    struct ThreadPoolBox {
        std::mutex mtx{};
        std::condition_variable cv{};
        std::deque<std::function<void()>> tasks{};
        std::vector<std::thread> workers{};
        bool stopping = false;
        size_t numThreads = 0;

        explicit ThreadPoolBox(size_t n) : numThreads(std::max<size_t>(1, n)) {
            workers.reserve(numThreads);
            for (size_t i = 0; i < numThreads; ++i) {
                workers.emplace_back([this]() {
                    for (;;) {
                        std::function<void()> task;
                        {
                            std::unique_lock<std::mutex> lk(mtx);
                            cv.wait(lk, [&]() { return stopping || !tasks.empty(); });
                            if (stopping && tasks.empty()) return;
                            task = std::move(tasks.front());
                            tasks.pop_front();
                        }
                        if (task) task();
                    }
                });
            }
        }

        bool submit(std::function<void()> task) {
            {
                std::lock_guard<std::mutex> lk(mtx);
                if (stopping) return false;
                tasks.push_back(std::move(task));
            }
            cv.notify_one();
            return true;
        }

        void shutdown() {
            std::vector<std::thread> toJoin;
            {
                std::lock_guard<std::mutex> lk(mtx);
                if (stopping) return;
                stopping = true;
                toJoin.swap(workers);
            }
            cv.notify_all();
            for (auto& w : toJoin) {
                if (w.joinable()) w.join();
            }
        }

        ~ThreadPoolBox() { shutdown(); }
    };

    std::mutex onceMutex{};
    std::unordered_map<uint16_t, std::unique_ptr<OnceLockEntry>> onceLocks{};

    std::mutex regMutex{};
    uint64_t nextHandle = 1;
    std::unordered_map<uint64_t, std::shared_ptr<ChannelBox>> channels{};
    std::unordered_map<uint64_t, std::shared_ptr<SharedBox>> shareds{};
    std::unordered_map<uint64_t, std::shared_ptr<IncomingBox>> incomings{};
    std::unordered_map<uint64_t, std::shared_ptr<ThreadPoolBox>> threadPools{};
    std::shared_ptr<ThreadPoolBox> defaultPool{};
    std::vector<std::thread> timeoutWaiters{};
    std::atomic<bool> shuttingDown{false};

    std::shared_ptr<ThreadPoolBox> getOrCreateDefaultPool() {
        std::lock_guard<std::mutex> lk(regMutex);
        if (!defaultPool) {
            const unsigned hc = std::thread::hardware_concurrency();
            defaultPool = std::make_shared<ThreadPoolBox>(std::max<size_t>(2, hc));
        }
        return defaultPool;
    }
    std::unordered_map<uint64_t, std::string> filePaths{};
    std::unordered_map<uint64_t, std::shared_ptr<std::ifstream>> fileReaders{};
    std::unordered_map<uint64_t, std::shared_ptr<std::ofstream>> fileWriters{};
    uint64_t nextIoId = 1;
    struct HttpResponseBox {
        int statusCode = 200;
        std::vector<std::pair<std::string, std::string>> headers{};
        std::string body{};
    };

    struct HttpContextBox {
        const http::HttpRequestView* req = nullptr;
        http::HttpResponseData* resp = nullptr;
    };

    struct HttpRouteEntry {
        struct ParamBind {
            enum class Kind { Context, Path, Body };
            Kind kind = Kind::Context;
            std::string name{};
            bool isInt = false;
        };
        std::string method{};
        std::string pattern{};
        bool isController = false;
        ObjectHeader* handlerOrController = nullptr;
        uint16_t handleVslot = 0;
        uint16_t fnIdx = 0;
        std::vector<ParamBind> binds{};
        bool returnsString = false;
    };

    struct HttpServerBox {
        http::HttpServerState engine{};
        std::mutex routesMutex{};
        std::vector<HttpRouteEntry> routes{};
    };

    struct ScannerBox {
        std::unique_ptr<std::istream> ownedStream{};
        std::istream* stream = nullptr;
        bool closed = false;
    };

    std::unordered_map<uint64_t, std::unique_ptr<std::ofstream>> printWriters{};
    std::unordered_map<uint64_t, std::shared_ptr<ScannerBox>> scanners{};
    std::unordered_map<uint64_t, std::shared_ptr<std::mutex>> mutexes{};
    std::unordered_map<uint64_t, std::shared_ptr<http::HttpClientState>> httpClients{};
    std::unordered_map<uint64_t, std::shared_ptr<HttpResponseBox>> httpResponses{};
    std::unordered_map<uint64_t, std::shared_ptr<HttpServerBox>> httpServers{};
    std::unordered_map<uint64_t, std::shared_ptr<HttpContextBox>> httpContexts{};
    struct DbConnBox {
        bool isMysql = false;
        std::shared_ptr<db::SqliteDbState> sqlite{};
        std::shared_ptr<db::MysqlDbState> mysql{};
        bool isOpen() const noexcept {
            return isMysql ? (mysql && !mysql->closed && mysql->handle) : (sqlite && !sqlite->closed && sqlite->handle);
        }
        void close() {
            if (mysql) mysql->close();
            if (sqlite) sqlite->close();
        }
    };
    struct DbStmtBox {
        bool isMysql = false;
        std::shared_ptr<db::SqliteStmtState> sqlite{};
        std::shared_ptr<db::MysqlStmtState> mysql{};
    };
    struct DbResultBox {
        bool isMysql = false;
        std::shared_ptr<db::SqliteStmtState> sqlite{};
        std::shared_ptr<db::MysqlResultState> mysql{};
    };
    struct DbTxBox {
        bool isMysql = false;
        std::shared_ptr<db::SqliteTxState> sqlite{};
        std::shared_ptr<db::MysqlTxState> mysql{};
    };

    std::unordered_map<uint64_t, std::shared_ptr<DbConnBox>> dbConns{};
    std::unordered_map<uint64_t, std::shared_ptr<DbStmtBox>> dbStmts{};
    std::unordered_map<uint64_t, std::shared_ptr<DbResultBox>> dbResults{};
    std::unordered_map<uint64_t, std::shared_ptr<DbTxBox>> dbTxs{};
    std::unordered_map<uint64_t, http::sock::SocketHandle> tcpSockets{};
    std::unordered_map<ObjectHeader*, std::shared_ptr<ThreadBox>> threads{};

    ~ConcurrencyRuntime() {
        for (auto& [id, sb] : httpServers) {
            if (sb) sb->engine.stop();
        }
    }

    static void destroyBoxPayload(uint8_t elemKind,
                                  uint8_t elemSlots,
                                  std::vector<uint64_t>& slots,
                                  VmHeap& heap,
                                  const ir::BytecodeModule& mod) {
        if (slots.empty()) return;
        if (elemKind == 1 && slots.size() >= ir::kStringSlots) {
            StringFrame sf = StringFrame::loadFromSlots(slots.data());
            sf.destroy();
        } else if (elemKind == 2 && elemSlots == 1) {
            ObjectHeader* obj = asObjPtr(slots[0]);
            if (obj && obj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                (void)heap.freeOwned(obj, mod);
            }
        }
        slots.clear();
    }

    void reset() {
        onceLocks.clear();
        channels.clear();
        shareds.clear();
        incomings.clear();
        threads.clear();
        filePaths.clear();
        fileReaders.clear();
        fileWriters.clear();
        printWriters.clear();
        scanners.clear();
        mutexes.clear();
        for (auto& [id, sb] : httpServers) {
            if (sb) sb->engine.stop();
        }
        httpServers.clear();
        httpClients.clear();
        httpResponses.clear();
        httpContexts.clear();
        dbResults.clear();
        dbStmts.clear();
        dbTxs.clear();
        dbConns.clear();
        for (auto& [id, fd] : tcpSockets) {
            if (fd != http::sock::kInvalid) {
                http::sock::close(fd);
            }
        }
        tcpSockets.clear();
        nextIoId = 1;
        nextHandle = 1;
    }

    void shutdownAll(VmHeap& heap, const ir::BytecodeModule& mod) {
        shuttingDown.store(true, std::memory_order_release);
        std::vector<std::shared_ptr<ThreadBox>> allThreads;
        std::vector<std::shared_ptr<IncomingBox>> allIncomings;
        std::vector<std::shared_ptr<ThreadPoolBox>> allPools;
        std::vector<std::thread> allWaiters;
        std::shared_ptr<ThreadPoolBox> defPool;
        {
            std::lock_guard<std::mutex> lk(regMutex);
            for (auto& [k, tb] : threads) allThreads.push_back(tb);
            for (auto& [k, ib] : incomings) allIncomings.push_back(ib);
            for (auto& [k, tp] : threadPools) allPools.push_back(tp);
            allWaiters.swap(timeoutWaiters);
            defPool = std::move(defaultPool);
        }
        for (auto& ib : allIncomings) {
            if (ib) ib->cv.notify_all();
        }
        for (auto& w : allWaiters) {
            if (w.joinable()) w.join();
        }
        if (defPool) defPool->shutdown();
        for (auto& tp : allPools) {
            if (tp) tp->shutdown();
        }
        for (auto& tb : allThreads) {
            std::lock_guard<std::mutex> jlk(tb->joinMtx);
            if (tb->worker.joinable()) tb->worker.join();
            tb->joined = true;
            if (tb->ownsAction && tb->actionObj &&
                tb->actionObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                (void)heap.freeOwned(tb->actionObj, mod);
                tb->actionObj = nullptr;
            }
            if (tb->workerEx && tb->workerEx->color == static_cast<uint8_t>(HeapColor::Owned)) {
                (void)heap.freeOwned(tb->workerEx, mod);
                tb->workerEx = nullptr;
            }
        }
        for (auto& ib : allIncomings) {
            std::lock_guard<std::mutex> jlk(ib->joinMtx);
            if (ib->worker.joinable()) ib->worker.join();
            ib->joined = true;
            destroyBoxPayload(ib->elemKind, ib->elemSlots, ib->resultSlots, heap, mod);
            if (ib->thrownEx && ib->thrownEx->color == static_cast<uint8_t>(HeapColor::Owned)) {
                (void)heap.freeOwned(ib->thrownEx, mod);
                ib->thrownEx = nullptr;
            }
        }
        std::vector<std::shared_ptr<ChannelBox>> allChannels;
        std::vector<std::shared_ptr<SharedBox>> allShareds;
        {
            std::lock_guard<std::mutex> lk(regMutex);
            for (auto& [k, cb] : channels) allChannels.push_back(cb);
            for (auto& [k, sb] : shareds) allShareds.push_back(sb);
            threads.clear();
            incomings.clear();
            channels.clear();
            shareds.clear();
            onceLocks.clear();
        }
        for (auto& cb : allChannels) {
            std::lock_guard<std::mutex> clk(cb->mtx);
            while (!cb->queue.empty()) {
                destroyBoxPayload(cb->elemKind, cb->elemSlots, cb->queue.front(), heap, mod);
                cb->queue.pop_front();
            }
        }
        for (auto& sb : allShareds) {
            destroyBoxPayload(sb->elemKind, sb->elemSlots, sb->data, heap, mod);
        }
    }
};

VirtualMachine::VirtualMachine()
    : rt_(std::make_unique<ConcurrencyRuntime>()) {
    mainCtx_.stack.assign(kStackSlots, 0u);
}

VirtualMachine::~VirtualMachine() {
    for (auto& [path, handle] : dlHandles_) {
        if (handle) {
#ifdef _WIN32
            FreeLibrary(static_cast<HMODULE>(handle));
#else
            dlclose(handle);
#endif
        }
    }
}

bool VirtualMachine::validateModule(const ir::BytecodeModule& module, std::string& outError) {
    return validateBytecodeModule(module, outError);
}

void VirtualMachine::scanGcRoots(const ir::BytecodeModule& module,
                                 const ExecContext& ctx,
                                 const std::function<void(ObjectHeader*)>& markRoot) noexcept {
    for (const uint16_t gSlot : module.globalRefSlots) {
        if (gSlot < globals_.size()) {
            if (ObjectHeader* obj = asObjPtr(globals_[gSlot])) markRoot(obj);
        }
    }
    if (rt_) {
        std::lock_guard<std::mutex> lk(rt_->regMutex);
        for (const auto& [id, sb] : rt_->httpServers) {
            if (!sb) continue;
            std::lock_guard<std::mutex> rlk(sb->routesMutex);
            for (const auto& r : sb->routes) {
                if (r.handlerOrController) markRoot(r.handlerOrController);
            }
        }
    }
    for (const auto& [protoObj, entry] : prototypeHandlers_) {
        if (protoObj) markRoot(protoObj);
        if (entry.handlerObj) markRoot(entry.handlerObj);
    }
    auto scanContext = [&](const ExecContext& ec) {
        if (ec.activeException) markRoot(ec.activeException);
        const size_t fc = std::min(ec.frameCount, ec.frames.size());
        for (size_t fi = 0; fi < fc; ++fi) {
            const auto& f = ec.frames[fi];
            if (!f.fn) continue;
            if (f.base + f.fn->maxRegs > ec.stack.size()) continue;
            const uint64_t* baseRegs = ec.stack.data() + f.base;
            for (const uint8_t slot : f.fn->refRegSlots) {
                if (ObjectHeader* obj = asObjPtr(baseRegs[slot])) {
                    markRoot(obj);
                }
            }
            for (const auto& us : f.fn->unionRegSlots) {
                const uint32_t tag = static_cast<uint32_t>(baseRegs[us.tagReg]);
                if (std::find(us.refTags.begin(), us.refTags.end(), tag) != us.refTags.end()) {
                    if (ObjectHeader* obj = asObjPtr(baseRegs[us.tagReg + 1])) {
                        markRoot(obj);
                    }
                }
            }
        }
    };
    bool scannedCallingCtx = false;
    {
        std::lock_guard<std::mutex> lk(activeCtxMutex_);
        for (const ExecContext* ac : activeCtxs_) {
            if (!ac) continue;
            if (ac == &ctx) scannedCallingCtx = true;
            scanContext(*ac);
        }
    }
    if (!scannedCallingCtx) scanContext(ctx);
}

static bool populateEntryProgramArgs(VmHeap& heap,
                                     const ir::FunctionChunk& entry,
                                     const std::vector<std::string>& args,
                                     uint64_t* regs) {
    if (entry.entryArgSlot < 0) return true;
    ArrayHeader* arr = heap.allocArray(
        static_cast<uint64_t>(args.size()), ir::kStringSlots,
        true, HeapColor::Safe, false, nullptr);
    if (!arr) return false;
    uint64_t* data = heap.arrayData(arr);
    for (size_t i = 0; i < args.size(); ++i) {
        StringFrame::storeToSlots(data + i * ir::kStringSlots, StringFrame::makeFromView(args[i]));
    }
    regs[static_cast<uint8_t>(entry.entryArgSlot)] = fromObjPtr(&arr->header);
    return true;
}

VmResult VirtualMachine::execute(const ir::BytecodeModule& module,
                                 std::string_view entryFunc,
                                 const VmConfig& config) {
    if (config.debugTrace && config.traceOut) {
        return executeImpl<true>(module, entryFunc, config);
    }
    return executeImpl<false>(module, entryFunc, config);
}

template <bool DebugTrace>
VmResult VirtualMachine::executeImpl(const ir::BytecodeModule& module,
                                     std::string_view entryFunc,
                                     const VmConfig& config) {
    using namespace ir;

    VmResult result;
    if (!config.skipValidation) {
        std::string validErr;
        if (!validateBytecodeModule(module, validErr)) {
            result.ok = false;
            result.error = std::move(validErr);
            return result;
        }
    }
    ir::BytecodeModule activeMod = module;
    const auto entryIt = activeMod.funcIndex.find(entryFunc);
    const uint16_t entryIdx = (entryIt != activeMod.funcIndex.end()) ? entryIt->second : 0;
    const FunctionChunk* entry = &activeMod.functions[entryIdx];

    heap_.reset();
    rt_->reset();
    dynReflectTypes_.clear();
    globals_.assign(activeMod.globalSlots, 0u);
    activeOutput_ = &result.output;
    activeConfig_ = &config;
    activeInput_ = config.stdinStream ? config.stdinStream : &std::cin;

    mainCtx_.frameCount = 0;
    mainCtx_.arena.releaseAll(nullptr);
    mainCtx_.activeException = nullptr;
    mainCtx_.throwLine = 0;
    mainCtx_.throwFnName.clear();
    mainCtx_.isWorker = false;
    mainCtx_.ok = true;
    mainCtx_.error.clear();
    mainCtx_.errorHint.clear();
    mainCtx_.returnSlots.clear();
    mainCtx_.stackTrace.clear();
    mainCtx_.opCount = 0;
    mainCtx_.thrownExceptionObj = nullptr;
    if (config.initialGcThreshold > 0) heap_.setInitialGcThreshold(config.initialGcThreshold);
    if (mainCtx_.stack.size() < kStackSlots) mainCtx_.stack.assign(kStackSlots, 0u);

    mainCtx_.bootstrapNext = 0;
    const bool hasInit = activeMod.initFuncIdx.has_value();
    const bool hasBoot = !activeMod.runtimeBootstrap.empty();
    mainCtx_.runningInit = hasInit || hasBoot;
    mainCtx_.entryFn = entry;
    if (hasInit) {
        const uint16_t initIdx = *activeMod.initFuncIdx;
        const FunctionChunk* startFn = &activeMod.functions[initIdx];
        std::fill_n(mainCtx_.stack.begin(), startFn->maxRegs + 4, 0u);
        mainCtx_.frames[mainCtx_.frameCount++] = CallFrame{.fn = startFn, .fnIdx = initIdx, .base = 0, .ip = 0, .arenaBaseDepth = 0};
    } else if (hasBoot) {
        mainCtx_.frameCount = 1;
        setupBootstrapFrame(activeMod, mainCtx_, 0);
        mainCtx_.bootstrapNext = 1;
    } else {
        std::fill_n(mainCtx_.stack.begin(), entry->maxRegs + 4, 0u);
        if (!populateEntryProgramArgs(heap_, *entry, config.programArgs, mainCtx_.stack.data())) {
            result.ok = false;
            result.error = "OutOfMemoryError";
            return result;
        }
        if (config.initRegs) config.initRegs(heap_, activeMod, mainCtx_.stack.data());
        mainCtx_.frames[mainCtx_.frameCount++] = CallFrame{.fn = entry, .fnIdx = entryIdx, .base = 0, .ip = 0, .arenaBaseDepth = 0};
    }

    const bool ok = [&]() {
        struct ActiveCtxGuard {
            VirtualMachine& vm;
            const ExecContext* c;
            ActiveCtxGuard(VirtualMachine& v, const ExecContext* ctx) : vm(v), c(ctx) {
                std::lock_guard<std::mutex> lk(vm.activeCtxMutex_);
                vm.activeCtxs_.push_back(c);
            }
            ~ActiveCtxGuard() {
                std::lock_guard<std::mutex> lk(vm.activeCtxMutex_);
                auto it = std::find(vm.activeCtxs_.begin(), vm.activeCtxs_.end(), c);
                if (it != vm.activeCtxs_.end()) vm.activeCtxs_.erase(it);
            }
        } guard(*this, &mainCtx_);
        return runLoop<DebugTrace>(activeMod, mainCtx_, &config, &result.output);
    }();
    activeOutput_ = nullptr;
    activeConfig_ = nullptr;
    activeInput_ = nullptr;
    rt_->shutdownAll(heap_, activeMod);

    result.ok = ok;
    result.error = std::move(mainCtx_.error);
    result.hint = std::move(mainCtx_.errorHint);
    result.returnSlots = std::move(mainCtx_.returnSlots);
    result.stackTrace = std::move(mainCtx_.stackTrace);
    result.instructionsExecuted = mainCtx_.opCount;
    result.liveOwnedAfterRun = heap_.liveOwnedCount();
    result.liveGcAfterRun = heap_.liveGcCount();
    result.totalOwnedAllocs = heap_.totalOwnedAllocs();
    result.totalGcAllocs = heap_.totalGcAllocs();
    result.totalArenaAllocs = heap_.totalArenaAllocs() + mainCtx_.arena.totalArenaAllocs;
    result.arenaChunksAllocated = heap_.arenaChunksAllocated() + mainCtx_.arena.arenaChunksAllocated;
    result.arenaChunkReuses = heap_.arenaChunkReuses() + mainCtx_.arena.arenaChunkReuses;
    result.slabAllocs = heap_.slabAllocs();
    result.gcCycles = heap_.gcCycles();
    result.gcObjectsCollected = heap_.gcObjectsCollected();
    mainCtx_.arena.releaseAll(&module);
    heap_.releaseAll(&module);
    return result;
}

template <bool DebugTrace>
bool VirtualMachine::runLoop(ir::BytecodeModule& module,
                             ExecContext& ctx,
                             const VmConfig* config,
                             std::vector<std::string>* outOutput) {
    using namespace ir;

    CallFrame* frame = &ctx.frames[ctx.frameCount - 1];
    const uint32_t* code = frame->fn->code.data();
    const uint32_t* ip = code + frame->ip;
    uint64_t* regs = ctx.stack.data() + frame->base;
    uint32_t inst = 0;

    auto syncIp = [&]() noexcept {
        if (ctx.frameCount > 0 && code) {
            frame->ip = static_cast<size_t>(ip - code);
        }
    };

    auto rootScanner = [&](const std::function<void(ObjectHeader*)>& markRoot) {
        scanGcRoots(module, ctx, markRoot);
    };

    auto fail = [&](std::string msg) -> bool {
        syncIp();
        ctx.stackTrace.clear();
        for (size_t fi = ctx.frameCount; fi > 0; --fi) {
            const CallFrame& f = ctx.frames[fi - 1];
            const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
            const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
            ctx.stackTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
        }
        std::string fnName = "<unknown>";
        uint32_t line = 0;
        if (ctx.frameCount > 0) {
            const CallFrame& top = ctx.frames[ctx.frameCount - 1];
            fnName = top.fn->name;
            const size_t lineIdx = (top.ip > 0) ? (top.ip - 1) : 0;
            line = (lineIdx < top.fn->lines.size()) ? top.fn->lines[lineIdx] : 0;
        }
        ctx.ok = false;
        ctx.error = "Runtime error in " + fnName + " (line " + std::to_string(line) + "): " + std::move(msg);
        ctx.arena.releaseAll(&module);
        return false;
    };

    auto failUnhandled = [&](std::string msg,
                             std::vector<std::string> savedTrace,
                             std::string throwFnName,
                             uint32_t throwLine,
                             ObjectHeader* unhandledEx) -> bool {
        ctx.stackTrace = std::move(savedTrace);
        ctx.ok = false;
        ctx.error = "Runtime error in " + throwFnName + " (line " + std::to_string(throwLine) + "): " + std::move(msg);
        ctx.errorHint.clear();
        if (unhandledEx && unhandledEx->classIdx < module.classes.size()) {
            const auto& meta = module.classes[unhandledEx->classIdx];
            if (meta.stringFieldOffsets.size() >= 2) {
                const StringFrame hSf = StringFrame::loadFromSlots(heap_.objectSlots(unhandledEx) + meta.stringFieldOffsets[1]);
                if (!hSf.view().empty()) {
                    ctx.errorHint.assign(hSf.view());
                }
            }
        }
        ctx.thrownExceptionObj = unhandledEx;
        ctx.arena.releaseAll(&module);
        return false;
    };

    auto dispatchException = [&](ObjectHeader* exObj) -> bool {
        ctx.activeException = exObj;
        while (ctx.frameCount > 0) {
            CallFrame& cur = ctx.frames[ctx.frameCount - 1];
            const uint32_t throwIp = (cur.ip > 0) ? static_cast<uint32_t>(cur.ip - 1) : 0u;
            for (const auto& h : cur.fn->exceptionHandlers) {
                if (throwIp >= h.tryStart && throwIp < h.tryEnd) {
                    heap_.exitArenasDownTo(cur.arenaBaseDepth + h.arenaDepth, module, &ctx.arena);
                    frame = &ctx.frames[ctx.frameCount - 1];
                    code = frame->fn->code.data();
                    regs = ctx.stack.data() + frame->base;
                    if (!h.isUnwind) {
                        regs[h.errReg] = fromObjPtr(ctx.activeException);
                        ctx.activeException = nullptr;
                        ctx.throwLine = 0;
                        ctx.throwFnName.clear();
                        ctx.stackTrace.clear();
                    }
                    frame->ip = h.handlerIp;
                    ip = code + h.handlerIp;
                    return true;
                }
            }
            heap_.exitArenasDownTo(cur.arenaBaseDepth, module, &ctx.arena);
            --ctx.frameCount;
        }
        return false;
    };

    auto throwBuiltinTrap = [&](const char* exName, const std::string& msg) -> bool {
        syncIp();
        bool hasCatch = false;
        for (size_t fi = ctx.frameCount; fi > 0 && !hasCatch; --fi) {
            const CallFrame& f = ctx.frames[fi - 1];
            const uint32_t tip = (f.ip > 0) ? static_cast<uint32_t>(f.ip - 1) : 0u;
            for (const auto& h : f.fn->exceptionHandlers) {
                if (!h.isUnwind && tip >= h.tryStart && tip < h.tryEnd) {
                    hasCatch = true;
                    break;
                }
            }
        }
        if (!hasCatch) return false;
        uint16_t exClsIdx = 0xFFFFu;
        for (uint16_t ci = 0; ci < module.classes.size(); ++ci) {
            if (module.classes[ci].name == exName) { exClsIdx = ci; break; }
            if (exClsIdx == 0xFFFFu && (module.classes[ci].name == "RuntimeException" || module.classes[ci].name == "Exception")) {
                exClsIdx = ci;
            }
        }
        if (exClsIdx == 0xFFFFu || exClsIdx >= module.classes.size()) return false;
        ObjectHeader* exObj = heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Safe, &module);
        if (!exObj) return false;
        if (!module.classes[exClsIdx].stringFieldOffsets.empty()) {
            const uint16_t msgOff = module.classes[exClsIdx].stringFieldOffsets[0];
            StringFrame::storeToSlots(heap_.objectSlots(exObj) + msgOff, StringFrame::makeFromView(msg));
        }
        return dispatchException(exObj);
    };

    bool pendingInlineOutput = false;
    auto appendOutput = [&](std::string_view sv, bool newline = true) {
        auto pushOut = [&]() {
            if (!outOutput) return;
            if (pendingInlineOutput && !outOutput->empty()) {
                outOutput->back().append(sv);
            } else {
                outOutput->emplace_back(sv);
            }
            pendingInlineOutput = !newline;
        };
        auto emitLive = [&]() {
            if (config && config->stdoutStream) {
                if (newline) (*config->stdoutStream) << sv << '\n';
                else (*config->stdoutStream) << sv;
                config->stdoutStream->flush();
            }
        };
        if (heap_.isMultithreaded()) {
            std::lock_guard<std::mutex> lk(outputMutex_);
            pushOut();
            emitLive();
        } else {
            pushOut();
            emitLive();
        }
    };

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"

    static const void* const kDispatch[static_cast<size_t>(OpCode::Count)] = {
        &&OP_NOP,
        &&OP_LOAD_I16, &&OP_LOAD_K_I64, &&OP_LOAD_K_F64, &&OP_LOAD_K_STR,
        &&OP_LOAD_BOOL, &&OP_LOAD_NULL, &&OP_MOV, &&OP_MOV_N,
        &&OP_STR_CLONE, &&OP_STR_FREE, &&OP_STR_CONCAT, &&OP_STR_LEN, &&OP_STR_EQ,
        &&OP_TO_STR_I64, &&OP_TO_STR_F64, &&OP_TO_STR_BOOL,
        &&OP_NEW_OBJ_SAFE, &&OP_NEW_OBJ_OWNED, &&OP_FREE_OBJ,
        &&OP_GET_FIELD, &&OP_SET_FIELD, &&OP_GET_FIELD_STR, &&OP_SET_FIELD_STR,
        &&OP_NEW_ARR, &&OP_ARR_LEN, &&OP_ARR_GET, &&OP_ARR_SET,
        &&OP_ADD_I64, &&OP_SUB_I64, &&OP_MUL_I64, &&OP_DIV_I64, &&OP_MOD_I64, &&OP_POW_I64, &&OP_NEG_I64,
        &&OP_ADD_F64, &&OP_SUB_F64, &&OP_MUL_F64, &&OP_DIV_F64, &&OP_MOD_F64, &&OP_POW_F64, &&OP_NEG_F64,
        &&OP_BAND_I64, &&OP_BOR_I64, &&OP_SHL_I64, &&OP_SHR_I64,
        &&OP_I64_TO_F64, &&OP_F64_TO_I64,
        &&OP_CMP_EQ_I64, &&OP_CMP_NE_I64, &&OP_CMP_LT_I64, &&OP_CMP_LE_I64, &&OP_CMP_GT_I64, &&OP_CMP_GE_I64,
        &&OP_CMP_EQ_F64, &&OP_CMP_NE_F64, &&OP_CMP_LT_F64, &&OP_CMP_LE_F64, &&OP_CMP_GT_F64, &&OP_CMP_GE_F64,
        &&OP_NOT_BOOL,
        &&OP_JMP, &&OP_JMP_IF_FALSE, &&OP_JMP_IF_TRUE,
        &&OP_CALL, &&OP_RET,
        &&OP_PRINT_I64, &&OP_PRINT_F64, &&OP_PRINT_BOOL, &&OP_PRINT_STR,
        &&OP_TRAP_REQUIRE, &&OP_TRAP_ENSURE,
        &&OP_LOAD_GLOBAL, &&OP_SET_GLOBAL, &&OP_HOST_CALL, &&OP_IS_INSTANCE, &&OP_IS_INSTANCE_WIDE, &&OP_CALL_VIRTUAL, &&OP_CLONE_OBJ,
        &&OP_ARENA_ENTER, &&OP_ARENA_EXIT, &&OP_NEW_OBJ_ARENA, &&OP_PROMOTE_ARENA_OBJ, &&OP_GC_COLLECT,
        &&OP_THROW, &&OP_RETHROW, &&OP_TRAP_EXCEPTIONAL,
        &&OP_GET_BITS, &&OP_SET_BITS,
        &&OP_PHASE_GET, &&OP_PHASE_SET, &&OP_PHASE_CAS,
        &&OP_CALL_DYN, &&OP_CALL_EXTERN,
        &&OP_ADD_I64_IMM, &&OP_SUB_I64_IMM, &&OP_CMP_LT_I64_IMM, &&OP_CMP_LE_I64_IMM
    };

#define DISPATCH() do { \
        inst = *ip++; \
        if constexpr (DebugTrace) { \
            ++ctx.opCount; \
            if (config && config->traceOut) { \
                const size_t curIp = static_cast<size_t>((ip - 1) - code); \
                (*config->traceOut) << "  [VM] " << frame->fn->name << "@" << std::setw(4) << std::setfill('0') << curIp \
                                    << std::setfill(' ') << "  " << std::left << std::setw(14) << opName(decodeOp(inst)) \
                                    << std::right << " A=" << static_cast<int>(decodeA(inst)) \
                                    << " B=" << static_cast<int>(decodeB(inst)) \
                                    << " C=" << static_cast<int>(decodeC(inst)) << "\n"; \
            } \
        } \
        goto *kDispatch[static_cast<size_t>(decodeOp(inst))]; \
    } while (0)
#define CASE_OP(name) OP_##name:

    DISPATCH();
#else
#define DISPATCH() continue
#define CASE_OP(name) case OpCode::name:
    while (true) {
        inst = *ip++;
        ++ctx.opCount;
        switch (decodeOp(inst)) {
#endif

    CASE_OP(NOP)
        DISPATCH();

    CASE_OP(LOAD_I16)
        regs[decodeA(inst)] = fromI64(static_cast<int64_t>(decodeSBx(inst)));
        DISPATCH();

    CASE_OP(LOAD_K_I64)
        regs[decodeA(inst)] = fromI64(module.constants.ints[decodeBx(inst)]);
        DISPATCH();

    CASE_OP(LOAD_K_F64)
        regs[decodeA(inst)] = fromF64(module.constants.floats[decodeBx(inst)]);
        DISPATCH();

    CASE_OP(LOAD_K_STR) {
        const std::string& s = module.constants.strings[decodeBx(inst)];
        StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::makeStatic(s.data(), s.size()));
        DISPATCH();
    }

    CASE_OP(LOAD_BOOL)
        regs[decodeA(inst)] = decodeB(inst);
        DISPATCH();

    CASE_OP(LOAD_NULL)
        regs[decodeA(inst)] = 0;
        DISPATCH();

    CASE_OP(MOV)
        regs[decodeA(inst)] = regs[decodeB(inst)];
        DISPATCH();

    CASE_OP(MOV_N)
        std::memmove(regs + decodeA(inst), regs + decodeB(inst),
                     static_cast<size_t>(decodeC(inst)) * sizeof(uint64_t));
        DISPATCH();

    CASE_OP(STR_CLONE) {
        const StringFrame src = StringFrame::loadFromSlots(regs + decodeB(inst));
        StringFrame::storeToSlots(regs + decodeA(inst), src.clone());
        DISPATCH();
    }

    CASE_OP(STR_FREE) {
        StringFrame s = StringFrame::loadFromSlots(regs + decodeA(inst));
        s.destroy();
        StringFrame::storeToSlots(regs + decodeA(inst), s);
        DISPATCH();
    }

    CASE_OP(STR_CONCAT) {
        const StringFrame lhs = StringFrame::loadFromSlots(regs + decodeB(inst));
        const StringFrame rhs = StringFrame::loadFromSlots(regs + decodeC(inst));
        StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::concat(lhs, rhs));
        DISPATCH();
    }

    CASE_OP(STR_LEN) {
        const StringFrame s = StringFrame::loadFromSlots(regs + decodeB(inst));
        regs[decodeA(inst)] = fromI64(static_cast<int64_t>(s.view().size()));
        DISPATCH();
    }

    CASE_OP(STR_EQ) {
        const StringFrame lhs = StringFrame::loadFromSlots(regs + decodeB(inst));
        const StringFrame rhs = StringFrame::loadFromSlots(regs + decodeC(inst));
        regs[decodeA(inst)] = (lhs.view() == rhs.view()) ? 1u : 0u;
        DISPATCH();
    }

    CASE_OP(TO_STR_I64) {
        char buf[32];
        const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), asI64(regs[decodeB(inst)]));
        const std::string_view sv = (ec == std::errc{}) ? std::string_view(buf, static_cast<size_t>(ptr - buf)) : "0";
        StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::makeFromView(sv));
    }DISPATCH();

    CASE_OP(TO_STR_F64) {
        char buf[48];
        const std::string_view sv = formatDoubleBuf(asF64(regs[decodeB(inst)]), buf, sizeof(buf));
        StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::makeFromView(sv));
    }DISPATCH();

    CASE_OP(TO_STR_BOOL) {
        const std::string_view s = (regs[decodeB(inst)] != 0) ? "true" : "false";
        StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::makeStatic(s.data(), s.size()));
        DISPATCH();
    }

    CASE_OP(NEW_OBJ_SAFE) {
        const uint16_t clsIdx = decodeBx(inst);
        if (clsIdx >= module.classes.size()) return fail("InvalidClassIndexError");
        if (heap_.needsGcStep()) [[unlikely]] {
            heap_.gcStep(module, rootScanner);
        }
        ObjectHeader* obj = heap_.allocObject(clsIdx, module.classes[clsIdx].totalSlots, HeapColor::Safe, &module);
        if (!obj) return fail("OutOfMemoryError");
        regs[decodeA(inst)] = fromObjPtr(obj);
        DISPATCH();
    }

    CASE_OP(NEW_OBJ_OWNED) {
        const uint16_t clsIdx = decodeBx(inst);
        if (clsIdx >= module.classes.size()) return fail("InvalidClassIndexError");
        ObjectHeader* obj = heap_.allocObject(clsIdx, module.classes[clsIdx].totalSlots, HeapColor::Owned, &module);
        if (!obj) return fail("OutOfMemoryError");
        regs[decodeA(inst)] = fromObjPtr(obj);
        DISPATCH();
    }

    CASE_OP(NEW_OBJ_ARENA) {
        const uint16_t clsIdx = decodeBx(inst);
        if (clsIdx >= module.classes.size()) return fail("InvalidClassIndexError");
        ObjectHeader* obj = heap_.allocObject(clsIdx, module.classes[clsIdx].totalSlots, HeapColor::Arena, &module, &ctx.arena);
        if (!obj) return fail("OutOfMemoryError");
        regs[decodeA(inst)] = fromObjPtr(obj);
        DISPATCH();
    }

    CASE_OP(FREE_OBJ) {
        const uint8_t r = decodeA(inst);
        ObjectHeader* obj = asObjPtr(regs[r]);
        if (obj) {
            (void)heap_.freeOwned(obj, module);
            regs[r] = 0;
        }
        DISPATCH();
    }

    CASE_OP(GET_FIELD) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        if (!obj) return fail("NullPointerException on field read");
        const uint8_t off = decodeC(inst);
        if (obj->classIdx >= module.classes.size() || off >= module.classes[obj->classIdx].totalSlots) {
            return fail("Field offset out of bounds");
        }
        regs[decodeA(inst)] = heap_.objectSlots(obj)[off];
        DISPATCH();
    }

    CASE_OP(SET_FIELD) {
        ObjectHeader* obj = asObjPtr(regs[decodeA(inst)]);
        if (!obj) return fail("NullPointerException on field write");
        const uint8_t off = decodeC(inst);
        if (obj->classIdx >= module.classes.size() || off >= module.classes[obj->classIdx].totalSlots) {
            return fail("Field offset out of bounds");
        }
        uint64_t* slot = &heap_.objectSlots(obj)[off];
        const uint64_t newVal = regs[decodeB(inst)];
        if (heap_.isMarking()) [[unlikely]] {
            if (obj->color == static_cast<uint8_t>(HeapColor::Safe)) {
                const auto& meta = module.classes[obj->classIdx];
                const bool isRef = (off < 64u)
                    ? ((meta.refFieldMask & (uint64_t(1) << off)) != 0)
                    : (std::find(meta.refFieldOffsets.begin(), meta.refFieldOffsets.end(), off) != meta.refFieldOffsets.end());
                if (isRef) heap_.writeBarrier(obj, asObjPtr(newVal), asObjPtr(*slot));
            }
        }
        *slot = newVal;
        DISPATCH();
    }

    CASE_OP(GET_FIELD_STR) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        if (!obj) return fail("NullPointerException on string field read");
        const uint8_t off = decodeC(inst);
        if (obj->classIdx >= module.classes.size() ||
            static_cast<uint32_t>(off) + ir::kStringSlots > module.classes[obj->classIdx].totalSlots) {
            return fail("String field offset out of bounds");
        }
        const StringFrame src = StringFrame::loadFromSlots(heap_.objectSlots(obj) + off);
        StringFrame::storeToSlots(regs + decodeA(inst), src.clone());
        DISPATCH();
    }

    CASE_OP(SET_FIELD_STR) {
        ObjectHeader* obj = asObjPtr(regs[decodeA(inst)]);
        if (!obj) return fail("NullPointerException on string field write");
        const uint8_t off = decodeC(inst);
        if (obj->classIdx >= module.classes.size() ||
            static_cast<uint32_t>(off) + ir::kStringSlots > module.classes[obj->classIdx].totalSlots) {
            return fail("String field offset out of bounds");
        }
        uint64_t* dstSlots = heap_.objectSlots(obj) + off;
        const StringFrame newVal = StringFrame::loadFromSlots(regs + decodeB(inst));
        const StringFrame cloned = newVal.clone();
        StringFrame oldVal = StringFrame::loadFromSlots(dstSlots);
        oldVal.destroy();
        StringFrame::storeToSlots(dstSlots, cloned);
        DISPATCH();
    }

    CASE_OP(NEW_ARR) {
        const int64_t len = asI64(regs[decodeB(inst)]);
        if (len < 0) return fail("NegativeArraySizeException");
        const uint8_t c = decodeC(inst);
        const uint64_t elemSlots = static_cast<uint64_t>(c & kArrSlotsMask);
        const bool isStr = (c & kArrFlagString) != 0;
        const bool isRef = (c & kArrFlagRef) != 0;
        const HeapColor color = ((c & kArrFlagArena) != 0) ? HeapColor::Arena
                              : (((c & kArrFlagOwned) != 0) ? HeapColor::Owned : HeapColor::Safe);
        if (color == HeapColor::Safe) heap_.gcStep(module, rootScanner);

        ArrayHeader* arr = heap_.allocArray(static_cast<uint64_t>(len), elemSlots, isStr, color, isRef, &ctx.arena);
        if (!arr) return fail("OutOfMemoryError");
        regs[decodeA(inst)] = fromObjPtr(&arr->header);
        DISPATCH();
    }

    CASE_OP(ARR_LEN) {
        auto* arr = reinterpret_cast<ArrayHeader*>(asObjPtr(regs[decodeB(inst)]));
        if (!arr) return fail("NullPointerException on array .len");
        regs[decodeA(inst)] = fromI64(static_cast<int64_t>(arr->length));
        DISPATCH();
    }

    CASE_OP(ARR_GET) {
        auto* arr = reinterpret_cast<ArrayHeader*>(asObjPtr(regs[decodeB(inst)]));
        if (!arr) return fail("NullPointerException on array read");
        const int64_t idx = asI64(regs[decodeC(inst)]);
        if (idx < 0 || static_cast<uint64_t>(idx) >= arr->length) {
            {
                const std::string msg = "IndexOutOfBoundsException: index " + std::to_string(idx) +
                                        " out of bounds for length " + std::to_string(arr->length);
                if (!throwBuiltinTrap("IndexOutOfBoundsException", msg)) return fail(msg);
            }
            DISPATCH();
        }
        uint64_t* elemPtr = heap_.arrayData(arr) + static_cast<uint64_t>(idx) * arr->elemSlots;
        if ((arr->header.flags & kHdrFlagStringElem) != 0) {
            const StringFrame src = StringFrame::loadFromSlots(elemPtr);
            StringFrame::storeToSlots(regs + decodeA(inst), src.clone());
        } else if (arr->elemSlots == 1) {
            regs[decodeA(inst)] = *elemPtr;
        } else {
            std::memcpy(regs + decodeA(inst), elemPtr, static_cast<size_t>(arr->elemSlots) * sizeof(uint64_t));
        }
        DISPATCH();
    }

    CASE_OP(ARR_SET) {
        auto* arr = reinterpret_cast<ArrayHeader*>(asObjPtr(regs[decodeA(inst)]));
        if (!arr) return fail("NullPointerException on array write");
        const int64_t idx = asI64(regs[decodeB(inst)]);
        if (idx < 0 || static_cast<uint64_t>(idx) >= arr->length) {
            {
                const std::string msg = "IndexOutOfBoundsException: index " + std::to_string(idx) +
                                        " out of bounds for length " + std::to_string(arr->length);
                if (!throwBuiltinTrap("IndexOutOfBoundsException", msg)) return fail(msg);
            }
            DISPATCH();
        }
        uint64_t* elemPtr = heap_.arrayData(arr) + static_cast<uint64_t>(idx) * arr->elemSlots;
        if ((arr->header.flags & kHdrFlagStringElem) != 0) {
            const StringFrame newVal = StringFrame::loadFromSlots(regs + decodeC(inst));
            const StringFrame cloned = newVal.clone();
            StringFrame oldVal = StringFrame::loadFromSlots(elemPtr);
            oldVal.destroy();
            StringFrame::storeToSlots(elemPtr, cloned);
        } else if (arr->elemSlots == 1) {
            if ((arr->header.flags & kHdrFlagRefElem) != 0 &&
                arr->header.color == static_cast<uint8_t>(HeapColor::Safe)) {
                heap_.writeBarrier(&arr->header, asObjPtr(regs[decodeC(inst)]), asObjPtr(*elemPtr));
            }
            *elemPtr = regs[decodeC(inst)];
        } else {
            std::memcpy(elemPtr, regs + decodeC(inst), static_cast<size_t>(arr->elemSlots) * sizeof(uint64_t));
        }
        DISPATCH();
    }

    CASE_OP(ADD_I64)
        regs[decodeA(inst)] = regs[decodeB(inst)] + regs[decodeC(inst)];
        DISPATCH();

    CASE_OP(SUB_I64)
        regs[decodeA(inst)] = regs[decodeB(inst)] - regs[decodeC(inst)];
        DISPATCH();

    CASE_OP(MUL_I64)
        regs[decodeA(inst)] = regs[decodeB(inst)] * regs[decodeC(inst)];
        DISPATCH();

    CASE_OP(DIV_I64) {
        const int64_t lhs = asI64(regs[decodeB(inst)]);
        const int64_t rhs = asI64(regs[decodeC(inst)]);
        if (rhs == 0) return fail("Integer division by zero");
        if (lhs == std::numeric_limits<int64_t>::min() && rhs == -1) {
            return fail("Integer overflow in division");
        }
        regs[decodeA(inst)] = fromI64(lhs / rhs);
        DISPATCH();
    }

    CASE_OP(MOD_I64) {
        const int64_t lhs = asI64(regs[decodeB(inst)]);
        const int64_t rhs = asI64(regs[decodeC(inst)]);
        if (rhs == 0) return fail("Integer modulo by zero");
        if (lhs == std::numeric_limits<int64_t>::min() && rhs == -1) {
            return fail("Integer overflow in modulo");
        }
        regs[decodeA(inst)] = fromI64(lhs % rhs);
        DISPATCH();
    }

    CASE_OP(POW_I64) {
        const int64_t exp = asI64(regs[decodeC(inst)]);
        if (exp < 0) return fail("Negative exponent in integer power");
        regs[decodeA(inst)] = fromI64(ipow(asI64(regs[decodeB(inst)]), exp));
        DISPATCH();
    }

    CASE_OP(NEG_I64)
        regs[decodeA(inst)] = static_cast<uint64_t>(0) - regs[decodeB(inst)];
        DISPATCH();

    CASE_OP(ADD_F64)
        regs[decodeA(inst)] = fromF64(asF64(regs[decodeB(inst)]) + asF64(regs[decodeC(inst)]));
        DISPATCH();

    CASE_OP(SUB_F64)
        regs[decodeA(inst)] = fromF64(asF64(regs[decodeB(inst)]) - asF64(regs[decodeC(inst)]));
        DISPATCH();

    CASE_OP(MUL_F64)
        regs[decodeA(inst)] = fromF64(asF64(regs[decodeB(inst)]) * asF64(regs[decodeC(inst)]));
        DISPATCH();

    CASE_OP(DIV_F64)
        regs[decodeA(inst)] = fromF64(asF64(regs[decodeB(inst)]) / asF64(regs[decodeC(inst)]));
        DISPATCH();

    CASE_OP(MOD_F64)
        regs[decodeA(inst)] = fromF64(std::fmod(asF64(regs[decodeB(inst)]), asF64(regs[decodeC(inst)])));
        DISPATCH();

    CASE_OP(POW_F64)
        regs[decodeA(inst)] = fromF64(std::pow(asF64(regs[decodeB(inst)]), asF64(regs[decodeC(inst)])));
        DISPATCH();

    CASE_OP(NEG_F64)
        regs[decodeA(inst)] = fromF64(-asF64(regs[decodeB(inst)]));
        DISPATCH();

    CASE_OP(BAND_I64)
        regs[decodeA(inst)] = regs[decodeB(inst)] & regs[decodeC(inst)];
        DISPATCH();

    CASE_OP(BOR_I64)
        regs[decodeA(inst)] = regs[decodeB(inst)] | regs[decodeC(inst)];
        DISPATCH();

    CASE_OP(SHL_I64) {
        const uint64_t sh = regs[decodeC(inst)] & 63u;
        regs[decodeA(inst)] = regs[decodeB(inst)] << sh;
        DISPATCH();
    }

    CASE_OP(SHR_I64) {
        const uint64_t sh = regs[decodeC(inst)] & 63u;
        regs[decodeA(inst)] = fromI64(asI64(regs[decodeB(inst)]) >> sh);
        DISPATCH();
    }

    CASE_OP(I64_TO_F64)
        regs[decodeA(inst)] = fromF64(static_cast<double>(asI64(regs[decodeB(inst)])));
        DISPATCH();

    CASE_OP(F64_TO_I64)
        regs[decodeA(inst)] = fromI64(static_cast<int64_t>(asF64(regs[decodeB(inst)])));
        DISPATCH();

    CASE_OP(CMP_EQ_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) == asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_NE_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) != asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_LT_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) < asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_LE_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) <= asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_GT_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) > asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_GE_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) >= asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_EQ_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) == asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_NE_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) != asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_LT_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) < asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_LE_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) <= asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_GT_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) > asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_GE_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) >= asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(NOT_BOOL)
        regs[decodeA(inst)] = (regs[decodeB(inst)] == 0) ? 1u : 0u;
        DISPATCH();

    CASE_OP(JMP) {
        const int16_t off = decodeSBx(inst);
        if constexpr (!DebugTrace) {
            if (off < 0) ctx.opCount += static_cast<uint64_t>(1 - off);
        }
        ip += off;
        DISPATCH();
    }

    CASE_OP(JMP_IF_FALSE)
        if (regs[decodeA(inst)] == 0) {
            const int16_t off = decodeSBx(inst);
            if constexpr (!DebugTrace) {
                if (off < 0) ctx.opCount += static_cast<uint64_t>(1 - off);
            }
            ip += off;
        }
        DISPATCH();

    CASE_OP(JMP_IF_TRUE)
        if (regs[decodeA(inst)] != 0) {
            const int16_t off = decodeSBx(inst);
            if constexpr (!DebugTrace) {
                if (off < 0) ctx.opCount += static_cast<uint64_t>(1 - off);
            }
            ip += off;
        }
        DISPATCH();

    CASE_OP(ADD_I64_IMM)
        regs[decodeA(inst)] = fromI64(asI64(regs[decodeB(inst)]) + static_cast<int8_t>(decodeC(inst)));
        DISPATCH();

    CASE_OP(SUB_I64_IMM)
        regs[decodeA(inst)] = fromI64(asI64(regs[decodeB(inst)]) - static_cast<int8_t>(decodeC(inst)));
        DISPATCH();

    CASE_OP(CMP_LT_I64_IMM)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) < static_cast<int8_t>(decodeC(inst))) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_LE_I64_IMM)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) <= static_cast<int8_t>(decodeC(inst))) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CALL) {
        if constexpr (!DebugTrace) ++ctx.opCount;
        if (ctx.frameCount >= kMaxCallDepth) return fail("StackOverflowError");
        const FunctionChunk* callee = &module.functions[decodeBx(inst)];
        const uint32_t newBase = frame->base + decodeA(inst);
        if (newBase + callee->maxRegs >= ctx.stack.size()) return fail("RegisterStackOverflowError");
        if (callee->maxRegs > callee->paramSlots &&
            (!callee->refRegSlots.empty() || !callee->unionRegSlots.empty())) {
            std::memset(ctx.stack.data() + newBase + callee->paramSlots, 0,
                        static_cast<size_t>(callee->maxRegs - callee->paramSlots) * sizeof(uint64_t));
        }
        frame->ip = static_cast<size_t>(ip - code);
        ctx.frames[ctx.frameCount++] = CallFrame{.fn = callee, .fnIdx = decodeBx(inst), .base = newBase, .ip = 0, .arenaBaseDepth = heap_.arenaDepth(&ctx.arena)};
        frame = &ctx.frames[ctx.frameCount - 1];
        code = frame->fn->code.data();
        ip = code;
        regs = ctx.stack.data() + frame->base;
        DISPATCH();
    }

    CASE_OP(RET) {
        const uint8_t retBase = decodeA(inst);
        const uint8_t retSlots = decodeB(inst);

        if (ctx.frameCount == 1) {
            if (!ctx.isWorker && ctx.runningInit) {
                if (ctx.bootstrapNext < module.runtimeBootstrap.size()) {
                    setupBootstrapFrame(module, ctx, ctx.bootstrapNext++);
                    frame = &ctx.frames[0];
                    code = frame->fn->code.data();
                    ip = code;
                    regs = ctx.stack.data();
                    DISPATCH();
                }
                ctx.runningInit = false;
                std::fill_n(ctx.stack.begin(), ctx.entryFn->maxRegs + 4, 0u);
                {
                    const std::vector<std::string> emptyArgs;
                    if (!populateEntryProgramArgs(heap_, *ctx.entryFn, config ? config->programArgs : emptyArgs, ctx.stack.data())) {
                        return fail("OutOfMemoryError");
                    }
                }
                if (config && config->initRegs) config->initRegs(heap_, module, ctx.stack.data());
                ctx.frames[0] = CallFrame{.fn = ctx.entryFn, .base = 0, .ip = 0, .arenaBaseDepth = 0};
                frame = &ctx.frames[0];
                code = frame->fn->code.data();
                ip = code;
                regs = ctx.stack.data();
                DISPATCH();
            }
            ctx.returnSlots.assign(regs + retBase, regs + retBase + retSlots);
            ctx.ok = true;
            return true;
        }

        if (retSlots > 0 && retBase != 0) {
            std::memmove(regs, regs + retBase, static_cast<size_t>(retSlots) * sizeof(uint64_t));
        }
        --ctx.frameCount;
        frame = &ctx.frames[ctx.frameCount - 1];
        code = frame->fn->code.data();
        ip = code + frame->ip;
        regs = ctx.stack.data() + frame->base;
        DISPATCH();
    }

    CASE_OP(PRINT_I64) {
        char buf[32];
        const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), asI64(regs[decodeA(inst)]));
        appendOutput(ec == std::errc{} ? std::string_view(buf, static_cast<size_t>(ptr - buf)) : "0",
                     decodeB(inst) == 0);
        DISPATCH();
    }

    CASE_OP(PRINT_F64) {
        char buf[48];
        appendOutput(formatDoubleBuf(asF64(regs[decodeA(inst)]), buf, sizeof(buf)),
                     decodeB(inst) == 0);
        DISPATCH();
    }

    CASE_OP(PRINT_BOOL)
        appendOutput((regs[decodeA(inst)] != 0) ? "true" : "false", decodeB(inst) == 0);
        DISPATCH();

    CASE_OP(PRINT_STR) {
        const StringFrame s = StringFrame::loadFromSlots(regs + decodeA(inst));
        appendOutput(s.view(), decodeB(inst) == 0);
        DISPATCH();
    }

    CASE_OP(TRAP_REQUIRE)
        if (regs[decodeA(inst)] == 0) {
            if (throwBuiltinTrap("RequireMaskThrownException", "RequireMaskThrownException")) { DISPATCH(); }
            return fail("RequireMaskThrownException");
        }
        DISPATCH();

    CASE_OP(TRAP_ENSURE)
        if (regs[decodeA(inst)] == 0) {
            if (throwBuiltinTrap("EnsureMaskThrownException", "EnsureMaskThrownException")) { DISPATCH(); }
            return fail("EnsureMaskThrownException");
        }
        DISPATCH();

    CASE_OP(LOAD_GLOBAL)
        if (heap_.isMultithreaded()) {
            regs[decodeA(inst)] = std::atomic_ref<uint64_t>(globals_[decodeBx(inst)]).load(std::memory_order_acquire);
        } else {
            regs[decodeA(inst)] = globals_[decodeBx(inst)];
        }
        DISPATCH();

    CASE_OP(SET_GLOBAL)
        if (heap_.isMultithreaded()) {
            std::atomic_ref<uint64_t>(globals_[decodeBx(inst)]).store(regs[decodeA(inst)], std::memory_order_release);
        } else {
            globals_[decodeBx(inst)] = regs[decodeA(inst)];
        }
        DISPATCH();

    CASE_OP(HOST_CALL) {
        const uint16_t hostId = decodeBx(inst);
        if (hostId == static_cast<uint16_t>(ir::HostFuncId::StringCapitalize)) {
            StringFrame oldSf = StringFrame::loadFromSlots(regs + decodeA(inst));
            std::string cap(oldSf.view());
            if (!cap.empty()) {
                cap[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(cap[0])));
            }
            oldSf.destroy();
            StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::makeFromView(cap));
        } else if (hostHandler_) {
            std::string hostErr;
            if (!hostHandler_(hostId, regs + decodeA(inst), heap_, hostErr)) {
                return fail(hostErr.empty() ? "Host call failed" : std::move(hostErr));
            }
        } else {
            std::string hostErr;
            ObjectHeader* hostEx = nullptr;
            const size_t savedIpOff = static_cast<size_t>(ip - code);
            const size_t prevFnCount = module.functions.size();
            const bool hostOk = handleRuntimeHostCall(module, ctx, hostId, regs + decodeA(inst), hostErr, &hostEx);
            if (module.functions.size() != prevFnCount) {
                for (size_t fi = 0; fi < ctx.frameCount; ++fi) {
                    ctx.frames[fi].fn = &module.functions[ctx.frames[fi].fnIdx];
                }
                frame = &ctx.frames[ctx.frameCount - 1];
                code = frame->fn->code.data();
                ip = code + savedIpOff;
                regs = ctx.stack.data() + frame->base;
            }
            if (!hostOk) {
                if (hostEx) {
                    syncIp();
                    std::vector<std::string> savedTrace;
                    savedTrace.reserve(ctx.frameCount);
                    for (size_t fi = ctx.frameCount; fi > 0; --fi) {
                        const CallFrame& f = ctx.frames[fi - 1];
                        const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
                        const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
                        savedTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
                    }
                    const std::string throwFnName = frame->fn->name;
                    const size_t throwLIdx = (frame->ip > 0) ? (frame->ip - 1) : 0;
                    const uint32_t throwLine = (throwLIdx < frame->fn->lines.size()) ? frame->fn->lines[throwLIdx] : 0;
                    if (ctx.throwLine == 0) {
                        ctx.throwLine = throwLine;
                        ctx.throwFnName = throwFnName;
                        ctx.stackTrace = savedTrace;
                    }
                    if (!dispatchException(hostEx)) {
                        std::string exName = "UnhandledException";
                        if (hostEx->classIdx < module.classes.size()) {
                            exName = module.classes[hostEx->classIdx].name;
                        }
                        return failUnhandled("Unhandled exception: " + exName, std::move(savedTrace), throwFnName, throwLine, hostEx);
                    }
                } else {
                    return fail(hostErr.empty() ? "Runtime host call failed" : std::move(hostErr));
                }
            }
        }
    }
    DISPATCH();

    CASE_OP(IS_INSTANCE) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        const uint16_t targetCls = decodeC(inst);
        bool match = false;
        if (heap_.isLiveObjectPtr(obj, &ctx.arena) && obj->kind == static_cast<uint8_t>(HeapKind::Object) && obj->classIdx < module.classes.size()) {
            if (obj->classIdx == targetCls) {
                match = true;
            } else {
                const auto& bases = module.classes[obj->classIdx].baseClassIndices;
                match = std::find(bases.begin(), bases.end(), targetCls) != bases.end();
            }
        }
        regs[decodeA(inst)] = match ? 1u : 0u;
    }
    DISPATCH();

    CASE_OP(IS_INSTANCE_WIDE) {
        ObjectHeader* obj = asObjPtr(regs[decodeA(inst)]);
        const uint16_t targetCls = decodeBx(inst);
        bool match = false;
        if (heap_.isLiveObjectPtr(obj, &ctx.arena) && obj->kind == static_cast<uint8_t>(HeapKind::Object) && obj->classIdx < module.classes.size()) {
            if (obj->classIdx == targetCls) {
                match = true;
            } else {
                const auto& bases = module.classes[obj->classIdx].baseClassIndices;
                match = std::find(bases.begin(), bases.end(), targetCls) != bases.end();
            }
        }
        regs[decodeA(inst)] = match ? 1u : 0u;
    }
    DISPATCH();

    CASE_OP(CALL_VIRTUAL) {
        if (ctx.frameCount >= kMaxCallDepth) return fail("StackOverflowError");
        const uint8_t callBaseOff = decodeA(inst);
        const uint16_t vslot = decodeBx(inst);
        ObjectHeader* obj = asObjPtr(regs[callBaseOff]);
        if (!obj) return fail("NullPointerException on virtual call");
        if (obj->classIdx >= module.classes.size()) return fail("InvalidClassIndexError on virtual call");
        const auto& vt = module.classes[obj->classIdx].vtable;
        if (vslot >= vt.size() || vt[vslot] == 0xFFFFu || vt[vslot] >= module.functions.size()) {
            bool protoDispatched = false;
            auto pit = prototypeHandlers_.find(obj);
            if (pit != prototypeHandlers_.end() &&
                pit->second.invokeFnIdx < module.functions.size() &&
                pit->second.targetTypeIdx > 0 &&
                pit->second.targetTypeIdx <= module.reflectTypes.size()) {
                const auto& entry = pit->second;
                const ir::ReflectMethodEntry* rm = nullptr;
                {
                    std::vector<uint32_t> stack{entry.targetTypeIdx};
                    while (!stack.empty() && !rm) {
                        const uint32_t rtIdx1Based = stack.back();
                        stack.pop_back();
                        if (rtIdx1Based == 0 || rtIdx1Based > module.reflectTypes.size()) continue;
                        const auto& crt = module.reflectTypes[rtIdx1Based - 1];
                        for (uint32_t mi : crt.methodIndices) {
                            if (mi < module.reflectMethods.size() && module.reflectMethods[mi].vtableSlot == vslot) {
                                rm = &module.reflectMethods[mi];
                                break;
                            }
                        }
                        if (!rm) {
                            for (uint32_t ci : crt.contractTypeIndices) stack.push_back(ci);
                            for (uint32_t pi : crt.parentTypeIndices) stack.push_back(pi);
                        }
                    }
                }
                if (!rm) {
                    return fail("AbstractMethodError: prototype method not found for vtable slot " + std::to_string(vslot));
                }
                const FunctionChunk* callee = &module.functions[entry.invokeFnIdx];
                const uint32_t newBase = frame->base + callBaseOff;
                if (newBase + callee->maxRegs >= ctx.stack.size()) return fail("RegisterStackOverflowError");

                const uint32_t argc = static_cast<uint32_t>(rm->paramIndices.size());
                ArrayHeader* rawArgsArr = heap_.allocArray(argc, 1, false, HeapColor::Safe, false);
                ArrayHeader* strArgsArr = heap_.allocArray(argc, ir::kStringSlots, true, HeapColor::Safe, false);
                if (!rawArgsArr || !strArgsArr) return fail("OutOfMemoryError in prototype dispatch");
                uint64_t* rawData = heap_.arrayData(rawArgsArr);
                uint64_t* strData = heap_.arrayData(strArgsArr);

                uint32_t cursor = callBaseOff + 1;
                for (uint32_t i = 0; i < argc; ++i) {
                    const uint32_t pIdx = rm->paramIndices[i];
                    const std::string& pType = (pIdx < module.reflectParams.size()) ? module.reflectParams[pIdx].typeName : std::string{};
                    if (pType == "string" || pType == "string?") {
                        const StringFrame sf = StringFrame::loadFromSlots(regs + cursor);
                        StringFrame::storeToSlots(strData + i * ir::kStringSlots, sf.clone());
                        rawData[i] = 0u;
                        cursor += ir::kStringSlots;
                    } else if (pType == "int" || pType == "long" || pType == "i32" || pType == "i64" || pType == "short" || pType == "byte") {
                        rawData[i] = regs[cursor];
                        StringFrame::storeToSlots(strData + i * ir::kStringSlots,
                            StringFrame::makeFromView(std::to_string(static_cast<int64_t>(regs[cursor]))));
                        cursor += 1u;
                    } else if (pType == "bool") {
                        rawData[i] = regs[cursor];
                        StringFrame::storeToSlots(strData + i * ir::kStringSlots,
                            StringFrame::makeFromView(regs[cursor] ? "true" : "false"));
                        cursor += 1u;
                    } else if (pType == "double" || pType == "float") {
                        rawData[i] = regs[cursor];
                        double dv = 0.0;
                        std::memcpy(&dv, &regs[cursor], sizeof(double));
                        StringFrame::storeToSlots(strData + i * ir::kStringSlots,
                            StringFrame::makeFromView(std::to_string(dv)));
                        cursor += 1u;
                    } else {
                        rawData[i] = regs[cursor];
                        StringFrame::storeToSlots(strData + i * ir::kStringSlots, StringFrame::makeFromView(""));
                        cursor += 1u;
                    }
                }

                uint64_t* calleeRegs = ctx.stack.data() + newBase;
                calleeRegs[0] = fromObjPtr(entry.handlerObj);
                StringFrame::storeToSlots(calleeRegs + 1, StringFrame::makeFromView(rm->name));
                calleeRegs[1 + ir::kStringSlots] = fromObjPtr(reinterpret_cast<ObjectHeader*>(rawArgsArr));
                calleeRegs[2 + ir::kStringSlots] = fromObjPtr(reinterpret_cast<ObjectHeader*>(strArgsArr));

                if (callee->maxRegs > callee->paramSlots &&
                    (!callee->refRegSlots.empty() || !callee->unionRegSlots.empty())) {
                    std::memset(calleeRegs + callee->paramSlots, 0,
                                static_cast<size_t>(callee->maxRegs - callee->paramSlots) * sizeof(uint64_t));
                }
                frame->ip = static_cast<size_t>(ip - code);
                ctx.frames[ctx.frameCount++] = CallFrame{.fn = callee, .fnIdx = entry.invokeFnIdx, .base = newBase, .ip = 0, .arenaBaseDepth = heap_.arenaDepth(&ctx.arena)};
                frame = &ctx.frames[ctx.frameCount - 1];
                code = frame->fn->code.data();
                ip = code;
                regs = ctx.stack.data() + frame->base;
                protoDispatched = true;
            }
            if (protoDispatched) {
                DISPATCH();
            }
            return fail("AbstractMethodError: vtable slot " + std::to_string(vslot) + " not implemented in " + module.classes[obj->classIdx].name);
        }
        const uint16_t vFnIdx = vt[vslot];
        const FunctionChunk* callee = &module.functions[vFnIdx];
        const uint32_t newBase = frame->base + callBaseOff;
        if (newBase + callee->maxRegs >= ctx.stack.size()) return fail("RegisterStackOverflowError");
        if (callee->maxRegs > callee->paramSlots &&
            (!callee->refRegSlots.empty() || !callee->unionRegSlots.empty())) {
            std::memset(ctx.stack.data() + newBase + callee->paramSlots, 0,
                        static_cast<size_t>(callee->maxRegs - callee->paramSlots) * sizeof(uint64_t));
        }
        frame->ip = static_cast<size_t>(ip - code);
        ctx.frames[ctx.frameCount++] = CallFrame{.fn = callee, .fnIdx = vFnIdx, .base = newBase, .ip = 0, .arenaBaseDepth = heap_.arenaDepth(&ctx.arena)};
        frame = &ctx.frames[ctx.frameCount - 1];
        code = frame->fn->code.data();
        ip = code;
        regs = ctx.stack.data() + frame->base;
    }
    DISPATCH();

    CASE_OP(CLONE_OBJ) {
        ObjectHeader* src = asObjPtr(regs[decodeB(inst)]);
        if (!src) {
            regs[decodeA(inst)] = 0;
        } else if (src->kind == static_cast<uint8_t>(HeapKind::Object) && src->classIdx < module.classes.size()) {
            const auto& meta = module.classes[src->classIdx];
            const HeapColor col = (decodeC(inst) != 0) ? HeapColor::Owned : HeapColor::Safe;
            if (col == HeapColor::Safe) heap_.gcStep(module, rootScanner);
            ObjectHeader* dstObj = heap_.allocObject(static_cast<uint16_t>(src->classIdx), meta.totalSlots, col, &module);
            if (!dstObj) return fail("OutOfMemoryError");
            dstObj->phaseState = src->phaseState;
            uint64_t* srcSlots = heap_.objectSlots(src);
            uint64_t* dstSlots = heap_.objectSlots(dstObj);
            std::memcpy(dstSlots, srcSlots, static_cast<size_t>(meta.totalSlots) * sizeof(uint64_t));
            for (const uint16_t off : meta.stringFieldOffsets) {
                const StringFrame sf = StringFrame::loadFromSlots(srcSlots + off);
                StringFrame::storeToSlots(dstSlots + off, sf.clone());
            }
            for (const auto& uf : meta.unionFieldSlots) {
                if (uf.hasString && static_cast<uint32_t>(srcSlots[uf.tagOffset]) == kStringTypeId) {
                    const StringFrame sf = StringFrame::loadFromSlots(srcSlots + uf.tagOffset + 1);
                    StringFrame::storeToSlots(dstSlots + uf.tagOffset + 1, sf.clone());
                }
            }
            if (col == HeapColor::Safe) heap_.shadeChildrenOnCopy(dstObj, module);
            regs[decodeA(inst)] = fromObjPtr(dstObj);
        } else if (src->kind == static_cast<uint8_t>(HeapKind::Array)) {
            auto* srcArr = reinterpret_cast<ArrayHeader*>(src);
            const HeapColor col = (decodeC(inst) != 0) ? HeapColor::Owned : HeapColor::Safe;
            if (col == HeapColor::Safe) heap_.gcStep(module, rootScanner);
            const bool isStr = (src->flags & kHdrFlagStringElem) != 0;
            const bool isRef = (src->flags & kHdrFlagRefElem) != 0;
            ArrayHeader* dstArr = heap_.allocArray(srcArr->length, srcArr->elemSlots, isStr, col, isRef);
            if (!dstArr) return fail("OutOfMemoryError");
            uint64_t* srcData = heap_.arrayData(srcArr);
            uint64_t* dstData = heap_.arrayData(dstArr);
            if (isStr) {
                for (uint64_t i = 0; i < srcArr->length; ++i) {
                    const StringFrame sf = StringFrame::loadFromSlots(srcData + i * srcArr->elemSlots);
                    StringFrame::storeToSlots(dstData + i * srcArr->elemSlots, sf.clone());
                }
            } else {
                std::memcpy(dstData, srcData, static_cast<size_t>(srcArr->length * srcArr->elemSlots) * sizeof(uint64_t));
            }
            if (col == HeapColor::Safe) heap_.shadeChildrenOnCopy(&dstArr->header, module);
            regs[decodeA(inst)] = fromObjPtr(&dstArr->header);
        } else {
            regs[decodeA(inst)] = regs[decodeB(inst)];
        }
    }
    DISPATCH();

    CASE_OP(ARENA_ENTER) {
        const int64_t bytes = asI64(regs[decodeA(inst)]);
        heap_.enterArena(bytes > 0 ? static_cast<size_t>(bytes) : 64u, &ctx.arena);
        DISPATCH();
    }

    CASE_OP(ARENA_EXIT) {
        heap_.exitArena(module, &ctx.arena);
        DISPATCH();
    }

    CASE_OP(PROMOTE_ARENA_OBJ) {
        ObjectHeader* src = asObjPtr(regs[decodeB(inst)]);
        if (!src) {
            regs[decodeA(inst)] = 0;
        } else if (src->color == static_cast<uint8_t>(HeapColor::Arena)) {
            const HeapColor col = (decodeC(inst) != 0) ? HeapColor::Owned : HeapColor::Safe;
            ObjectHeader* promoted = heap_.promoteArenaObject(src, col, module);
            if (!promoted) return fail("OutOfMemoryError");
            regs[decodeA(inst)] = fromObjPtr(promoted);
        } else {
            regs[decodeA(inst)] = regs[decodeB(inst)];
        }
        DISPATCH();
    }

    CASE_OP(GC_COLLECT) {
        heap_.collectFull(module, rootScanner);
        DISPATCH();
    }

    CASE_OP(THROW) {
        syncIp();
        const uint8_t exReg = decodeA(inst);
        ObjectHeader* exObj = asObjPtr(regs[exReg]);
        regs[exReg] = 0;
        std::vector<std::string> savedTrace;
        savedTrace.reserve(ctx.frameCount);
        for (size_t fi = ctx.frameCount; fi > 0; --fi) {
            const CallFrame& f = ctx.frames[fi - 1];
            const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
            const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
            savedTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
        }
        const std::string throwFnName = frame->fn->name;
        const size_t throwLIdx = (frame->ip > 0) ? (frame->ip - 1) : 0;
        const uint32_t throwLine = (throwLIdx < frame->fn->lines.size()) ? frame->fn->lines[throwLIdx] : 0;
        if (ctx.throwLine == 0) {
            ctx.throwLine = throwLine;
            ctx.throwFnName = throwFnName;
            ctx.stackTrace = savedTrace;
        }
        if (!dispatchException(exObj)) {
            std::string exName = "UnhandledException";
            if (exObj && exObj->classIdx < module.classes.size()) {
                exName = module.classes[exObj->classIdx].name;
            }
            return failUnhandled("Unhandled exception: " + exName, std::move(savedTrace), throwFnName, throwLine, exObj);
        }
    }
    DISPATCH();

    CASE_OP(RETHROW) {
        syncIp();
        std::vector<std::string> savedTrace;
        savedTrace.reserve(ctx.frameCount);
        for (size_t fi = ctx.frameCount; fi > 0; --fi) {
            const CallFrame& f = ctx.frames[fi - 1];
            const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
            const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
            savedTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
        }
        const std::string throwFnName = frame->fn->name;
        const size_t throwLIdx = (frame->ip > 0) ? (frame->ip - 1) : 0;
        const uint32_t throwLine = (throwLIdx < frame->fn->lines.size()) ? frame->fn->lines[throwLIdx] : 0;
        if (!dispatchException(ctx.activeException)) {
            std::string exName = "UnhandledException";
            if (ctx.activeException && ctx.activeException->classIdx < module.classes.size()) {
                exName = module.classes[ctx.activeException->classIdx].name;
            }
            if (ctx.throwLine != 0 && !ctx.stackTrace.empty()) {
                return failUnhandled("Unhandled exception: " + exName, std::move(ctx.stackTrace),
                                     std::move(ctx.throwFnName), ctx.throwLine, ctx.activeException);
            }
            return failUnhandled("Unhandled exception: " + exName, std::move(savedTrace), throwFnName, throwLine, ctx.activeException);
        }
    }
    DISPATCH();

    CASE_OP(TRAP_EXCEPTIONAL) {
        ObjectHeader* exObj = asObjPtr(regs[decodeA(inst)]);
        if (exObj) {
            syncIp();
            std::vector<std::string> savedTrace;
            savedTrace.reserve(ctx.frameCount);
            for (size_t fi = ctx.frameCount; fi > 0; --fi) {
                const CallFrame& f = ctx.frames[fi - 1];
                const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
                const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
                savedTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
            }
            const std::string throwFnName = frame->fn->name;
            const size_t throwLIdx = (frame->ip > 0) ? (frame->ip - 1) : 0;
            const uint32_t throwLine = (throwLIdx < frame->fn->lines.size()) ? frame->fn->lines[throwLIdx] : 0;
            if (ctx.throwLine == 0) {
                ctx.throwLine = throwLine;
                ctx.throwFnName = throwFnName;
                ctx.stackTrace = savedTrace;
            }
            if (!dispatchException(exObj)) {
                std::string exName = "ObjectIsExceptionOccuredException";
                if (exObj->classIdx < module.classes.size()) {
                    exName = module.classes[exObj->classIdx].name;
                }
                return failUnhandled("Unhandled exception from Exceptional<T>: " + exName, std::move(savedTrace), throwFnName, throwLine, exObj);
            }
        }
    }
    DISPATCH();

    CASE_OP(GET_BITS) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        if (!obj) return fail("NullPointerException on packed bitfield read");
        const uint8_t bfIdx = decodeC(inst);
        if (obj->classIdx >= module.classes.size() || bfIdx >= module.classes[obj->classIdx].bitFields.size()) {
            return fail("InvalidBitFieldDescriptor");
        }
        regs[decodeA(inst)] = readPackedBits(heap_.objectSlots(obj), module.classes[obj->classIdx].bitFields[bfIdx]);
        DISPATCH();
    }

    CASE_OP(SET_BITS) {
        ObjectHeader* obj = asObjPtr(regs[decodeA(inst)]);
        if (!obj) return fail("NullPointerException on packed bitfield write");
        const uint8_t bfIdx = decodeC(inst);
        if (obj->classIdx >= module.classes.size() || bfIdx >= module.classes[obj->classIdx].bitFields.size()) {
            return fail("InvalidBitFieldDescriptor");
        }
        writePackedBits(heap_.objectSlots(obj), module.classes[obj->classIdx].bitFields[bfIdx], regs[decodeB(inst)]);
        DISPATCH();
    }

    CASE_OP(PHASE_GET) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        if (!obj) return fail("NullPointerException on phase read");
        std::atomic_ref<uint16_t> ph(obj->phaseState);
        regs[decodeA(inst)] = static_cast<uint64_t>(ph.load(std::memory_order_acquire));
        DISPATCH();
    }

    CASE_OP(PHASE_SET) {
        ObjectHeader* obj = asObjPtr(regs[decodeA(inst)]);
        if (!obj) return fail("NullPointerException on phase write");
        std::atomic_ref<uint16_t> ph(obj->phaseState);
        ph.store(static_cast<uint16_t>(decodeB(inst)), std::memory_order_release);
        DISPATCH();
    }

    CASE_OP(PHASE_CAS) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        if (!obj) return fail("NullPointerException on shared phase CAS");
        const uint8_t specIdx = decodeC(inst);
        if (specIdx >= module.phaseSpecs.size()) return fail("InvalidPhaseCasSpec");
        const auto& spec = module.phaseSpecs[specIdx];
        std::atomic_ref<uint16_t> ph(obj->phaseState);
        uint16_t cur = ph.load(std::memory_order_acquire);
        bool ok = false;
        while (cur < 32u && ((spec.expectedMask & (1u << cur)) != 0)) {
            if (ph.compare_exchange_weak(cur, spec.targetPhase, std::memory_order_acq_rel)) {
                ok = true;
                break;
            }
        }
        regs[decodeA(inst)] = ok ? 1u : 0u;
        DISPATCH();
    }

    CASE_OP(CALL_DYN) {
        const uint16_t fnIdx = static_cast<uint16_t>(regs[decodeB(inst)]);
        if (fnIdx == 0xFFFFu) {
            DISPATCH();
        }
        if (fnIdx >= module.functions.size()) {
            return fail("Invalid dynamic call function index");
        }
        if (ctx.frameCount >= kMaxCallDepth) return fail("StackOverflowError");
        const FunctionChunk* callee = &module.functions[fnIdx];
        const uint32_t newBase = frame->base + decodeA(inst);
        if (newBase + callee->maxRegs >= ctx.stack.size()) return fail("RegisterStackOverflowError");
        if (callee->maxRegs > callee->paramSlots &&
            (!callee->refRegSlots.empty() || !callee->unionRegSlots.empty())) {
            std::memset(ctx.stack.data() + newBase + callee->paramSlots, 0,
                        static_cast<size_t>(callee->maxRegs - callee->paramSlots) * sizeof(uint64_t));
        }
        frame->ip = static_cast<size_t>(ip - code);
        ctx.frames[ctx.frameCount++] = CallFrame{.fn = callee, .base = newBase, .ip = 0, .arenaBaseDepth = heap_.arenaDepth(&ctx.arena)};
        frame = &ctx.frames[ctx.frameCount - 1];
        code = frame->fn->code.data();
        ip = code;
        regs = ctx.stack.data() + frame->base;
        DISPATCH();
    }

    CASE_OP(CALL_EXTERN) {
        const uint16_t extIdx = decodeBx(inst);
        if (extIdx >= module.externFuncs.size()) {
            return fail("Invalid extern function index");
        }
        const auto& ef = module.externFuncs[extIdx];
        void* dlh = nullptr;
        if (ef.libPath.empty()) {
            dlh = kinet::core::platform::openLibraryPortable("", false);
        } else {
            std::unique_lock<std::mutex> dlLk(rt_->regMutex, std::defer_lock);
            if (heap_.isMultithreaded()) dlLk.lock();
            if (auto it = dlHandles_.find(ef.libPath); it != dlHandles_.end()) {
                dlh = it->second;
            } else {
                dlh = kinet::core::platform::openLibraryPortable(ef.libPath, true);
                if (!dlh) {
                    const std::string err = kinet::core::platform::lastLibraryError();
                    return fail("Failed to load extern library '" + ef.libPath + "'" +
                                (err.empty() ? "" : (": " + err)));
                }
                dlHandles_.emplace(ef.libPath, dlh);
            }
        }
        void* sym = kinet::core::platform::findSymbol(dlh, ef.symbolName.c_str());
        if (!sym) {
            return fail("Unresolved extern symbol '" + ef.symbolName + "'");
        }

        uint64_t* base = regs + decodeA(inst);
        uint64_t iArgs[6]{};
        double fArgs[8]{};
        size_t nInt = 0;
        size_t nFp = 0;
        std::vector<std::string> tempStrs;
        tempStrs.reserve(ef.paramTypes.size());
        size_t slot = 0;
        for (const uint8_t ptRaw : ef.paramTypes) {
            const auto pt = static_cast<ir::FfiType>(ptRaw);
            if (pt == ir::FfiType::F32) {
                if (nFp >= 8) return fail("CallExtern supports at most 8 floating-point arguments");
                const float f32 = static_cast<float>(asF64(base[slot]));
                uint64_t bits = 0;
                std::memcpy(&bits, &f32, sizeof(float));
                double packed = 0.0;
                std::memcpy(&packed, &bits, sizeof(double));
                fArgs[nFp++] = packed;
                ++slot;
            } else if (pt == ir::FfiType::F64) {
                if (nFp >= 8) return fail("CallExtern supports at most 8 floating-point arguments");
                fArgs[nFp++] = asF64(base[slot]);
                ++slot;
            } else if (pt == ir::FfiType::CStr) {
                if (nInt >= 6) return fail("CallExtern supports at most 6 integer/pointer arguments");
                StringFrame sf = StringFrame::loadFromSlots(base + slot);
                tempStrs.emplace_back(sf.view());
                sf.destroy();
                iArgs[nInt++] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tempStrs.back().c_str()));
                slot += ir::kStringSlots;
            } else {
                if (nInt >= 6) return fail("CallExtern supports at most 6 integer/pointer arguments");
                iArgs[nInt++] = base[slot];
                ++slot;
            }
        }

        using SysVIntFn = uint64_t(*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                      double, double, double, double, double, double, double, double);
        using SysVF32Fn = float(*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                   double, double, double, double, double, double, double, double);
        using SysVF64Fn = double(*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                    double, double, double, double, double, double, double, double);

        auto callIntRet = [&]() -> uint64_t {
            return reinterpret_cast<SysVIntFn>(sym)(
                iArgs[0], iArgs[1], iArgs[2], iArgs[3], iArgs[4], iArgs[5],
                fArgs[0], fArgs[1], fArgs[2], fArgs[3], fArgs[4], fArgs[5], fArgs[6], fArgs[7]);
        };
        auto callFloatRet = [&]() -> float {
            return reinterpret_cast<SysVF32Fn>(sym)(
                iArgs[0], iArgs[1], iArgs[2], iArgs[3], iArgs[4], iArgs[5],
                fArgs[0], fArgs[1], fArgs[2], fArgs[3], fArgs[4], fArgs[5], fArgs[6], fArgs[7]);
        };
        auto callDoubleRet = [&]() -> double {
            return reinterpret_cast<SysVF64Fn>(sym)(
                iArgs[0], iArgs[1], iArgs[2], iArgs[3], iArgs[4], iArgs[5],
                fArgs[0], fArgs[1], fArgs[2], fArgs[3], fArgs[4], fArgs[5], fArgs[6], fArgs[7]);
        };

        const auto rt = static_cast<ir::FfiType>(ef.retType);
        switch (rt) {
            case ir::FfiType::Void:
                (void)callIntRet();
                break;
            case ir::FfiType::I32: {
                const int32_t v = static_cast<int32_t>(static_cast<uint32_t>(callIntRet()));
                base[0] = fromI64(static_cast<int64_t>(v));
                break;
            }
            case ir::FfiType::I64:
            case ir::FfiType::Ptr:
                base[0] = callIntRet();
                break;
            case ir::FfiType::F32:
                base[0] = fromF64(static_cast<double>(callFloatRet()));
                break;
            case ir::FfiType::F64:
                base[0] = fromF64(callDoubleRet());
                break;
            case ir::FfiType::CStr: {
                const char* cstr = reinterpret_cast<const char*>(static_cast<uintptr_t>(callIntRet()));
                StringFrame::storeToSlots(base, StringFrame::makeFromView(cstr ? std::string_view(cstr) : std::string_view{}));
                break;
            }
        }
    }
    DISPATCH();

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#else
        default:
            return fail("Invalid opcode");
        }
    }
#endif

#undef DISPATCH
#undef CASE_OP
}

const ir::ReflectTypeEntry* VirtualMachine::resolveReflectType(const ir::BytecodeModule& module, uint64_t handle) const noexcept {
    if (handle == 0 || (handle & kReflectTagMask) != 0) return nullptr;
    const size_t idx = static_cast<size_t>((handle & kReflectIdxMask) - 1);
    if (idx < module.reflectTypes.size()) return &module.reflectTypes[idx];
    const size_t dIdx = idx - module.reflectTypes.size();
    if (dIdx < dynReflectTypes_.size()) return &dynReflectTypes_[dIdx];
    return nullptr;
}

const ir::ReflectFieldEntry* VirtualMachine::resolveReflectField(const ir::BytecodeModule& module, uint64_t handle) const noexcept {
    if ((handle & kReflectTagMask) != kTagField) return nullptr;
    const size_t idx = static_cast<size_t>((handle & kReflectIdxMask) - 1);
    return (idx < module.reflectFields.size()) ? &module.reflectFields[idx] : nullptr;
}

const ir::ReflectMethodEntry* VirtualMachine::resolveReflectMethod(const ir::BytecodeModule& module, uint64_t handle) const noexcept {
    if ((handle & kReflectTagMask) != kTagMethod) return nullptr;
    const size_t idx = static_cast<size_t>((handle & kReflectIdxMask) - 1);
    return (idx < module.reflectMethods.size()) ? &module.reflectMethods[idx] : nullptr;
}

const ir::ReflectParamEntry* VirtualMachine::resolveReflectParam(const ir::BytecodeModule& module, uint64_t handle) const noexcept {
    if ((handle & kReflectTagMask) != kTagParam) return nullptr;
    const size_t idx = static_cast<size_t>((handle & kReflectIdxMask) - 1);
    return (idx < module.reflectParams.size()) ? &module.reflectParams[idx] : nullptr;
}

const std::vector<ir::ReflectMarkEntry>* VirtualMachine::resolveTargetMarks(const ir::BytecodeModule& module, uint64_t handle) const noexcept {
    if (const auto* rt = resolveReflectType(module, handle)) return &rt->marks;
    if (const auto* rf = resolveReflectField(module, handle)) return &rf->marks;
    if (const auto* rm = resolveReflectMethod(module, handle)) return &rm->marks;
    if (const auto* rp = resolveReflectParam(module, handle)) return &rp->marks;
    return nullptr;
}

uint64_t VirtualMachine::materializeMarkObject(const ir::BytecodeModule& module, const ir::ReflectMarkEntry& rme) {
    if (rme.markClassIdx == 0xFFFFu || rme.markClassIdx >= module.classes.size()) return 0u;
    ObjectHeader* obj = heap_.allocObject(rme.markClassIdx, module.classes[rme.markClassIdx].totalSlots, HeapColor::Safe);
    if (!obj) return 0u;
    uint64_t* slots = heap_.objectSlots(obj);
    for (const uint16_t strOff : module.classes[rme.markClassIdx].stringFieldOffsets) {
        StringFrame::storeToSlots(slots + strOff, StringFrame::makeFromView(""));
    }
    for (const auto& fv : rme.fields) {
        if (fv.kind == 2) {
            StringFrame::storeToSlots(slots + fv.slotOffset, StringFrame::makeFromView(fv.strVal));
        } else if (fv.kind == 3) {
            slots[fv.slotOffset] = (fv.rawVal < globals_.size()) ? globals_[static_cast<size_t>(fv.rawVal)] : 0u;
        } else if (fv.kind == 4) {
            const uint64_t len = fv.rawVal;
            ArrayHeader* arr = heap_.allocArray(len, ir::kStringSlots, true, HeapColor::Safe, false);
            if (arr) {
                uint64_t* data = heap_.arrayData(arr);
                size_t start = 0;
                for (uint64_t i = 0; i < len; ++i) {
                    size_t nl = fv.strVal.find('\n', start);
                    std::string_view item = (nl == std::string::npos)
                        ? std::string_view(fv.strVal).substr(start)
                        : std::string_view(fv.strVal).substr(start, nl - start);
                    StringFrame::storeToSlots(data + i * ir::kStringSlots, StringFrame::makeFromView(item));
                    start = (nl == std::string::npos) ? fv.strVal.size() : (nl + 1);
                }
                slots[fv.slotOffset] = fromObjPtr(reinterpret_cast<ObjectHeader*>(arr));
            }
        } else {
            slots[fv.slotOffset] = fv.rawVal;
        }
    }
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(obj));
}

void VirtualMachine::setupBootstrapFrame(const ir::BytecodeModule& module, ExecContext& ctx, size_t bootIdx) {
    const auto& rb = module.runtimeBootstrap[bootIdx];
    const ir::FunctionChunk* fn = &module.functions[rb.funcIdx];
    const size_t clearSlots = std::max<size_t>(static_cast<size_t>(fn->maxRegs) + 4, 4);
    std::fill_n(ctx.stack.begin(), clearSlots, 0u);
    const auto* marks = resolveTargetMarks(module, rb.targetHandle);
    const uint64_t markObj = (marks && rb.markIndex < marks->size())
        ? materializeMarkObject(module, (*marks)[rb.markIndex])
        : 0u;
    ctx.stack[0] = 0u;
    ctx.stack[1] = markObj;
    ctx.stack[2] = rb.targetHandle;
    ctx.frames[0] = CallFrame{.fn = fn, .fnIdx = rb.funcIdx, .base = 0, .ip = 0, .arenaBaseDepth = 0};
}

bool VirtualMachine::linkDynamicModule(ir::BytecodeModule& host,
                                       const ir::BytecodeModule& plugin,
                                       std::vector<std::string>& outLoadedClasses,
                                       std::string& outError) {
    using namespace ir;

    const size_t intOff = host.constants.ints.size();
    const size_t fltOff = host.constants.floats.size();
    const size_t strOff = host.constants.strings.size();
    host.constants.ints.insert(host.constants.ints.end(), plugin.constants.ints.begin(), plugin.constants.ints.end());
    host.constants.floats.insert(host.constants.floats.end(), plugin.constants.floats.begin(), plugin.constants.floats.end());
    host.constants.strings.insert(host.constants.strings.end(), plugin.constants.strings.begin(), plugin.constants.strings.end());

    const uint16_t globalOff = host.globalSlots;
    if (static_cast<uint32_t>(host.globalSlots) + plugin.globalSlots > 0xFFFFu) {
        outError = "Global slot overflow while linking dynamic .kar module";
        return false;
    }
    host.globalSlots = static_cast<uint16_t>(host.globalSlots + plugin.globalSlots);
    globals_.resize(host.globalSlots, 0u);
    for (const uint16_t gr : plugin.globalRefSlots) {
        host.globalRefSlots.push_back(static_cast<uint16_t>(gr + globalOff));
    }

    const size_t phaseOff = host.phaseSpecs.size();
    host.phaseSpecs.insert(host.phaseSpecs.end(), plugin.phaseSpecs.begin(), plugin.phaseSpecs.end());
    const size_t extOff = host.externFuncs.size();
    host.externFuncs.insert(host.externFuncs.end(), plugin.externFuncs.begin(), plugin.externFuncs.end());

    std::unordered_map<std::string, uint32_t> hostTypeByFqn;
    std::unordered_map<std::string, uint32_t> hostTypeByName;
    std::unordered_map<std::string, uint16_t> hostClsByFqn;
    std::unordered_map<std::string, uint16_t> hostClsByName;
    uint32_t maxHostTypeId = 20u;
    for (const auto& cm : host.classes) {
        if (cm.typeId > maxHostTypeId) maxHostTypeId = cm.typeId;
    }
    for (size_t i = 0; i < host.classes.size(); ++i) {
        hostClsByName.try_emplace(host.classes[i].name, static_cast<uint16_t>(i));
    }
    for (size_t i = 0; i < host.reflectTypes.size(); ++i) {
        const auto& rt = host.reflectTypes[i];
        const uint32_t rtIdx1 = static_cast<uint32_t>(i + 1);
        if (!rt.fqn.empty()) hostTypeByFqn.try_emplace(rt.fqn, rtIdx1);
        if (!rt.name.empty()) hostTypeByName.try_emplace(rt.name, rtIdx1);
        if (rt.classIdx != 0xFFFFu && rt.classIdx < host.classes.size()) {
            if (!rt.fqn.empty()) hostClsByFqn.try_emplace(rt.fqn, rt.classIdx);
            if (!rt.name.empty()) hostClsByName.try_emplace(rt.name, rt.classIdx);
        }
    }
    std::unordered_map<uint16_t, uint32_t> hostClsIdxToTypeId;
    for (size_t i = 0; i < host.classes.size(); ++i) {
        hostClsIdxToTypeId[static_cast<uint16_t>(i)] = host.classes[i].typeId;
    }

    std::vector<uint16_t> clsRemap(plugin.classes.size(), 0xFFFFu);
    std::vector<bool> clsIsShared(plugin.classes.size(), false);
    std::unordered_map<uint32_t, uint32_t> typeIdRemap;
    std::unordered_map<uint16_t, std::string> pluginClsIdxToFqn;
    for (const auto& rt : plugin.reflectTypes) {
        if (rt.classIdx != 0xFFFFu && rt.classIdx < plugin.classes.size() && !rt.fqn.empty()) {
            pluginClsIdxToFqn[rt.classIdx] = rt.fqn;
        }
    }

    uint32_t nextNewTypeId = maxHostTypeId + 1u;
    for (size_t i = 0; i < plugin.classes.size(); ++i) {
        const auto& pc = plugin.classes[i];
        uint16_t sharedHostIdx = 0xFFFFu;
        if (auto fit = pluginClsIdxToFqn.find(static_cast<uint16_t>(i)); fit != pluginClsIdxToFqn.end()) {
            if (auto hit = hostClsByFqn.find(fit->second); hit != hostClsByFqn.end()) {
                sharedHostIdx = hit->second;
            }
        }
        if (sharedHostIdx == 0xFFFFu) {
            if (auto hit = hostClsByName.find(pc.name); hit != hostClsByName.end()) {
                sharedHostIdx = hit->second;
            }
        }
        if (sharedHostIdx != 0xFFFFu) {
            clsRemap[i] = sharedHostIdx;
            clsIsShared[i] = true;
            if (pc.typeId > 20u) {
                typeIdRemap[pc.typeId] = hostClsIdxToTypeId[sharedHostIdx];
            }
        } else {
            const uint16_t newIdx = static_cast<uint16_t>(host.classes.size());
            clsRemap[i] = newIdx;
            clsIsShared[i] = false;
            const uint32_t newTid = (pc.typeId > 20u) ? nextNewTypeId++ : pc.typeId;
            if (pc.typeId > 20u) typeIdRemap[pc.typeId] = newTid;
            host.classes.push_back(pc);
            host.classes.back().typeId = newTid;
        }
    }

    auto remapVtableKey = [&](const std::string& key) -> std::string {
        const size_t hashPos = key.find('#');
        if (hashPos == std::string::npos) return key;
        std::string out = key.substr(0, hashPos + 1);
        std::string_view rest(key.c_str() + hashPos + 1, key.size() - hashPos - 1);
        size_t i = 0;
        while (i < rest.size()) {
            if (rest[i] >= '0' && rest[i] <= '9') {
                size_t j = i;
                uint32_t num = 0;
                while (j < rest.size() && rest[j] >= '0' && rest[j] <= '9') {
                    num = num * 10u + static_cast<uint32_t>(rest[j] - '0');
                    ++j;
                }
                if (auto it = typeIdRemap.find(num); it != typeIdRemap.end()) num = it->second;
                out += std::to_string(num);
                i = j;
            } else {
                out.push_back(rest[i++]);
            }
        }
        return out;
    };

    const uint16_t maxPluginVslot = plugin.nextVtableSlot;
    std::vector<uint16_t> vslotRemap(maxPluginVslot, 0xFFFFu);
    for (const auto& [pkey, pslot] : plugin.vtableKeyToSlot) {
        if (pslot >= vslotRemap.size()) vslotRemap.resize(pslot + 1, 0xFFFFu);
        const std::string rkey = remapVtableKey(pkey);
        vslotRemap[pslot] = host.getOrCreateVtableSlot(rkey);
    }
    for (auto& cm : host.classes) {
        if (cm.vtable.size() < host.nextVtableSlot) {
            cm.vtable.resize(host.nextVtableSlot, 0xFFFFu);
        }
    }

    const uint16_t fnOff = static_cast<uint16_t>(host.functions.size());
    host.functions.reserve(host.functions.size() + plugin.functions.size());
    for (size_t fi = 0; fi < plugin.functions.size(); ++fi) {
        FunctionChunk fn = plugin.functions[fi];
        for (uint32_t& inst : fn.code) {
            const OpCode op = decodeOp(inst);
            const uint8_t a = decodeA(inst);
            const uint16_t bx = decodeBx(inst);
            switch (op) {
                case OpCode::LoadKI64:
                    inst = encodeABx(op, a, static_cast<uint16_t>(bx + intOff));
                    break;
                case OpCode::LoadKF64:
                    inst = encodeABx(op, a, static_cast<uint16_t>(bx + fltOff));
                    break;
                case OpCode::LoadKStr:
                    inst = encodeABx(op, a, static_cast<uint16_t>(bx + strOff));
                    break;
                case OpCode::LoadGlobal:
                case OpCode::SetGlobal:
                    inst = encodeABx(op, a, static_cast<uint16_t>(bx + globalOff));
                    break;
                case OpCode::Call:
                    inst = encodeABx(op, a, static_cast<uint16_t>(bx + fnOff));
                    break;
                case OpCode::NewObjSafe:
                case OpCode::NewObjOwned:
                case OpCode::NewObjArena:
                case OpCode::IsInstance:
                case OpCode::IsInstanceWide:
                    if (bx < clsRemap.size()) inst = encodeABx(op, a, clsRemap[bx]);
                    break;
                case OpCode::CallVirtual:
                    if (bx < vslotRemap.size() && vslotRemap[bx] != 0xFFFFu) {
                        inst = encodeABx(op, a, vslotRemap[bx]);
                    }
                    break;
                case OpCode::PhaseCas:
                    inst = encodeABx(op, a, static_cast<uint16_t>(bx + phaseOff));
                    break;
                case OpCode::CallExtern:
                    inst = encodeABx(op, a, static_cast<uint16_t>(bx + extOff));
                    break;
                default:
                    break;
            }
        }
        const uint16_t newFnIdx = static_cast<uint16_t>(host.functions.size());
        host.funcIndex.try_emplace(fn.name, newFnIdx);
        host.functions.push_back(std::move(fn));
    }

    for (size_t i = 0; i < plugin.classes.size(); ++i) {
        if (clsIsShared[i]) continue;
        const auto& pc = plugin.classes[i];
        auto& hc = host.classes[clsRemap[i]];
        hc.baseClassIndices.clear();
        for (const uint16_t pb : pc.baseClassIndices) {
            if (pb < clsRemap.size()) hc.baseClassIndices.push_back(clsRemap[pb]);
        }
        hc.zeroArgCtorFuncIdx = (pc.zeroArgCtorFuncIdx != 0xFFFFu)
            ? static_cast<uint16_t>(pc.zeroArgCtorFuncIdx + fnOff)
            : 0xFFFFu;
        hc.ctorFuncIndices.clear();
        for (const uint16_t cf : pc.ctorFuncIndices) {
            hc.ctorFuncIndices.push_back(static_cast<uint16_t>(cf + fnOff));
        }
        hc.vtable.assign(host.nextVtableSlot, 0xFFFFu);
        for (size_t ps = 0; ps < pc.vtable.size(); ++ps) {
            if (pc.vtable[ps] == 0xFFFFu) continue;
            if (ps < vslotRemap.size() && vslotRemap[ps] != 0xFFFFu) {
                hc.vtable[vslotRemap[ps]] = static_cast<uint16_t>(pc.vtable[ps] + fnOff);
            }
        }
    }

    const uint32_t paramOff = static_cast<uint32_t>(host.reflectParams.size());
    const uint32_t fieldOff = static_cast<uint32_t>(host.reflectFields.size());
    const uint32_t methOff  = static_cast<uint32_t>(host.reflectMethods.size());
    const uint32_t typeOff  = static_cast<uint32_t>(host.reflectTypes.size());

    std::vector<uint32_t> typeIdxRemap(plugin.reflectTypes.size() + 1, 0);
    for (size_t i = 0; i < plugin.reflectTypes.size(); ++i) {
        const auto& prt = plugin.reflectTypes[i];
        uint32_t existing = 0;
        if (!prt.fqn.empty()) {
            if (auto it = hostTypeByFqn.find(prt.fqn); it != hostTypeByFqn.end()) existing = it->second;
        }
        if (existing == 0 && !prt.name.empty()) {
            if (auto it = hostTypeByName.find(prt.name); it != hostTypeByName.end()) existing = it->second;
        }
        if (existing != 0) {
            typeIdxRemap[i + 1] = existing;
        } else {
            typeIdxRemap[i + 1] = typeOff + static_cast<uint32_t>(i + 1);
        }
    }
    auto mapTypeIdx = [&](uint32_t ti) -> uint32_t {
        return (ti > 0 && ti < typeIdxRemap.size()) ? typeIdxRemap[ti] : ti;
    };

    for (auto rp : plugin.reflectParams) {
        rp.typeIdx = mapTypeIdx(rp.typeIdx);
        host.reflectParams.push_back(std::move(rp));
    }
    for (auto rf : plugin.reflectFields) {
        rf.ownerTypeIdx = mapTypeIdx(rf.ownerTypeIdx);
        rf.typeIdx = mapTypeIdx(rf.typeIdx);
        host.reflectFields.push_back(std::move(rf));
    }
    for (auto rm : plugin.reflectMethods) {
        rm.ownerTypeIdx = mapTypeIdx(rm.ownerTypeIdx);
        rm.returnTypeIdx = mapTypeIdx(rm.returnTypeIdx);
        for (uint32_t& pi : rm.paramIndices) pi += paramOff;
        if (rm.funcIdx != 0xFFFFu) rm.funcIdx = static_cast<uint16_t>(rm.funcIdx + fnOff);
        if (rm.vtableSlot != 0xFFFFu && rm.vtableSlot < vslotRemap.size() && vslotRemap[rm.vtableSlot] != 0xFFFFu) {
            rm.vtableSlot = vslotRemap[rm.vtableSlot];
        }
        host.reflectMethods.push_back(std::move(rm));
    }
    for (size_t i = 0; i < plugin.reflectTypes.size(); ++i) {
        auto rt = plugin.reflectTypes[i];
        const bool isNew = (typeIdxRemap[i + 1] >= typeOff + 1u);
        if (rt.classIdx != 0xFFFFu && rt.classIdx < clsRemap.size()) rt.classIdx = clsRemap[rt.classIdx];
        rt.innerTypeIdx = mapTypeIdx(rt.innerTypeIdx);
        for (uint32_t& e : rt.elementTypeIndices) e = mapTypeIdx(e);
        for (uint32_t& fi : rt.fieldIndices) fi += fieldOff;
        for (uint32_t& mi : rt.methodIndices) mi += methOff;
        for (uint32_t& ci : rt.constructorIndices) ci += methOff;
        for (uint32_t& pi : rt.parentTypeIndices) pi = mapTypeIdx(pi);
        for (uint32_t& ci : rt.contractTypeIndices) ci = mapTypeIdx(ci);
        if (isNew && !rt.isContract && !rt.isFrame && !rt.isEnum &&
            !(rt.namespaceName == "kinet" || rt.namespaceName.starts_with("kinet."))) {
            outLoadedClasses.push_back(rt.fqn.empty() ? rt.name : rt.fqn);
        }
        host.reflectTypes.push_back(std::move(rt));
    }
    if (plugin.reflectTypes.empty()) {
        for (size_t i = 0; i < plugin.classes.size(); ++i) {
            if (clsIsShared[i]) continue;
            const uint16_t mappedIdx = clsRemap[i];
            const auto& hc = host.classes[mappedIdx];
            ir::ReflectTypeEntry rt;
            rt.name = hc.name;
            rt.fqn = hc.name;
            rt.kind = 0;
            rt.classIdx = mappedIdx;
            rt.sizeOfBytes = static_cast<int32_t>(hc.totalSlots) * 8;
            outLoadedClasses.push_back(hc.name);
            host.reflectTypes.push_back(std::move(rt));
        }
    }
    return true;
}

bool VirtualMachine::handleRuntimeHostCall(ir::BytecodeModule& module,
                                           ExecContext& ctx,
                                           uint16_t hostId,
                                           uint64_t* baseRegs,
                                           std::string& outError,
                                           ObjectHeader** outException) {
    (void)ctx;
    using ir::HostFuncId;

    const uint64_t selfH = baseRegs[0];
    const uint64_t* argRegs = baseRegs + 1;

    auto getType = [&](uint64_t h) -> const ir::ReflectTypeEntry* {
        return resolveReflectType(module, h);
    };
    auto getField = [&](uint64_t h) -> const ir::ReflectFieldEntry* {
        return resolveReflectField(module, h);
    };
    auto getMethod = [&](uint64_t h) -> const ir::ReflectMethodEntry* {
        return resolveReflectMethod(module, h);
    };
    auto getParam = [&](uint64_t h) -> const ir::ReflectParamEntry* {
        return resolveReflectParam(module, h);
    };

    auto storeStr = [&](std::string_view sv) {
        StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(sv));
    };
    auto storeBool = [&](bool b) { baseRegs[0] = b ? 1u : 0u; };
    auto storeInt = [&](int64_t v) { baseRegs[0] = static_cast<uint64_t>(v); };
    auto storeU64Arr = [&](const std::vector<uint64_t>& vals, bool isRef = false) -> bool {
        ArrayHeader* arr = heap_.allocArray(vals.size(), 1, false, HeapColor::Safe, isRef);
        if (!arr) {
            outError = "OutOfMemoryError in reflection array";
            return false;
        }
        uint64_t* data = heap_.arrayData(arr);
        for (size_t i = 0; i < vals.size(); ++i) data[i] = vals[i];
        baseRegs[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&arr->header));
        return true;
    };
    auto enumVal = [&](uint16_t base, uint8_t ord) -> uint64_t {
        if (base == 0xFFFFu) return 0u;
        const size_t idx = static_cast<size_t>(base) + ord;
        return (idx < globals_.size()) ? globals_[idx] : 0u;
    };

    auto toKebab = [](std::string_view name) -> std::string {
        std::string out;
        for (size_t i = 0; i < name.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(name[i]);
            if (std::isupper(c)) {
                if (i > 0) out.push_back('-');
                out.push_back(static_cast<char>(std::tolower(c)));
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
        return out;
    };

    auto getMarksVec = [&]() -> const std::vector<ir::ReflectMarkEntry>* {
        return resolveTargetMarks(module, selfH);
    };

    auto materializeMark = [&](const ir::ReflectMarkEntry& rme) -> uint64_t {
        return materializeMarkObject(module, rme);
    };

    auto internDynType = [&](ir::ReflectTypeEntry entry) -> uint64_t {
        auto matches = [&](const ir::ReflectTypeEntry& a, const ir::ReflectTypeEntry& b) -> bool {
            return a.kind == b.kind &&
                   a.innerTypeIdx == b.innerTypeIdx &&
                   a.elementTypeIndices == b.elementTypeIndices &&
                   a.bitWidth == b.bitWidth &&
                   a.isSigned == b.isSigned &&
                   a.phaseNames == b.phaseNames;
        };
        for (size_t i = 0; i < module.reflectTypes.size(); ++i) {
            if (matches(module.reflectTypes[i], entry)) return static_cast<uint64_t>(i + 1);
        }
        for (size_t i = 0; i < dynReflectTypes_.size(); ++i) {
            if (matches(dynReflectTypes_[i], entry)) {
                return static_cast<uint64_t>(module.reflectTypes.size() + i + 1);
            }
        }
        dynReflectTypes_.push_back(std::move(entry));
        return static_cast<uint64_t>(module.reflectTypes.size() + dynReflectTypes_.size());
    };

    const auto* rt = getType(selfH);
    const auto* rf = getField(selfH);
    const auto* rm = getMethod(selfH);
    const auto* rp = getParam(selfH);

    switch (static_cast<HostFuncId>(hostId)) {
        case HostFuncId::TargetGetName:
            if (rt) storeStr(rt->name);
            else if (rf) storeStr(rf->name);
            else if (rm) storeStr(rm->name);
            else if (rp) storeStr(rp->name);
            else storeStr("");
            return true;
        case HostFuncId::TargetMarkCount: {
            const auto* ms = getMarksVec();
            storeInt(ms ? static_cast<int64_t>(ms->size()) : 0);
            return true;
        }
        case HostFuncId::TargetHasMark: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            const std::string key = toKebab(sf.view());
            const auto* ms = getMarksVec();
            bool found = false;
            if (ms) {
                for (const auto& m : *ms) {
                    if (m.kebabName == key) { found = true; break; }
                }
            }
            storeBool(found);
            return true;
        }
        case HostFuncId::TargetHasMarkClass: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            const auto* ms = getMarksVec();
            bool found = false;
            if (ms) {
                for (const auto& m : *ms) {
                    if ((mTypeH != 0 && m.markTypeIdx == mTypeH) || (!key.empty() && m.kebabName == key)) {
                        found = true;
                        break;
                    }
                }
            }
            storeBool(found);
            return true;
        }
        case HostFuncId::TargetGetMarkStr: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            const std::string key = toKebab(sf.view());
            const auto* ms = getMarksVec();
            uint64_t objH = 0u;
            if (ms) {
                for (const auto& m : *ms) {
                    if (m.kebabName == key) { objH = materializeMark(m); break; }
                }
            }
            baseRegs[0] = objH;
            return true;
        }
        case HostFuncId::TargetGetMarkClass: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            const auto* ms = getMarksVec();
            uint64_t objH = 0u;
            if (ms) {
                for (const auto& m : *ms) {
                    const bool match = (mTypeH != 0 && m.markTypeIdx != 0)
                        ? (m.markTypeIdx == mTypeH)
                        : (!key.empty() && m.kebabName == key);
                    if (match) {
                        objH = materializeMark(m);
                        break;
                    }
                }
            }
            baseRegs[0] = objH;
            return true;
        }
        case HostFuncId::TargetGetMarks: {
            const auto* ms = getMarksVec();
            std::vector<uint64_t> objs;
            if (ms) {
                for (const auto& m : *ms) {
                    if (const uint64_t oh = materializeMark(m); oh != 0u) objs.push_back(oh);
                }
            }
            return storeU64Arr(objs, true);
        }
        case HostFuncId::TargetGetMarksClass: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            const auto* ms = getMarksVec();
            std::vector<uint64_t> objs;
            if (ms) {
                for (const auto& m : *ms) {
                    if ((mTypeH != 0 && m.markTypeIdx == mTypeH) || (!key.empty() && m.kebabName == key)) {
                        if (const uint64_t oh = materializeMark(m); oh != 0u) objs.push_back(oh);
                    }
                }
            }
            return storeU64Arr(objs, true);
        }

        case HostFuncId::ClassFqn:
            storeStr(rt ? std::string_view(rt->fqn) : std::string_view{});
            return true;
        case HostFuncId::ClassNamespace:
            storeStr(rt ? std::string_view(rt->namespaceName) : std::string_view{});
            return true;
        case HostFuncId::TypeAccess:
            baseRegs[0] = enumVal(module.accessEnumGlobalBase, rt ? rt->access : 0u);
            return true;
        case HostFuncId::ClassGetFields: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t fi : rt->fieldIndices) ids.push_back(kTagField | (static_cast<uint64_t>(fi) + 1));
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassGetMethods: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t mi : rt->methodIndices) ids.push_back(kTagMethod | (static_cast<uint64_t>(mi) + 1));
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::TypeConstructors: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t ci : rt->constructorIndices) ids.push_back(kTagMethod | (static_cast<uint64_t>(ci) + 1));
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::TypeParents: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t pi : rt->parentTypeIndices) ids.push_back(pi);
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::TypeContracts: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t ci : rt->contractTypeIndices) ids.push_back(ci);
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassFieldCount:
            storeInt(rt ? static_cast<int64_t>(rt->fieldIndices.size()) : 0);
            return true;
        case HostFuncId::ClassMethodCount:
            storeInt(rt ? static_cast<int64_t>(rt->methodIndices.size()) : 0);
            return true;
        case HostFuncId::ClassHasField: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            bool found = false;
            if (rt) {
                for (const uint32_t fi : rt->fieldIndices) {
                    if (fi < module.reflectFields.size() && module.reflectFields[fi].name == sf.view()) {
                        found = true; break;
                    }
                }
            }
            storeBool(found);
            return true;
        }
        case HostFuncId::ClassHasMethod: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            bool found = false;
            if (rt) {
                for (const uint32_t mi : rt->methodIndices) {
                    if (mi < module.reflectMethods.size() && module.reflectMethods[mi].name == sf.view()) {
                        found = true; break;
                    }
                }
            }
            storeBool(found);
            return true;
        }
        case HostFuncId::TypeGetField: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            uint64_t res = 0u;
            if (rt) {
                for (const uint32_t fi : rt->fieldIndices) {
                    if (fi < module.reflectFields.size() && module.reflectFields[fi].name == sf.view()) {
                        res = kTagField | (static_cast<uint64_t>(fi) + 1);
                        break;
                    }
                }
            }
            baseRegs[0] = res;
            return true;
        }
        case HostFuncId::TypeGetMethod: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            uint64_t res = 0u;
            if (rt) {
                for (const uint32_t mi : rt->methodIndices) {
                    if (mi < module.reflectMethods.size() && module.reflectMethods[mi].name == sf.view()) {
                        res = kTagMethod | (static_cast<uint64_t>(mi) + 1);
                        break;
                    }
                }
            }
            baseRegs[0] = res;
            return true;
        }
        case HostFuncId::TypeGetMethods: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t mi : rt->methodIndices) {
                    if (mi < module.reflectMethods.size() && module.reflectMethods[mi].name == sf.view()) {
                        ids.push_back(kTagMethod | (static_cast<uint64_t>(mi) + 1));
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassIsFrame:     storeBool(rt && rt->isFrame); return true;
        case HostFuncId::ClassIsContract:  storeBool(rt && rt->isContract); return true;
        case HostFuncId::ClassIsEnum:      storeBool(rt && rt->isEnum); return true;
        case HostFuncId::ClassIsSealed:    storeBool(rt && rt->isSealed); return true;
        case HostFuncId::ClassIsAbstract:  storeBool(rt && rt->isAbstract); return true;
        case HostFuncId::ClassIsPacked:    storeBool(rt && rt->isPacked); return true;
        case HostFuncId::ClassIsLock:      storeBool(rt && rt->isLock); return true;
        case HostFuncId::ClassIsNoGc:      storeBool(rt && rt->isNoGc); return true;
        case HostFuncId::TypeIsPrimitive:  storeBool(rt && rt->isPrimitive); return true;
        case HostFuncId::TypeSizeOf:       storeInt(rt ? rt->sizeOfBytes : 0); return true;
        case HostFuncId::ClassAsClass:     baseRegs[0] = selfH; return true;

        case HostFuncId::ClassNullable: {
            if (!rt) { baseRegs[0] = 0u; return true; }
            if (rt->kind == 1) { baseRegs[0] = selfH; return true; }
            ir::ReflectTypeEntry e;
            e.name = rt->name + "?";
            e.fqn = e.name;
            e.kind = 1;
            e.innerTypeIdx = static_cast<uint32_t>(selfH);
            e.sizeOfBytes = rt->sizeOfBytes;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassArray: {
            if (!rt) { baseRegs[0] = 0u; return true; }
            ir::ReflectTypeEntry e;
            e.name = rt->name + "[]";
            e.fqn = e.name;
            e.kind = 2;
            e.innerTypeIdx = static_cast<uint32_t>(selfH);
            e.sizeOfBytes = 8;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassExceptional: {
            if (!rt) { baseRegs[0] = 0u; return true; }
            if (rt->kind == 3) { baseRegs[0] = selfH; return true; }
            ir::ReflectTypeEntry e;
            e.name = rt->name + "~";
            e.fqn = e.name;
            e.kind = 3;
            e.innerTypeIdx = static_cast<uint32_t>(selfH);
            e.sizeOfBytes = rt->sizeOfBytes + 8;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassExact: {
            if (!rt) { baseRegs[0] = 0u; return true; }
            if (rt->kind == 4) { baseRegs[0] = selfH; return true; }
            ir::ReflectTypeEntry e;
            e.name = "lock " + rt->name;
            e.fqn = e.name;
            e.kind = 4;
            e.innerTypeIdx = static_cast<uint32_t>(selfH);
            e.sizeOfBytes = rt->sizeOfBytes;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassOr: {
            const uint64_t otherH = argRegs[0];
            const auto* otherRt = getType(otherH);
            if (!rt || !otherRt) { baseRegs[0] = selfH; return true; }
            std::vector<uint32_t> elems;
            auto addElem = [&](uint32_t h) {
                if (std::find(elems.begin(), elems.end(), h) == elems.end()) elems.push_back(h);
            };
            if (rt->kind == 5) { for (uint32_t x : rt->elementTypeIndices) addElem(x); }
            else addElem(static_cast<uint32_t>(selfH));
            if (otherRt->kind == 5) { for (uint32_t x : otherRt->elementTypeIndices) addElem(x); }
            else addElem(static_cast<uint32_t>(otherH));
            std::sort(elems.begin(), elems.end());
            ir::ReflectTypeEntry e;
            for (size_t i = 0; i < elems.size(); ++i) {
                if (i > 0) e.name += " || ";
                if (const auto* er = getType(elems[i])) e.name += er->name;
            }
            e.fqn = e.name;
            e.kind = 5;
            e.elementTypeIndices = std::move(elems);
            e.sizeOfBytes = 16;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassAtPhase: {
            if (!rt) { baseRegs[0] = 0u; return true; }
            ArrayHeader* arr = reinterpret_cast<ArrayHeader*>(static_cast<uintptr_t>(argRegs[0]));
            std::vector<std::string> phNames;
            if (arr) {
                const uint64_t* data = heap_.arrayData(arr);
                for (size_t i = 0; i < arr->length; ++i) {
                    const StringFrame sf = StringFrame::loadFromSlots(data + i * ir::kStringSlots);
                    phNames.emplace_back(sf.view());
                }
            }
            ir::ReflectTypeEntry e;
            e.name = rt->name + "@";
            for (size_t i = 0; i < phNames.size(); ++i) {
                if (i > 0) e.name += "||";
                e.name += phNames[i];
            }
            e.fqn = e.name;
            e.kind = 8;
            e.innerTypeIdx = static_cast<uint32_t>(selfH);
            e.phaseNames = std::move(phNames);
            e.sizeOfBytes = rt->sizeOfBytes;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassIsNullable:    storeBool(rt && rt->kind == 1); return true;
        case HostFuncId::ClassIsArray:       storeBool(rt && rt->kind == 2); return true;
        case HostFuncId::ClassIsExceptional: storeBool(rt && rt->kind == 3); return true;
        case HostFuncId::ClassIsExact:       storeBool(rt && rt->kind == 4); return true;
        case HostFuncId::ClassIsUnion:       storeBool(rt && rt->kind == 5); return true;
        case HostFuncId::ClassIsTuple:       storeBool(rt && rt->kind == 6); return true;
        case HostFuncId::ClassIsPhased:      storeBool(rt && rt->kind == 8); return true;
        case HostFuncId::ClassInnerType:
            baseRegs[0] = (rt && rt->innerTypeIdx != 0) ? static_cast<uint64_t>(rt->innerTypeIdx) : 0u;
            return true;
        case HostFuncId::ClassElementTypes: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t ei : rt->elementTypeIndices) ids.push_back(ei);
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassEquals:
            storeBool(selfH == argRegs[0]);
            return true;
        case HostFuncId::TypesClassesWithMark: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            std::vector<uint64_t> ids;
            for (size_t i = 0; i < module.reflectTypes.size(); ++i) {
                const auto& t = module.reflectTypes[i];
                if (t.kind != 0 || t.isPrimitive) continue;
                for (const auto& m : t.marks) {
                    if ((mTypeH != 0 && m.markTypeIdx == mTypeH) || (!key.empty() && m.kebabName == key)) {
                        ids.push_back(static_cast<uint64_t>(i + 1));
                        break;
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::TypesForName: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            const std::string_view q = sf.view();
            uint64_t found = 0u;
            for (size_t i = 0; i < module.reflectTypes.size(); ++i) {
                if (module.reflectTypes[i].fqn == q) {
                    found = static_cast<uint64_t>(i + 1);
                    break;
                }
            }
            if (found == 0u) {
                for (size_t i = 0; i < module.reflectTypes.size(); ++i) {
                    if (module.reflectTypes[i].name == q) {
                        found = static_cast<uint64_t>(i + 1);
                        break;
                    }
                }
            }
            baseRegs[0] = found;
            return true;
        }
        case HostFuncId::ClassOfValue: {
            const uint64_t valH = baseRegs[0];
            const uint64_t fallbackH = baseRegs[1];
            uint64_t outH = fallbackH;
            if (valH != 0u) {
                if (const auto* hdr = asObjPtr(valH)) {
                    for (size_t i = 0; i < module.reflectTypes.size(); ++i) {
                        const auto& rtEntry = module.reflectTypes[i];
                        if (rtEntry.kind == 0 && !rtEntry.isPrimitive && rtEntry.classIdx == hdr->classIdx) {
                            outH = static_cast<uint64_t>(i + 1);
                            break;
                        }
                    }
                }
            }
            baseRegs[0] = outH;
            return true;
        }
        case HostFuncId::ClassFieldsWithMark: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t fi : rt->fieldIndices) {
                    if (fi >= module.reflectFields.size()) continue;
                    for (const auto& m : module.reflectFields[fi].marks) {
                        if ((mTypeH != 0 && m.markTypeIdx == mTypeH) || (!key.empty() && m.kebabName == key)) {
                            ids.push_back(kTagField | (static_cast<uint64_t>(fi) + 1));
                            break;
                        }
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassMethodsWithMark: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t mi : rt->methodIndices) {
                    if (mi >= module.reflectMethods.size()) continue;
                    for (const auto& m : module.reflectMethods[mi].marks) {
                        if ((mTypeH != 0 && m.markTypeIdx == mTypeH) || (!key.empty() && m.kebabName == key)) {
                            ids.push_back(kTagMethod | (static_cast<uint64_t>(mi) + 1));
                            break;
                        }
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassNewInstance: {
            if (!rt || rt->kind != 0 || rt->isPrimitive || rt->isContract || rt->isAbstract ||
                rt->isEnum || rt->isFrame || rt->classIdx == 0xFFFFu || rt->classIdx >= module.classes.size()) {
                baseRegs[0] = 0u;
                baseRegs[1] = 0xFFFFu;
                return true;
            }
            const auto& meta = module.classes[rt->classIdx];
            if (meta.zeroArgCtorFuncIdx == 0xFFFFu || meta.zeroArgCtorFuncIdx >= module.functions.size()) {
                baseRegs[0] = 0u;
                baseRegs[1] = 0xFFFFu;
                return true;
            }
            ObjectHeader* obj = heap_.allocObject(rt->classIdx, meta.totalSlots, HeapColor::Safe, &module);
            if (!obj) {
                outError = "OutOfMemoryError in Class.newInstance";
                return false;
            }
            baseRegs[0] = fromObjPtr(obj);
            baseRegs[1] = static_cast<uint64_t>(meta.zeroArgCtorFuncIdx);
            return true;
        }
        case HostFuncId::ClassNewPrototype: {
            if (!rt || (!rt->isContract && !rt->isAbstract) || rt->classIdx == 0xFFFFu || rt->classIdx >= module.classes.size()) {
                baseRegs[0] = 0u;
                return true;
            }
            ObjectHeader* handlerObj = asObjPtr(argRegs[0]);
            if (!handlerObj || handlerObj->classIdx >= module.classes.size()) {
                baseRegs[0] = 0u;
                return true;
            }
            uint16_t invokeFnIdx = 0xFFFFu;
            for (const auto& t : module.reflectTypes) {
                if (t.name == "PrototypeHandler" || t.fqn == "kinet.core.PrototypeHandler") {
                    for (uint32_t mi : t.methodIndices) {
                        if (mi < module.reflectMethods.size() && module.reflectMethods[mi].name == "invoke") {
                            const uint16_t invSlot = module.reflectMethods[mi].vtableSlot;
                            const auto& hvt = module.classes[handlerObj->classIdx].vtable;
                            if (invSlot < hvt.size()) {
                                invokeFnIdx = hvt[invSlot];
                            }
                            break;
                        }
                    }
                    break;
                }
            }
            if (invokeFnIdx == 0xFFFFu || invokeFnIdx >= module.functions.size()) {
                baseRegs[0] = 0u;
                return true;
            }
            const auto& meta = module.classes[rt->classIdx];
            ObjectHeader* protoObj = heap_.allocObject(rt->classIdx, meta.totalSlots, HeapColor::Safe, &module);
            if (!protoObj) {
                outError = "OutOfMemoryError in Class.newPrototype";
                return false;
            }
            const uint32_t rtIdx = static_cast<uint32_t>(baseRegs[0] & kReflectIdxMask);
            prototypeHandlers_[protoObj] = PrototypeEntry{handlerObj, rtIdx, invokeFnIdx};
            baseRegs[0] = fromObjPtr(protoObj);
            return true;
        }
        case HostFuncId::FieldGetValue: {
            const uint64_t targetH = argRegs[0];
            if (!rf || (!rf->isClassManage && targetH == 0u)) {
                baseRegs[0] = 0u;
                return true;
            }
            if (rf->isClassManage) {
                if (rf->slotOffset < globals_.size()) baseRegs[0] = globals_[rf->slotOffset];
                else baseRegs[0] = 0u;
                return true;
            }
            if (const auto* hdr = asObjPtr(targetH)) {
                const uint64_t* slots = reinterpret_cast<const uint64_t*>(hdr + 1);
                baseRegs[0] = slots[rf->slotOffset];
            } else {
                baseRegs[0] = 0u;
            }
            return true;
        }
        case HostFuncId::FieldSetValue: {
            const uint64_t targetH = argRegs[0];
            const uint64_t val = argRegs[1];
            if (!rf || (!rf->isClassManage && targetH == 0u)) {
                storeBool(false);
                return true;
            }
            if (rf->isClassManage) {
                if (rf->slotOffset < globals_.size()) {
                    globals_[rf->slotOffset] = val;
                    storeBool(true);
                } else {
                    storeBool(false);
                }
                return true;
            }
            if (auto* hdr = asObjPtr(targetH)) {
                uint64_t* slots = reinterpret_cast<uint64_t*>(hdr + 1);
                slots[rf->slotOffset] = val;
                storeBool(true);
            } else {
                storeBool(false);
            }
            return true;
        }
        case HostFuncId::FieldGetString: {
            const uint64_t targetH = argRegs[0];
            if (!rf || (!rf->isClassManage && targetH == 0u)) {
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(""));
                return true;
            }
            if (rf->isClassManage) {
                if (rf->slotOffset + 2 < globals_.size()) {
                    const StringFrame sf = StringFrame::loadFromSlots(&globals_[rf->slotOffset]);
                    StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(sf.view()));
                } else {
                    StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(""));
                }
                return true;
            }
            if (const auto* hdr = asObjPtr(targetH)) {
                const uint64_t* slots = reinterpret_cast<const uint64_t*>(hdr + 1);
                const StringFrame sf = StringFrame::loadFromSlots(slots + rf->slotOffset);
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(sf.view()));
            } else {
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(""));
            }
            return true;
        }
        case HostFuncId::FieldSetString: {
            const uint64_t targetH = argRegs[0];
            const StringFrame sf = StringFrame::loadFromSlots(argRegs + 1);
            const std::string valCopy(sf.view());
            if (!rf || (!rf->isClassManage && targetH == 0u)) {
                storeBool(false);
                return true;
            }
            if (rf->isClassManage) {
                if (rf->slotOffset + 2 < globals_.size()) {
                    StringFrame::loadFromSlots(&globals_[rf->slotOffset]).destroy();
                    StringFrame::storeToSlots(&globals_[rf->slotOffset], StringFrame::makeFromView(valCopy));
                    storeBool(true);
                } else {
                    storeBool(false);
                }
                return true;
            }
            if (auto* hdr = asObjPtr(targetH)) {
                uint64_t* slots = reinterpret_cast<uint64_t*>(hdr + 1);
                StringFrame::loadFromSlots(slots + rf->slotOffset).destroy();
                StringFrame::storeToSlots(slots + rf->slotOffset, StringFrame::makeFromView(valCopy));
                storeBool(true);
            } else {
                storeBool(false);
            }
            return true;
        }
        case HostFuncId::MethodNewInstance: {
            auto* argsArr = reinterpret_cast<ArrayHeader*>(asObjPtr(baseRegs[1]));
            const ir::ReflectTypeEntry* ownerRt = rm ? resolveReflectType(module, rm->ownerTypeIdx) : nullptr;
            if (!rm || !rm->isConstructor || rm->funcIdx >= module.functions.size() || !ownerRt) {
                baseRegs[0] = 0u;
                baseRegs[16] = 0xFFFFu;
                return true;
            }
            if (ownerRt->kind != 0 || ownerRt->isPrimitive || ownerRt->isContract || ownerRt->isAbstract ||
                ownerRt->isEnum || ownerRt->isFrame || ownerRt->classIdx == 0xFFFFu ||
                ownerRt->classIdx >= module.classes.size()) {
                baseRegs[0] = 0u;
                baseRegs[16] = 0xFFFFu;
                return true;
            }
            const uint32_t argc = argsArr ? static_cast<uint32_t>(argsArr->length) : 0u;
            if (argc != rm->paramIndices.size() || argc > 15u) {
                baseRegs[0] = 0u;
                baseRegs[16] = 0xFFFFu;
                return true;
            }
            const auto& meta = module.classes[ownerRt->classIdx];
            ObjectHeader* obj = heap_.allocObject(ownerRt->classIdx, meta.totalSlots, HeapColor::Safe, &module);
            if (!obj) {
                outError = "OutOfMemoryError in RuntimeMethod.newInstance";
                return false;
            }
            baseRegs[0] = fromObjPtr(obj);
            const uint64_t* arrData = argsArr ? heap_.arrayData(argsArr) : nullptr;
            for (uint32_t i = 0; i < argc; ++i) {
                baseRegs[1u + i] = arrData[i * argsArr->elemSlots];
            }
            baseRegs[16] = static_cast<uint64_t>(rm->funcIdx);
            return true;
        }
        case HostFuncId::MethodInvoke: {
            const uint64_t targetH = baseRegs[1];
            auto* argsArr = reinterpret_cast<ArrayHeader*>(asObjPtr(baseRegs[2]));
            if (!rm || rm->funcIdx == 0xFFFFu || rm->funcIdx >= module.functions.size()) {
                baseRegs[0] = 0u;
                baseRegs[16] = 0xFFFFu;
                return true;
            }
            const uint32_t argc = argsArr ? static_cast<uint32_t>(argsArr->length) : 0u;
            if (argc != rm->paramIndices.size() || argc > 15u) {
                baseRegs[0] = 0u;
                baseRegs[16] = 0xFFFFu;
                return true;
            }
            if (!rm->isClassManage && targetH == 0u) {
                baseRegs[0] = 0u;
                baseRegs[16] = 0xFFFFu;
                return true;
            }
            const uint64_t* arrData = argsArr ? heap_.arrayData(argsArr) : nullptr;
            if (rm->isClassManage) {
                for (uint32_t i = 0; i < argc; ++i) {
                    baseRegs[i] = arrData[i * argsArr->elemSlots];
                }
                if (argc == 0) baseRegs[0] = 0u;
            } else {
                baseRegs[0] = targetH;
                for (uint32_t i = 0; i < argc; ++i) {
                    baseRegs[1u + i] = arrData[i * argsArr->elemSlots];
                }
            }
            baseRegs[16] = static_cast<uint64_t>(rm->funcIdx);
            return true;
        }
        case HostFuncId::MethodInvokeStr: {
            const uint64_t targetH = baseRegs[1];
            const StringFrame argSf = StringFrame::loadFromSlots(baseRegs + 2);
            const std::string argCopy(argSf.view());
            if (!rm || rm->funcIdx == 0xFFFFu || rm->funcIdx >= module.functions.size() || rm->paramIndices.size() != 1u) {
                baseRegs[0] = 0u;
                baseRegs[16] = 0xFFFFu;
                return true;
            }
            if (!rm->isClassManage && targetH == 0u) {
                baseRegs[0] = 0u;
                baseRegs[16] = 0xFFFFu;
                return true;
            }
            if (rm->isClassManage) {
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(argCopy));
            } else {
                baseRegs[0] = targetH;
                StringFrame::storeToSlots(baseRegs + 1, StringFrame::makeFromView(argCopy));
            }
            baseRegs[16] = static_cast<uint64_t>(rm->funcIdx);
            return true;
        }
        case HostFuncId::Base64Encode:
        case HostFuncId::Base64UrlEncode: {
            const StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            const std::string res = crypto::base64Encode(sf.view(), static_cast<HostFuncId>(hostId) == HostFuncId::Base64UrlEncode);
            StringFrame::loadFromSlots(baseRegs).destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(res));
            return true;
        }
        case HostFuncId::Base64Decode:
        case HostFuncId::Base64UrlDecode: {
            const StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            const std::string res = crypto::base64Decode(sf.view());
            StringFrame::loadFromSlots(baseRegs).destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(res));
            return true;
        }
        case HostFuncId::CryptoSha1:
        case HostFuncId::CryptoSha1Base64:
        case HostFuncId::CryptoSha256:
        case HostFuncId::CryptoSha512: {
            const StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            std::string res;
            const auto hid = static_cast<HostFuncId>(hostId);
            if (hid == HostFuncId::CryptoSha1) res = crypto::sha1Hex(sf.view());
            else if (hid == HostFuncId::CryptoSha1Base64) res = crypto::sha1Base64(sf.view());
            else if (hid == HostFuncId::CryptoSha256) res = crypto::sha256Hex(sf.view());
            else res = crypto::sha512Hex(sf.view());
            StringFrame::loadFromSlots(baseRegs).destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(res));
            return true;
        }
        case HostFuncId::CryptoHmacSha256: {
            const StringFrame k = StringFrame::loadFromSlots(baseRegs);
            const StringFrame m = StringFrame::loadFromSlots(baseRegs + ir::kStringSlots);
            const std::string res = crypto::hmacSha256Hex(k.view(), m.view());
            StringFrame::loadFromSlots(baseRegs).destroy();
            StringFrame::loadFromSlots(baseRegs + ir::kStringSlots).destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(res));
            return true;
        }
        case HostFuncId::CryptoConstTimeEq: {
            const StringFrame a = StringFrame::loadFromSlots(baseRegs);
            const StringFrame b = StringFrame::loadFromSlots(baseRegs + ir::kStringSlots);
            const bool eq = crypto::constantTimeEquals(a.view(), b.view());
            StringFrame::loadFromSlots(baseRegs).destroy();
            StringFrame::loadFromSlots(baseRegs + ir::kStringSlots).destroy();
            baseRegs[0] = eq ? 1u : 0u;
            return true;
        }
        case HostFuncId::CryptoPbkdf2Sha256: {
            const StringFrame pw = StringFrame::loadFromSlots(baseRegs);
            const StringFrame salt = StringFrame::loadFromSlots(baseRegs + ir::kStringSlots);
            const uint32_t iters = static_cast<uint32_t>(std::max<int64_t>(1, asI64(baseRegs[2 * ir::kStringSlots])));
            const size_t dkLen = static_cast<size_t>(std::max<int64_t>(1, asI64(baseRegs[2 * ir::kStringSlots + 1])));
            const std::string res = crypto::pbkdf2Sha256Hex(pw.view(), salt.view(), iters, dkLen);
            StringFrame::loadFromSlots(baseRegs).destroy();
            StringFrame::loadFromSlots(baseRegs + ir::kStringSlots).destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(res));
            return true;
        }
        case HostFuncId::CryptoBcryptHash: {
            const StringFrame pw = StringFrame::loadFromSlots(baseRegs);
            const int cost = static_cast<int>(asI64(baseRegs[ir::kStringSlots]));
            const std::string res = crypto::bcryptHash(pw.view(), cost);
            StringFrame::loadFromSlots(baseRegs).destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(res));
            return true;
        }
        case HostFuncId::CryptoBcryptVerify: {
            const StringFrame pw = StringFrame::loadFromSlots(baseRegs);
            const StringFrame h = StringFrame::loadFromSlots(baseRegs + ir::kStringSlots);
            const bool ok = crypto::bcryptVerify(pw.view(), h.view());
            StringFrame::loadFromSlots(baseRegs).destroy();
            StringFrame::loadFromSlots(baseRegs + ir::kStringSlots).destroy();
            baseRegs[0] = ok ? 1u : 0u;
            return true;
        }
        case HostFuncId::CryptoRandomHex: {
            const size_t n = static_cast<size_t>(std::max<int64_t>(0, asI64(baseRegs[0])));
            const std::string res = crypto::randomHex(n);
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(res));
            return true;
        }
        case HostFuncId::PlatformQuery: {
            const int64_t q = asI64(baseRegs[0]);
            const auto host = core::TargetSpec::host();
            if (q == 3) {
                baseRegs[0] = static_cast<uint64_t>(host.pointerSizeBytes());
                return true;
            }
            std::string val;
            if (q == 0) val = std::string(host.osName());
            else if (q == 1) val = std::string(host.archName());
            else if (q == 2) val = std::string(host.llvmTriple());
            else if (q == 4) val = (host.os == core::TargetOS::Windows) ? "\\" : "/";
            else if (q == 5) val = (host.os == core::TargetOS::Windows) ? "\r\n" : "\n";
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(val));
            return true;
        }
        case HostFuncId::PlatformEnv: {
            const StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            const std::string nameCopy(sf.view());
            StringFrame::loadFromSlots(baseRegs).destroy();
            const std::string val = core::platform::envVar(nameCopy.c_str());
            if (val.empty()) {
                for (uint8_t si = 0; si < ir::kStringSlots; ++si) baseRegs[si] = 0;
            } else {
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(val));
            }
            return true;
        }
        case HostFuncId::RawPtrAlloc: {
            const size_t elemBytes = static_cast<size_t>(std::max<int64_t>(1, asI64(baseRegs[0])));
            const size_t count = static_cast<size_t>(std::max<int64_t>(0, asI64(baseRegs[1])));
            void* p = std::calloc(count == 0 ? 1 : count, elemBytes);
            baseRegs[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
            return true;
        }
        case HostFuncId::RawPtrFree: {
            void* p = reinterpret_cast<void*>(static_cast<uintptr_t>(selfH));
            std::free(p);
            return true;
        }
        case HostFuncId::RawPtrIsNull:
            storeBool(selfH == 0u);
            return true;
        case HostFuncId::RawPtrAddress:
            baseRegs[0] = selfH;
            return true;
        case HostFuncId::RawPtrOffset: {
            const intptr_t elemBytes = static_cast<intptr_t>(asI64(argRegs[0]));
            const intptr_t count = static_cast<intptr_t>(asI64(argRegs[1]));
            const uintptr_t addr = static_cast<uintptr_t>(selfH) + static_cast<uintptr_t>(count * elemBytes);
            baseRegs[0] = static_cast<uint64_t>(addr);
            return true;
        }
        case HostFuncId::RawPtrRead: {
            if (selfH == 0u) {
                outError = "NullPointerException on RawPointer.read";
                return false;
            }
            const uint8_t* p = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(selfH));
            switch (argRegs[0]) {
                case 0: { int8_t v = 0; std::memcpy(&v, p, 1); baseRegs[0] = fromI64(v); break; }
                case 1: { uint8_t v = 0; std::memcpy(&v, p, 1); baseRegs[0] = v; break; }
                case 2: { int16_t v = 0; std::memcpy(&v, p, 2); baseRegs[0] = fromI64(v); break; }
                case 3: { uint16_t v = 0; std::memcpy(&v, p, 2); baseRegs[0] = v; break; }
                case 4: { int32_t v = 0; std::memcpy(&v, p, 4); baseRegs[0] = fromI64(v); break; }
                case 5: { uint32_t v = 0; std::memcpy(&v, p, 4); baseRegs[0] = v; break; }
                case 6: { int64_t v = 0; std::memcpy(&v, p, 8); baseRegs[0] = fromI64(v); break; }
                case 7: { uint64_t v = 0; std::memcpy(&v, p, 8); baseRegs[0] = v; break; }
                case 8: { float f = 0.0f; std::memcpy(&f, p, 4); baseRegs[0] = fromF64(static_cast<double>(f)); break; }
                case 9: { double d = 0.0; std::memcpy(&d, p, 8); baseRegs[0] = fromF64(d); break; }
                case 10: { uint8_t v = 0; std::memcpy(&v, p, 1); baseRegs[0] = (v != 0) ? 1u : 0u; break; }
                default: baseRegs[0] = 0u; break;
            }
            return true;
        }
        case HostFuncId::RawPtrWrite: {
            if (selfH == 0u) {
                outError = "NullPointerException on RawPointer.write";
                return false;
            }
            uint8_t* p = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(selfH));
            const uint64_t val = argRegs[1];
            switch (argRegs[0]) {
                case 0: { const auto v = static_cast<int8_t>(asI64(val)); std::memcpy(p, &v, 1); break; }
                case 1: { const auto v = static_cast<uint8_t>(val); std::memcpy(p, &v, 1); break; }
                case 2: { const auto v = static_cast<int16_t>(asI64(val)); std::memcpy(p, &v, 2); break; }
                case 3: { const auto v = static_cast<uint16_t>(val); std::memcpy(p, &v, 2); break; }
                case 4: { const auto v = static_cast<int32_t>(asI64(val)); std::memcpy(p, &v, 4); break; }
                case 5: { const auto v = static_cast<uint32_t>(val); std::memcpy(p, &v, 4); break; }
                case 6: { const auto v = asI64(val); std::memcpy(p, &v, 8); break; }
                case 7: { std::memcpy(p, &val, 8); break; }
                case 8: { const auto f = static_cast<float>(asF64(val)); std::memcpy(p, &f, 4); break; }
                case 9: { const auto d = asF64(val); std::memcpy(p, &d, 8); break; }
                case 10: { const uint8_t b = (val != 0) ? 1u : 0u; std::memcpy(p, &b, 1); break; }
                default: break;
            }
            return true;
        }
        case HostFuncId::TypesTuple: {
            ArrayHeader* arr = reinterpret_cast<ArrayHeader*>(static_cast<uintptr_t>(argRegs[0]));
            std::vector<uint32_t> elems;
            std::string nm = "(";
            if (arr) {
                const uint64_t* data = heap_.arrayData(arr);
                for (size_t i = 0; i < arr->length; ++i) {
                    const uint32_t eh = static_cast<uint32_t>(data[i]);
                    elems.push_back(eh);
                    if (i > 0) nm += ", ";
                    if (const auto* er = getType(eh)) nm += er->name;
                }
            }
            nm += ")";
            ir::ReflectTypeEntry e;
            e.name = std::move(nm);
            e.fqn = e.name;
            e.kind = 6;
            e.elementTypeIndices = std::move(elems);
            e.sizeOfBytes = static_cast<int32_t>(e.elementTypeIndices.size()) * 8;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::TypesBit:
        case HostFuncId::TypesSbit: {
            const bool isSgn = (static_cast<HostFuncId>(hostId) == HostFuncId::TypesSbit);
            const uint8_t w = static_cast<uint8_t>(argRegs[0]);
            ir::ReflectTypeEntry e;
            e.name = (isSgn ? "sbit[" : "bit[") + std::to_string(w) + "]";
            e.fqn = e.name;
            e.kind = 7;
            e.bitWidth = w;
            e.isSigned = isSgn;
            e.sizeOfBytes = static_cast<int32_t>((w + 7u) / 8u);
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }

        case HostFuncId::FieldOwnerClassObj:
            baseRegs[0] = rf ? static_cast<uint64_t>(rf->ownerTypeIdx) : 0u;
            return true;
        case HostFuncId::FieldTypeObj:
            baseRegs[0] = rf ? static_cast<uint64_t>(rf->typeIdx) : 0u;
            return true;
        case HostFuncId::FieldTypeName:
            storeStr(rf ? std::string_view(rf->typeName) : std::string_view{});
            return true;
        case HostFuncId::FieldAccess:
            baseRegs[0] = enumVal(module.accessEnumGlobalBase, rf ? rf->access : 0u);
            return true;
        case HostFuncId::FieldMemoryColor:
            baseRegs[0] = enumVal(module.memoryColorEnumGlobalBase, rf ? rf->memoryColor : 1u);
            return true;
        case HostFuncId::FieldIsLock:         storeBool(rf && rf->isLock); return true;
        case HostFuncId::FieldIsEmbody:       storeBool(rf && rf->isEmbody); return true;
        case HostFuncId::FieldIsClassManage:  storeBool(rf && rf->isClassManage); return true;
        case HostFuncId::FieldIsChain:        storeBool(rf && rf->isChain); return true;
        case HostFuncId::FieldHasInitializer: storeBool(rf && rf->hasInitializer); return true;

        case HostFuncId::MethodOwnerClassObj:
            baseRegs[0] = rm ? static_cast<uint64_t>(rm->ownerTypeIdx) : 0u;
            return true;
        case HostFuncId::MethodReturnTypeObj:
            baseRegs[0] = rm ? static_cast<uint64_t>(rm->returnTypeIdx) : 0u;
            return true;
        case HostFuncId::MethodReturnTypeName:
            storeStr(rm ? std::string_view(rm->returnTypeName) : std::string_view{});
            return true;
        case HostFuncId::MethodAccess:
            baseRegs[0] = enumVal(module.accessEnumGlobalBase, rm ? rm->access : 0u);
            return true;
        case HostFuncId::MethodUnifier:
            storeStr(rm ? std::string_view(rm->unifier) : std::string_view{"0"});
            return true;
        case HostFuncId::MethodParamCount:
            storeInt(rm ? static_cast<int64_t>(rm->paramIndices.size()) : 0);
            return true;
        case HostFuncId::MethodGetParams: {
            std::vector<uint64_t> ids;
            if (rm) {
                for (const uint32_t pi : rm->paramIndices) ids.push_back(kTagParam | (static_cast<uint64_t>(pi) + 1));
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::MethodIsLock:        storeBool(rm && rm->isLock); return true;
        case HostFuncId::MethodIsEmbody:      storeBool(rm && rm->isEmbody); return true;
        case HostFuncId::MethodIsClassManage: storeBool(rm && rm->isClassManage); return true;
        case HostFuncId::MethodIsNoGc:        storeBool(rm && rm->isNoGc); return true;
        case HostFuncId::MethodIsAsync:       storeBool(rm && rm->isAsync); return true;
        case HostFuncId::MethodIsLazy:        storeBool(rm && rm->isLazy); return true;
        case HostFuncId::MethodIsConstructor: storeBool(rm && rm->isConstructor); return true;
        case HostFuncId::MethodIsDestructor:  storeBool(rm && rm->isDestructor); return true;

        case HostFuncId::ParamTypeObj:
            baseRegs[0] = rp ? static_cast<uint64_t>(rp->typeIdx) : 0u;
            return true;
        case HostFuncId::ParamTypeName:
            storeStr(rp ? std::string_view(rp->typeName) : std::string_view{});
            return true;
        case HostFuncId::ParamMemoryColor:
            baseRegs[0] = enumVal(module.memoryColorEnumGlobalBase, rp ? rp->memoryColor : 1u);
            return true;
        case HostFuncId::ParamIsLock:     storeBool(rp && rp->isLock); return true;
        case HostFuncId::ParamIsLink:     storeBool(rp && rp->isLink); return true;
        case HostFuncId::ParamIsProvided: storeBool(rp && rp->isProvided); return true;
        case HostFuncId::ParamHasDefault: storeBool(rp && rp->hasDefault); return true;

        case HostFuncId::OnceLockEnter: {
            const uint16_t slot = static_cast<uint16_t>(baseRegs[0]);
            std::unique_lock<std::mutex> lk(rt_->onceMutex);
            auto& entry = rt_->onceLocks[slot];
            if (!entry) entry = std::make_unique<ConcurrencyRuntime::OnceLockEntry>();
            auto* ptr = entry.get();
            ptr->cv.wait(lk, [&] { return !ptr->locked; });
            ptr->locked = true;
            return true;
        }
        case HostFuncId::OnceLockExit: {
            const uint16_t slot = static_cast<uint16_t>(baseRegs[0]);
            std::lock_guard<std::mutex> lk(rt_->onceMutex);
            if (auto it = rt_->onceLocks.find(slot); it != rt_->onceLocks.end() && it->second) {
                it->second->locked = false;
                it->second->cv.notify_one();
            }
            return true;
        }

        case HostFuncId::AtomicIntNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt"; return false; }
            std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                .store(asI64(baseRegs[1]), std::memory_order_release);
            return true;
        }
        case HostFuncId::AtomicIntGet: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt.get"; return false; }
            baseRegs[0] = fromI64(
                std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                    .load(std::memory_order_seq_cst));
            return true;
        }
        case HostFuncId::AtomicIntSet: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt.set"; return false; }
            std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                .store(asI64(baseRegs[1]), std::memory_order_seq_cst);
            return true;
        }
        case HostFuncId::AtomicIntAdd: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt.add"; return false; }
            const int64_t d = asI64(baseRegs[1]);
            const int64_t prev = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                .fetch_add(d, std::memory_order_seq_cst);
            baseRegs[0] = fromI64(prev + d);
            return true;
        }
        case HostFuncId::AtomicIntSub: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt.sub"; return false; }
            const int64_t d = asI64(baseRegs[1]);
            const int64_t prev = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                .fetch_sub(d, std::memory_order_seq_cst);
            baseRegs[0] = fromI64(prev - d);
            return true;
        }
        case HostFuncId::AtomicIntCas: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt.compareAndSet"; return false; }
            int64_t exp = asI64(baseRegs[1]);
            const bool ok = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                .compare_exchange_strong(exp, asI64(baseRegs[2]), std::memory_order_seq_cst);
            baseRegs[0] = ok ? 1u : 0u;
            return true;
        }

        case HostFuncId::AtomicBoolNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicBool"; return false; }
            std::atomic_ref<uint64_t>(heap_.objectSlots(obj)[0])
                .store(baseRegs[1] != 0 ? 1u : 0u, std::memory_order_release);
            return true;
        }

        case HostFuncId::FileNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File"; return false; }
            StringFrame sf = StringFrame::loadFromSlots(baseRegs + 1);
            std::string p(sf.view());
            sf.destroy();
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextIoId++;
            rt_->filePaths.emplace(id, std::move(p));
            heap_.objectSlots(obj)[0] = id;
            return true;
        }
        case HostFuncId::FileFree: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    rt_->filePaths.erase(id);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            return true;
        }
        case HostFuncId::FilePath: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.path"; return false; }
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            storeStr(p);
            return true;
        }
        case HostFuncId::FileExists: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.exists"; return false; }
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            std::error_code ec;
            storeBool(std::filesystem::exists(p, ec));
            return true;
        }
        case HostFuncId::FileSize: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.size"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            std::error_code ec;
            const auto sz = std::filesystem::file_size(p, ec);
            if (ec) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots,
                        (!ctx.arena.arenas.empty()) ? HeapColor::Arena : ((ctx.isWorker || (ctx.frameCount > 0 && ctx.frames[ctx.frameCount - 1].fn && ctx.frames[ctx.frameCount - 1].fn->isNoGc)) ? HeapColor::Owned : HeapColor::Safe), &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("File.size failed: " + p));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                baseRegs[0] = fromI64(static_cast<int64_t>(sz));
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileRemove: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.remove"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            std::error_code ec;
            const bool removed = std::filesystem::remove(p, ec);
            if (ec) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots,
                        (!ctx.arena.arenas.empty()) ? HeapColor::Arena : ((ctx.isWorker || (ctx.frameCount > 0 && ctx.frames[ctx.frameCount - 1].fn && ctx.frames[ctx.frameCount - 1].fn->isNoGc)) ? HeapColor::Owned : HeapColor::Safe), &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("File.remove failed: " + p));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                baseRegs[0] = removed ? 1u : 0u;
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileReadAll: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.readAll"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            std::ifstream ifs(p, std::ios::binary);
            if (!ifs) {
                std::memset(baseRegs, 0, ir::kStringSlots * sizeof(uint64_t));
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots,
                        (!ctx.arena.arenas.empty()) ? HeapColor::Arena : ((ctx.isWorker || (ctx.frameCount > 0 && ctx.frames[ctx.frameCount - 1].fn && ctx.frames[ctx.frameCount - 1].fn->isNoGc)) ? HeapColor::Owned : HeapColor::Safe), &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("Cannot open file for reading: " + p));
                baseRegs[ir::kStringSlots] = fromObjPtr(exObj);
            } else {
                std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(content));
                baseRegs[ir::kStringSlots] = 0u;
            }
            return true;
        }
        case HostFuncId::FileWrite:
        case HostFuncId::FileAppend: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.write"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            StringFrame dataSf = StringFrame::loadFromSlots(baseRegs + 2);
            const std::string data(dataSf.view());
            dataSf.destroy();
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            const auto mode = (static_cast<HostFuncId>(hostId) == HostFuncId::FileAppend)
                ? (std::ios::binary | std::ios::app)
                : (std::ios::binary | std::ios::trunc);
            std::ofstream ofs(p, mode);
            if (!ofs) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots,
                        (!ctx.arena.arenas.empty()) ? HeapColor::Arena : ((ctx.isWorker || (ctx.frameCount > 0 && ctx.frames[ctx.frameCount - 1].fn && ctx.frames[ctx.frameCount - 1].fn->isNoGc)) ? HeapColor::Owned : HeapColor::Safe), &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("Cannot open file for writing: " + p));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
                baseRegs[0] = ofs.good() ? 1u : 0u;
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileOpenReader: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.openReader"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const uint16_t rClsIdx = static_cast<uint16_t>(baseRegs[2]);
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            auto ifs = std::make_shared<std::ifstream>(p, std::ios::binary);
            if (!ifs->is_open()) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots,
                        (!ctx.arena.arenas.empty()) ? HeapColor::Arena : ((ctx.isWorker || (ctx.frameCount > 0 && ctx.frames[ctx.frameCount - 1].fn && ctx.frames[ctx.frameCount - 1].fn->isNoGc)) ? HeapColor::Owned : HeapColor::Safe), &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("Cannot open FileReader: " + p));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                ObjectHeader* rObj = (rClsIdx < module.classes.size())
                    ? heap_.allocObject(rClsIdx, module.classes[rClsIdx].totalSlots, HeapColor::Owned, &module) : nullptr;
                if (!rObj) { outError = "OutOfMemoryError in File.openReader"; return false; }
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t id = rt_->nextIoId++;
                rt_->fileReaders.emplace(id, std::move(ifs));
                heap_.objectSlots(rObj)[0] = id;
                baseRegs[0] = fromObjPtr(rObj);
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileOpenWriter: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.openWriter"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const uint16_t wClsIdx = static_cast<uint16_t>(baseRegs[2]);
            const bool isApp = (baseRegs[3] != 0);
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            auto ofs = std::make_shared<std::ofstream>(p, isApp ? (std::ios::binary | std::ios::app) : (std::ios::binary | std::ios::trunc));
            if (!ofs->is_open()) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots,
                        (!ctx.arena.arenas.empty()) ? HeapColor::Arena : ((ctx.isWorker || (ctx.frameCount > 0 && ctx.frames[ctx.frameCount - 1].fn && ctx.frames[ctx.frameCount - 1].fn->isNoGc)) ? HeapColor::Owned : HeapColor::Safe), &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("Cannot open FileWriter: " + p));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                ObjectHeader* wObj = (wClsIdx < module.classes.size())
                    ? heap_.allocObject(wClsIdx, module.classes[wClsIdx].totalSlots, HeapColor::Owned, &module) : nullptr;
                if (!wObj) { outError = "OutOfMemoryError in File.openWriter"; return false; }
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t id = rt_->nextIoId++;
                rt_->fileWriters.emplace(id, std::move(ofs));
                heap_.objectSlots(wObj)[0] = id;
                baseRegs[0] = fromObjPtr(wObj);
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileReaderRead:
        case HostFuncId::FileReaderReadAll: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in FileReader"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            constexpr size_t kMaxSingleRead = 64u * 1024u * 1024u;
            const size_t rawReq = (static_cast<HostFuncId>(hostId) == HostFuncId::FileReaderRead)
                ? static_cast<size_t>(std::max<int64_t>(0, asI64(baseRegs[2]))) : 0u;
            const size_t maxBytes = std::min(rawReq, kMaxSingleRead);
            std::shared_ptr<std::ifstream> reader;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                auto it = rt_->fileReaders.find(heap_.objectSlots(obj)[0]);
                if (it != rt_->fileReaders.end()) reader = it->second;
            }
            if (!reader || !reader->is_open()) {
                std::memset(baseRegs, 0, ir::kStringSlots * sizeof(uint64_t));
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots,
                        (!ctx.arena.arenas.empty()) ? HeapColor::Arena : ((ctx.isWorker || (ctx.frameCount > 0 && ctx.frames[ctx.frameCount - 1].fn && ctx.frames[ctx.frameCount - 1].fn->isNoGc)) ? HeapColor::Owned : HeapColor::Safe), &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("FileReader is closed"));
                baseRegs[ir::kStringSlots] = fromObjPtr(exObj);
            } else {
                std::string content;
                if (static_cast<HostFuncId>(hostId) == HostFuncId::FileReaderReadAll) {
                    content.assign(std::istreambuf_iterator<char>(*reader), std::istreambuf_iterator<char>());
                } else {
                    content.resize(maxBytes);
                    reader->read(content.data(), static_cast<std::streamsize>(maxBytes));
                    content.resize(static_cast<size_t>(reader->gcount()));
                }
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(content));
                baseRegs[ir::kStringSlots] = 0u;
            }
            return true;
        }
        case HostFuncId::FileReaderClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    rt_->fileReaders.erase(id);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            return true;
        }
        case HostFuncId::FileWriterWrite:
        case HostFuncId::FileWriterAppend: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in FileWriter"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            StringFrame dataSf = StringFrame::loadFromSlots(baseRegs + 2);
            const std::string data(dataSf.view());
            dataSf.destroy();
            std::shared_ptr<std::ofstream> writer;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                auto it = rt_->fileWriters.find(heap_.objectSlots(obj)[0]);
                if (it != rt_->fileWriters.end()) writer = it->second;
            }
            if (!writer || !writer->is_open()) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots,
                        (!ctx.arena.arenas.empty()) ? HeapColor::Arena : ((ctx.isWorker || (ctx.frameCount > 0 && ctx.frames[ctx.frameCount - 1].fn && ctx.frames[ctx.frameCount - 1].fn->isNoGc)) ? HeapColor::Owned : HeapColor::Safe), &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("FileWriter is closed"));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                writer->write(data.data(), static_cast<std::streamsize>(data.size()));
                baseRegs[0] = writer->good() ? 1u : 0u;
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileWriterFlush: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                std::shared_ptr<std::ofstream> writer;
                {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    if (auto it = rt_->fileWriters.find(heap_.objectSlots(obj)[0]); it != rt_->fileWriters.end()) writer = it->second;
                }
                if (writer) writer->flush();
            }
            return true;
        }
        case HostFuncId::FileWriterClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    rt_->fileWriters.erase(id);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            return true;
        }
        case HostFuncId::AtomicBoolGet: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicBool.get"; return false; }
            baseRegs[0] = std::atomic_ref<uint64_t>(heap_.objectSlots(obj)[0])
                .load(std::memory_order_seq_cst) != 0 ? 1u : 0u;
            return true;
        }
        case HostFuncId::AtomicBoolSet: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicBool.set"; return false; }
            std::atomic_ref<uint64_t>(heap_.objectSlots(obj)[0])
                .store(baseRegs[1] != 0 ? 1u : 0u, std::memory_order_seq_cst);
            return true;
        }
        case HostFuncId::AtomicBoolCas: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicBool.compareAndSet"; return false; }
            uint64_t exp = (baseRegs[1] != 0) ? 1u : 0u;
            const bool ok = std::atomic_ref<uint64_t>(heap_.objectSlots(obj)[0])
                .compare_exchange_strong(exp, baseRegs[2] != 0 ? 1u : 0u, std::memory_order_seq_cst);
            baseRegs[0] = ok ? 1u : 0u;
            return true;
        }

        case HostFuncId::SharedNew: {
            auto sb = std::make_shared<ConcurrencyRuntime::SharedBox>();
            sb->elemKind = static_cast<uint8_t>(baseRegs[0]);
            sb->elemSlots = static_cast<uint8_t>(baseRegs[1]);
            sb->data.resize(sb->elemSlots, 0u);
            if (sb->elemKind == 1 && sb->elemSlots >= ir::kStringSlots) {
                const StringFrame sf = StringFrame::loadFromSlots(baseRegs + 2);
                StringFrame::storeToSlots(sb->data.data(), sf.clone());
            } else {
                std::memcpy(sb->data.data(), baseRegs + 2, static_cast<size_t>(sb->elemSlots) * sizeof(uint64_t));
            }
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextHandle++;
            rt_->shareds.emplace(id, std::move(sb));
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::SharedClone:
        case HostFuncId::SharedRetain: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::SharedBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->shareds.find(id); it != rt_->shareds.end()) sb = it->second;
            }
            if (!sb) { outError = "NullPointerException in Shared<T>"; return false; }
            sb->refCount.fetch_add(1u, std::memory_order_relaxed);
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::SharedGet: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::SharedBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->shareds.find(id); it != rt_->shareds.end()) sb = it->second;
            }
            if (!sb) { outError = "NullPointerException in Shared<T>.get"; return false; }
            if (sb->elemKind == 1 && sb->elemSlots >= ir::kStringSlots) {
                const StringFrame sf = StringFrame::loadFromSlots(sb->data.data());
                StringFrame::storeToSlots(baseRegs, sf.clone());
            } else {
                std::memcpy(baseRegs, sb->data.data(), static_cast<size_t>(sb->elemSlots) * sizeof(uint64_t));
            }
            return true;
        }
        case HostFuncId::SharedRefCount: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::SharedBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->shareds.find(id); it != rt_->shareds.end()) sb = it->second;
            }
            baseRegs[0] = sb ? static_cast<uint64_t>(sb->refCount.load(std::memory_order_acquire)) : 0u;
            return true;
        }
        case HostFuncId::SharedFree: {
            const uint64_t id = baseRegs[0];
            if (id == 0) return true;
            std::shared_ptr<ConcurrencyRuntime::SharedBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->shareds.find(id); it != rt_->shareds.end()) {
                    sb = it->second;
                    if (sb->refCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                        rt_->shareds.erase(it);
                    } else {
                        sb.reset();
                    }
                }
            }
            if (sb) {
                ConcurrencyRuntime::destroyBoxPayload(sb->elemKind, sb->elemSlots, sb->data, heap_, module);
            }
            baseRegs[0] = 0;
            return true;
        }

        case HostFuncId::ChannelNew: {
            auto cb = std::make_shared<ConcurrencyRuntime::ChannelBox>();
            cb->elemKind = static_cast<uint8_t>(baseRegs[0]);
            cb->elemSlots = static_cast<uint8_t>(baseRegs[1]);
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextHandle++;
            rt_->channels.emplace(id, std::move(cb));
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::ChannelSend: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { outError = "NullPointerException in Channel.send"; return false; }
            std::vector<uint64_t> item(cb->elemSlots, 0u);
            if (cb->elemKind == 1 && cb->elemSlots >= ir::kStringSlots) {
                const StringFrame sf = StringFrame::loadFromSlots(baseRegs + 1);
                StringFrame::storeToSlots(item.data(), sf.clone());
            } else {
                std::memcpy(item.data(), baseRegs + 1, static_cast<size_t>(cb->elemSlots) * sizeof(uint64_t));
            }
            {
                std::lock_guard<std::mutex> clk(cb->mtx);
                if (cb->closed) {
                    ConcurrencyRuntime::destroyBoxPayload(cb->elemKind, cb->elemSlots, item, heap_, module);
                    outError = "ChannelClosedException: cannot send to closed channel";
                    return false;
                }
                cb->queue.push_back(std::move(item));
            }
            cb->cv.notify_one();
            return true;
        }
        case HostFuncId::ChannelReceive: {
            const uint64_t id = baseRegs[0];
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { outError = "NullPointerException in Channel.receive"; return false; }
            std::unique_lock<std::mutex> clk(cb->mtx);
            cb->cv.wait(clk, [&] { return !cb->queue.empty() || cb->closed; });
            if (!cb->queue.empty()) {
                auto item = std::move(cb->queue.front());
                cb->queue.pop_front();
                clk.unlock();
                std::memcpy(baseRegs, item.data(), static_cast<size_t>(cb->elemSlots) * sizeof(uint64_t));
                return true;
            }
            clk.unlock();
            if (outException && exClsIdx != 0xFFFFu && exClsIdx < module.classes.size()) {
                ObjectHeader* exObj = heap_.allocObject(
                    exClsIdx, module.classes[exClsIdx].totalSlots,
                    (!ctx.arena.arenas.empty()) ? HeapColor::Arena : ((ctx.isWorker || (ctx.frameCount > 0 && ctx.frames[ctx.frameCount - 1].fn && ctx.frames[ctx.frameCount - 1].fn->isNoGc)) ? HeapColor::Owned : HeapColor::Safe), &module);
                if (exObj && !module.classes[exClsIdx].stringFieldOffsets.empty()) {
                    const uint16_t msgOff = module.classes[exClsIdx].stringFieldOffsets[0];
                    StringFrame::storeToSlots(heap_.objectSlots(exObj) + msgOff,
                                              StringFrame::makeFromView("ChannelClosedException"));
                }
                *outException = exObj;
            }
            outError = "ChannelClosedException";
            return false;
        }
        case HostFuncId::ChannelTryReceive: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { outError = "NullPointerException in Channel.tryReceive"; return false; }
            std::lock_guard<std::mutex> clk(cb->mtx);
            if (!cb->queue.empty()) {
                auto item = std::move(cb->queue.front());
                cb->queue.pop_front();
                std::memcpy(baseRegs, item.data(), static_cast<size_t>(cb->elemSlots) * sizeof(uint64_t));
            } else {
                std::memset(baseRegs, 0, static_cast<size_t>(cb->elemSlots) * sizeof(uint64_t));
            }
            return true;
        }
        case HostFuncId::ChannelClose: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { outError = "NullPointerException in Channel.close"; return false; }
            {
                std::lock_guard<std::mutex> clk(cb->mtx);
                cb->closed = true;
            }
            cb->cv.notify_all();
            return true;
        }
        case HostFuncId::ChannelIsClosed: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { baseRegs[0] = 1u; return true; }
            std::lock_guard<std::mutex> clk(cb->mtx);
            baseRegs[0] = cb->closed ? 1u : 0u;
            return true;
        }
        case HostFuncId::ChannelSize: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { baseRegs[0] = 0u; return true; }
            std::lock_guard<std::mutex> clk(cb->mtx);
            baseRegs[0] = static_cast<uint64_t>(cb->queue.size());
            return true;
        }
        case HostFuncId::ChannelRetain: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (cb) cb->refCount.fetch_add(1u, std::memory_order_relaxed);
            return true;
        }
        case HostFuncId::ChannelFree: {
            const uint64_t id = baseRegs[0];
            if (id == 0) return true;
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) {
                    cb = it->second;
                    if (cb->refCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                        rt_->channels.erase(it);
                    } else {
                        cb.reset();
                    }
                }
            }
            if (cb) {
                std::lock_guard<std::mutex> clk(cb->mtx);
                while (!cb->queue.empty()) {
                    ConcurrencyRuntime::destroyBoxPayload(cb->elemKind, cb->elemSlots, cb->queue.front(), heap_, module);
                    cb->queue.pop_front();
                }
            }
            baseRegs[0] = 0;
            return true;
        }

        case HostFuncId::ThreadStart: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t runVslot = static_cast<uint16_t>(baseRegs[1]);
            if (!obj) { outError = "NullPointerException in Thread.start"; return false; }
            if (obj->classIdx >= module.classes.size()) { outError = "InvalidClassIndexError in Thread.start"; return false; }
            const auto& vt = module.classes[obj->classIdx].vtable;
            if (runVslot >= vt.size() || vt[runVslot] == 0xFFFFu || vt[runVslot] >= module.functions.size()) {
                outError = "AbstractMethodError: Thread.run not implemented";
                return false;
            }
            const uint16_t fnIdx = vt[runVslot];
            std::shared_ptr<ConcurrencyRuntime::ThreadBox> tb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                auto& slot = rt_->threads[obj];
                if (!slot) slot = std::make_shared<ConcurrencyRuntime::ThreadBox>();
                tb = slot;
            }
            if (tb->started.exchange(true, std::memory_order_acq_rel)) {
                outError = "IllegalStateException: Thread already started";
                return false;
            }
            tb->running.store(true, std::memory_order_release);
            heap_.setMultithreaded(true);
            tb->worker = std::thread([this, &module, fnIdx, obj, tb]() {
                ExecContext wCtx;
                wCtx.isWorker = true;
                wCtx.stack.assign(kWorkerStackSlots, 0u);
                wCtx.stack[0] = fromObjPtr(obj);
                wCtx.frames[wCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&wCtx);
                }
                (void)runLoop<false>(module, wCtx, activeConfig_, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &wCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                tb->workerEx = wCtx.thrownExceptionObj;
                tb->workerError = std::move(wCtx.error);
                tb->running.store(false, std::memory_order_release);
            });
            return true;
        }
        case HostFuncId::ThreadSpawnNoGc: {
            ObjectHeader* actionObj = asObjPtr(baseRegs[0]);
            const uint16_t actionRunVslot = static_cast<uint16_t>(baseRegs[1]);
            const bool ownsAction = (baseRegs[2] != 0);
            const uint16_t threadClsIdx = static_cast<uint16_t>(baseRegs[3]);
            if (!actionObj) { outError = "NullPointerException in Thread.spawnNoGc"; return false; }
            if (actionObj->classIdx >= module.classes.size()) { outError = "InvalidClassIndexError in Thread.spawnNoGc"; return false; }
            const auto& vt = module.classes[actionObj->classIdx].vtable;
            if (actionRunVslot >= vt.size() || vt[actionRunVslot] == 0xFFFFu || vt[actionRunVslot] >= module.functions.size()) {
                outError = "AbstractMethodError: Action.run not implemented";
                return false;
            }
            if (threadClsIdx >= module.classes.size()) { outError = "Invalid Thread class index"; return false; }
            const uint16_t fnIdx = vt[actionRunVslot];
            heap_.setMultithreaded(true);
            ObjectHeader* threadObj = heap_.allocObject(threadClsIdx, module.classes[threadClsIdx].totalSlots, HeapColor::Owned, &module);
            if (!threadObj) { outError = "OutOfMemoryError in Thread.spawnNoGc"; return false; }
            auto tb = std::make_shared<ConcurrencyRuntime::ThreadBox>();
            tb->actionObj = actionObj;
            tb->ownsAction = ownsAction;
            tb->started.store(true, std::memory_order_release);
            tb->running.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                rt_->threads.emplace(threadObj, tb);
            }
            tb->worker = std::thread([this, &module, fnIdx, actionObj, tb]() {
                ExecContext wCtx;
                wCtx.isWorker = true;
                wCtx.stack.assign(kWorkerStackSlots, 0u);
                wCtx.stack[0] = fromObjPtr(actionObj);
                wCtx.frames[wCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&wCtx);
                }
                (void)runLoop<false>(module, wCtx, activeConfig_, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &wCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                tb->workerEx = wCtx.thrownExceptionObj;
                tb->workerError = std::move(wCtx.error);
                tb->running.store(false, std::memory_order_release);
            });
            baseRegs[0] = fromObjPtr(threadObj);
            return true;
        }
        case HostFuncId::ThreadJoin: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) return true;
            std::shared_ptr<ConcurrencyRuntime::ThreadBox> tb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threads.find(obj); it != rt_->threads.end()) tb = it->second;
            }
            if (!tb) return true;
            std::lock_guard<std::mutex> jlk(tb->joinMtx);
            if (tb->worker.joinable()) tb->worker.join();
            tb->joined = true;
            return true;
        }
        case HostFuncId::ThreadIsRunning: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { baseRegs[0] = 0; return true; }
            std::shared_ptr<ConcurrencyRuntime::ThreadBox> tb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threads.find(obj); it != rt_->threads.end()) tb = it->second;
            }
            baseRegs[0] = (tb && tb->running.load(std::memory_order_acquire)) ? 1u : 0u;
            return true;
        }
        case HostFuncId::ThreadYield:
            std::this_thread::yield();
            return true;
        case HostFuncId::ThreadSleep: {
            const int64_t ms = asI64(baseRegs[1]);
            if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            return true;
        }
        case HostFuncId::ThreadFree: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) return true;
            std::shared_ptr<ConcurrencyRuntime::ThreadBox> tb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threads.find(obj); it != rt_->threads.end()) {
                    tb = std::move(it->second);
                    rt_->threads.erase(it);
                }
            }
            if (tb) {
                {
                    std::lock_guard<std::mutex> jlk(tb->joinMtx);
                    if (tb->worker.joinable()) tb->worker.join();
                    tb->joined = true;
                }
                if (tb->ownsAction && tb->actionObj &&
                    tb->actionObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                    (void)heap_.freeOwned(tb->actionObj, module);
                    tb->actionObj = nullptr;
                }
                if (tb->workerEx && tb->workerEx->color == static_cast<uint8_t>(HeapColor::Owned)) {
                    (void)heap_.freeOwned(tb->workerEx, module);
                    tb->workerEx = nullptr;
                }
            }
            return true;
        }

        case HostFuncId::TasksScopeRun: {
            ObjectHeader* actionObj = asObjPtr(baseRegs[1]);
            const uint16_t runVslot = static_cast<uint16_t>(baseRegs[2]);
            if (!actionObj) { outError = "NullPointerException in Tasks.scope"; return false; }
            if (actionObj->classIdx >= module.classes.size()) { outError = "InvalidClassIndexError in Tasks.scope"; return false; }
            const auto& vt = module.classes[actionObj->classIdx].vtable;
            if (runVslot >= vt.size() || vt[runVslot] == 0xFFFFu || vt[runVslot] >= module.functions.size()) {
                outError = "AbstractMethodError: TaskScopeAction.run not implemented";
                return false;
            }
            const uint16_t fnIdx = vt[runVslot];
            ConcurrencyRuntime::TaskScopeBox scopeBox;

            ExecContext sCtx;
            sCtx.isWorker = true;
            sCtx.stack.assign(kWorkerStackSlots, 0u);
            sCtx.stack[0] = fromObjPtr(actionObj);
            sCtx.stack[1] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&scopeBox));
            sCtx.frames[sCtx.frameCount++] = CallFrame{
                .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
            };
            {
                std::lock_guard<std::mutex> lk(activeCtxMutex_);
                activeCtxs_.push_back(&sCtx);
            }
            const bool scopeOk = runLoop<false>(module, sCtx, nullptr, activeOutput_);
            {
                std::lock_guard<std::mutex> lk(activeCtxMutex_);
                auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &sCtx);
                if (it != activeCtxs_.end()) activeCtxs_.erase(it);
            }

            for (auto& w : scopeBox.workers) {
                if (w.joinable()) w.join();
            }
            for (const auto& [aObj, owns] : scopeBox.ownedActions) {
                if (owns && aObj && aObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                    (void)heap_.freeOwned(aObj, module);
                }
            }
            if (!scopeOk) {
                if (sCtx.thrownExceptionObj) {
                    if (outException) *outException = sCtx.thrownExceptionObj;
                    outError = std::move(sCtx.error);
                    if (scopeBox.firstEx && scopeBox.firstEx->color == static_cast<uint8_t>(HeapColor::Owned)) {
                        (void)heap_.freeOwned(scopeBox.firstEx, module);
                    }
                    return false;
                }
                outError = std::move(sCtx.error);
                return false;
            }
            if (scopeBox.firstEx) {
                if (outException) *outException = scopeBox.firstEx;
                outError = std::move(scopeBox.firstError);
                return false;
            }
            if (!scopeBox.firstError.empty()) {
                outError = std::move(scopeBox.firstError);
                return false;
            }
            return true;
        }
        case HostFuncId::TaskScopeSpawn: {
            auto* scopeBox = reinterpret_cast<ConcurrencyRuntime::TaskScopeBox*>(static_cast<uintptr_t>(baseRegs[0]));
            ObjectHeader* actionObj = asObjPtr(baseRegs[1]);
            const uint16_t runVslot = static_cast<uint16_t>(baseRegs[2]);
            const bool ownsAction = (baseRegs[3] != 0);
            if (!scopeBox || !actionObj) { outError = "NullPointerException in TaskScope.spawn"; return false; }
            if (actionObj->classIdx >= module.classes.size()) { outError = "InvalidClassIndexError in TaskScope.spawn"; return false; }
            const auto& vt = module.classes[actionObj->classIdx].vtable;
            if (runVslot >= vt.size() || vt[runVslot] == 0xFFFFu || vt[runVslot] >= module.functions.size()) {
                outError = "AbstractMethodError: Action.run not implemented";
                return false;
            }
            const uint16_t fnIdx = vt[runVslot];
            heap_.setMultithreaded(true);
            std::lock_guard<std::mutex> slk(scopeBox->mtx);
            scopeBox->ownedActions.emplace_back(actionObj, ownsAction);
            scopeBox->workers.emplace_back([this, &module, fnIdx, actionObj, scopeBox]() {
                ExecContext wCtx;
                wCtx.isWorker = true;
                wCtx.stack.assign(kWorkerStackSlots, 0u);
                wCtx.stack[0] = fromObjPtr(actionObj);
                wCtx.frames[wCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&wCtx);
                }
                const bool wOk = runLoop<false>(module, wCtx, nullptr, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &wCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                if (!wOk) {
                    std::lock_guard<std::mutex> elk(scopeBox->mtx);
                    if (scopeBox->firstError.empty() && !scopeBox->firstEx) {
                        scopeBox->firstEx = wCtx.thrownExceptionObj;
                        scopeBox->firstError = std::move(wCtx.error);
                    } else if (wCtx.thrownExceptionObj &&
                               wCtx.thrownExceptionObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                        (void)heap_.freeOwned(wCtx.thrownExceptionObj, module);
                    }
                }
            });
            return true;
        }

        case HostFuncId::AsyncSpawn: {
            const uint16_t fnOrSlot = static_cast<uint16_t>(baseRegs[0]);
            const bool isVirtual = (baseRegs[1] != 0);
            const uint8_t elemKind = static_cast<uint8_t>(baseRegs[2]);
            const uint8_t elemSlots = static_cast<uint8_t>(baseRegs[3]);
            const uint8_t paramSlots = static_cast<uint8_t>(baseRegs[4]);
            uint16_t fnIdx = fnOrSlot;
            if (isVirtual) {
                ObjectHeader* obj = (paramSlots > 0) ? asObjPtr(baseRegs[5]) : nullptr;
                if (!obj) { outError = "NullPointerException in async call"; return false; }
                if (obj->classIdx >= module.classes.size()) { outError = "InvalidClassIndexError in async call"; return false; }
                const auto& vt = module.classes[obj->classIdx].vtable;
                if (fnOrSlot >= vt.size() || vt[fnOrSlot] == 0xFFFFu || vt[fnOrSlot] >= module.functions.size()) {
                    outError = "AbstractMethodError in async call";
                    return false;
                }
                fnIdx = vt[fnOrSlot];
            }
            if (fnIdx >= module.functions.size()) { outError = "Invalid async function index"; return false; }
            std::vector<uint64_t> initArgs(baseRegs + 5, baseRegs + 5 + paramSlots);
            auto ib = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            ib->elemKind = elemKind;
            ib->elemSlots = elemSlots;
            heap_.setMultithreaded(true);
            uint64_t id = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                id = rt_->nextHandle++;
                rt_->incomings.emplace(id, ib);
            }
            ib->worker = std::thread([this, &module, fnIdx, initArgs = std::move(initArgs), ib]() {
                ExecContext wCtx;
                wCtx.isWorker = true;
                wCtx.stack.assign(kWorkerStackSlots, 0u);
                const size_t copyCount = std::min(initArgs.size(), wCtx.stack.size());
                if (copyCount > 0) {
                    std::memcpy(wCtx.stack.data(), initArgs.data(), copyCount * sizeof(uint64_t));
                }
                wCtx.frames[wCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&wCtx);
                }
                const bool aOk = runLoop<false>(module, wCtx, nullptr, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &wCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                if (aOk) {
                    ib->completeWith(std::move(wCtx.returnSlots));
                } else {
                    ib->failWith(wCtx.thrownExceptionObj, std::move(wCtx.error));
                }
            });
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::AsyncSpawnOnPool: {
            // baseRegs[0] = ThreadPool object (null = default pool)
            // baseRegs[1] = fnOrSlot, [2] = isVirtual, [3] = elemKind, [4] = elemSlots, [5] = paramSlots, [6..] = args
            ObjectHeader* poolObj = asObjPtr(baseRegs[0]);
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> pool;
            if (poolObj && heap_.objectSlots(poolObj)[0] != 0) {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threadPools.find(heap_.objectSlots(poolObj)[0]); it != rt_->threadPools.end()) {
                    pool = it->second;
                }
            }
            if (!pool) pool = rt_->getOrCreateDefaultPool();
            const uint16_t fnOrSlot = static_cast<uint16_t>(baseRegs[1]);
            const bool isVirtual = (baseRegs[2] != 0);
            const uint8_t elemKind = static_cast<uint8_t>(baseRegs[3]);
            const uint8_t elemSlots = static_cast<uint8_t>(baseRegs[4]);
            const uint8_t paramSlots = static_cast<uint8_t>(baseRegs[5]);
            uint16_t fnIdx = fnOrSlot;
            if (isVirtual) {
                ObjectHeader* obj = (paramSlots > 0) ? asObjPtr(baseRegs[6]) : nullptr;
                if (!obj) { outError = "NullPointerException in async call"; return false; }
                if (obj->classIdx >= module.classes.size()) { outError = "InvalidClassIndexError in async call"; return false; }
                const auto& vt = module.classes[obj->classIdx].vtable;
                if (fnOrSlot >= vt.size() || vt[fnOrSlot] == 0xFFFFu || vt[fnOrSlot] >= module.functions.size()) {
                    outError = "AbstractMethodError in async call";
                    return false;
                }
                fnIdx = vt[fnOrSlot];
            }
            if (fnIdx >= module.functions.size()) { outError = "Invalid async function index"; return false; }
            std::vector<uint64_t> initArgs(baseRegs + 6, baseRegs + 6 + paramSlots);
            auto ib = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            ib->elemKind = elemKind;
            ib->elemSlots = elemSlots;
            heap_.setMultithreaded(true);
            uint64_t id = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                id = rt_->nextHandle++;
                rt_->incomings.emplace(id, ib);
            }
            if (!pool->submit([this, &module, fnIdx, initArgs = std::move(initArgs), ib]() {
                ExecContext wCtx;
                wCtx.isWorker = true;
                wCtx.stack.assign(kWorkerStackSlots, 0u);
                const size_t copyCount = std::min(initArgs.size(), wCtx.stack.size());
                if (copyCount > 0) {
                    std::memcpy(wCtx.stack.data(), initArgs.data(), copyCount * sizeof(uint64_t));
                }
                wCtx.frames[wCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&wCtx);
                }
                const bool aOk = runLoop<false>(module, wCtx, nullptr, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &wCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                if (aOk) {
                    ib->completeWith(std::move(wCtx.returnSlots));
                } else {
                    ib->failWith(wCtx.thrownExceptionObj, std::move(wCtx.error));
                }
            })) {
                ib->failWith(nullptr, "ThreadPool is shut down");
            }
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::IncomingNew: {
            const uint8_t elemKind = static_cast<uint8_t>(baseRegs[0]);
            const uint8_t elemSlots = static_cast<uint8_t>(baseRegs[1]);
            auto ib = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            ib->elemKind = elemKind;
            ib->elemSlots = elemSlots;
            uint64_t id = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                id = rt_->nextHandle++;
                rt_->incomings.emplace(id, ib);
            }
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::IncomingCompleted: {
            const uint8_t elemKind = static_cast<uint8_t>(baseRegs[0]);
            const uint8_t elemSlots = static_cast<uint8_t>(baseRegs[1]);
            auto ib = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            ib->elemKind = elemKind;
            ib->elemSlots = elemSlots;
            std::vector<uint64_t> slots(elemSlots, 0u);
            if (elemKind == 1 && elemSlots >= ir::kStringSlots) {
                const StringFrame sf = StringFrame::loadFromSlots(baseRegs + 2);
                StringFrame::storeToSlots(slots.data(), sf.clone());
            } else if (elemSlots > 0) {
                std::memcpy(slots.data(), baseRegs + 2, elemSlots * sizeof(uint64_t));
            }
            ib->completeWith(std::move(slots));
            uint64_t id = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                id = rt_->nextHandle++;
                rt_->incomings.emplace(id, ib);
            }
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::IncomingFailed: {
            const uint8_t elemKind = static_cast<uint8_t>(baseRegs[0]);
            const uint8_t elemSlots = static_cast<uint8_t>(baseRegs[1]);
            const StringFrame sf = StringFrame::loadFromSlots(baseRegs + 2);
            auto ib = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            ib->elemKind = elemKind;
            ib->elemSlots = elemSlots;
            ib->failWith(nullptr, std::string(sf.view()));
            uint64_t id = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                id = rt_->nextHandle++;
                rt_->incomings.emplace(id, ib);
            }
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::IncomingComplete: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            if (!ib) { outError = "NullPointerException in Incoming.complete"; return false; }
            std::vector<uint64_t> slots(ib->elemSlots, 0u);
            if (ib->elemKind == 1 && ib->elemSlots >= ir::kStringSlots) {
                const StringFrame sf = StringFrame::loadFromSlots(baseRegs + 1);
                StringFrame::storeToSlots(slots.data(), sf.clone());
            } else if (ib->elemSlots > 0) {
                std::memcpy(slots.data(), baseRegs + 1, ib->elemSlots * sizeof(uint64_t));
            }
            const bool transitioned = ib->completeWith(std::move(slots));
            baseRegs[0] = transitioned ? 1u : 0u;
            return true;
        }
        case HostFuncId::IncomingFail: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            if (!ib) { outError = "NullPointerException in Incoming.fail"; return false; }
            const StringFrame sf = StringFrame::loadFromSlots(baseRegs + 1);
            const bool transitioned = ib->failWith(nullptr, std::string(sf.view()));
            baseRegs[0] = transitioned ? 1u : 0u;
            return true;
        }
        case HostFuncId::IncomingWait: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            if (!ib) { outError = "NullPointerException in wait"; return false; }
            ib->waitForReady();
            if (ib->thrownEx) {
                if (outException) {
                    *outException = ib->thrownEx;
                    ib->thrownEx = nullptr;
                }
                outError = std::move(ib->error);
                return false;
            }
            if (!ib->error.empty()) {
                outError = ib->error;
                return false;
            }
            if (ib->elemKind == 1 && ib->resultSlots.size() >= ir::kStringSlots) {
                const StringFrame sf = StringFrame::loadFromSlots(ib->resultSlots.data());
                StringFrame::storeToSlots(baseRegs, sf.clone());
            } else if (!ib->resultSlots.empty()) {
                std::memcpy(baseRegs, ib->resultSlots.data(), ib->resultSlots.size() * sizeof(uint64_t));
            }
            return true;
        }
        case HostFuncId::IncomingIsReady: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            baseRegs[0] = (ib && ib->ready.load(std::memory_order_acquire)) ? 1u : 0u;
            return true;
        }
        case HostFuncId::IncomingIsFailed: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            if (ib && ib->ready.load(std::memory_order_acquire)) {
                baseRegs[0] = (ib->thrownEx != nullptr || !ib->error.empty()) ? 1u : 0u;
            } else {
                baseRegs[0] = 0u;
            }
            return true;
        }
        case HostFuncId::IncomingThen: {
            // baseRegs[0]=srcId, [1]=fnObj, [2]=vslot, [3]=outElemKind, [4]=outElemSlots, [5]=poolObj (optional 0)
            const uint64_t srcId = baseRegs[0];
            ObjectHeader* fnObj = asObjPtr(baseRegs[1]);
            const uint16_t vslot = static_cast<uint16_t>(baseRegs[2]);
            const uint8_t outKind = static_cast<uint8_t>(baseRegs[3]);
            const uint8_t outSlots = static_cast<uint8_t>(baseRegs[4]);
            ObjectHeader* poolObj = asObjPtr(baseRegs[5]);
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> src;
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> pool;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(srcId); it != rt_->incomings.end()) src = it->second;
                if (poolObj && poolObj->classIdx < module.classes.size() && heap_.objectSlots(poolObj)[0] != 0) {
                    if (auto pit = rt_->threadPools.find(heap_.objectSlots(poolObj)[0]); pit != rt_->threadPools.end()) {
                        pool = pit->second;
                    }
                }
            }
            if (!src || !fnObj) { outError = "NullPointerException in Incoming.then"; return false; }
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = outKind;
            outBox->elemSlots = outSlots;
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            auto task = [this, &module, src, outBox, fnObj, vslot]() {
                if (src->thrownEx || !src->error.empty()) {
                    outBox->failWith(src->thrownEx, src->error);
                    return;
                }
                if (fnObj->classIdx >= module.classes.size()) {
                    outBox->failWith(nullptr, "InvalidClassIndexError in Incoming.then");
                    return;
                }
                const auto& vt = module.classes[fnObj->classIdx].vtable;
                if (vslot >= vt.size() || vt[vslot] == 0xFFFFu || vt[vslot] >= module.functions.size()) {
                    outBox->failWith(nullptr, "AbstractMethodError in Incoming.then");
                    return;
                }
                const uint16_t fnIdx = vt[vslot];
                ExecContext cCtx;
                cCtx.isWorker = true;
                cCtx.stack.assign(kWorkerStackSlots, 0u);
                cCtx.stack[0] = fromObjPtr(fnObj);
                if (src->elemKind == 1 && src->resultSlots.size() >= ir::kStringSlots) {
                    const StringFrame sf = StringFrame::loadFromSlots(src->resultSlots.data());
                    StringFrame::storeToSlots(cCtx.stack.data() + 1, sf.clone());
                } else if (!src->resultSlots.empty()) {
                    std::memcpy(cCtx.stack.data() + 1, src->resultSlots.data(), src->resultSlots.size() * sizeof(uint64_t));
                }
                cCtx.frames[cCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&cCtx);
                }
                const bool ok = runLoop<false>(module, cCtx, nullptr, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &cCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                if (ok) {
                    outBox->completeWith(std::move(cCtx.returnSlots));
                } else {
                    outBox->failWith(cCtx.thrownExceptionObj, std::move(cCtx.error));
                }
            };
            src->onReady([pool, task = std::move(task)]() mutable {
                if (pool && pool->submit(task)) return;
                task();
            });
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::IncomingThenAccept: {
            // baseRegs[0]=srcId, [1]=consumerObj, [2]=vslot, [3]=poolObj (optional 0)
            const uint64_t srcId = baseRegs[0];
            ObjectHeader* fnObj = asObjPtr(baseRegs[1]);
            const uint16_t vslot = static_cast<uint16_t>(baseRegs[2]);
            ObjectHeader* poolObj = asObjPtr(baseRegs[3]);
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> src;
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> pool;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(srcId); it != rt_->incomings.end()) src = it->second;
                if (poolObj && poolObj->classIdx < module.classes.size() && heap_.objectSlots(poolObj)[0] != 0) {
                    if (auto pit = rt_->threadPools.find(heap_.objectSlots(poolObj)[0]); pit != rt_->threadPools.end()) {
                        pool = pit->second;
                    }
                }
            }
            if (!src || !fnObj) { outError = "NullPointerException in Incoming.thenAccept"; return false; }
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = 0;
            outBox->elemSlots = 0;
            heap_.setMultithreaded(true);
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            auto task = [this, &module, src, outBox, fnObj, vslot]() {
                if (src->thrownEx || !src->error.empty()) {
                    outBox->failWith(src->thrownEx, src->error);
                    return;
                }
                if (fnObj->classIdx >= module.classes.size()) {
                    outBox->failWith(nullptr, "InvalidClassIndexError in Incoming.thenAccept");
                    return;
                }
                const auto& vt = module.classes[fnObj->classIdx].vtable;
                if (vslot >= vt.size() || vt[vslot] == 0xFFFFu || vt[vslot] >= module.functions.size()) {
                    outBox->failWith(nullptr, "AbstractMethodError in Incoming.thenAccept");
                    return;
                }
                const uint16_t fnIdx = vt[vslot];
                ExecContext cCtx;
                cCtx.isWorker = true;
                cCtx.stack.assign(kWorkerStackSlots, 0u);
                cCtx.stack[0] = fromObjPtr(fnObj);
                if (src->elemKind == 1 && src->resultSlots.size() >= ir::kStringSlots) {
                    const StringFrame sf = StringFrame::loadFromSlots(src->resultSlots.data());
                    StringFrame::storeToSlots(cCtx.stack.data() + 1, sf.clone());
                } else if (!src->resultSlots.empty()) {
                    std::memcpy(cCtx.stack.data() + 1, src->resultSlots.data(), src->resultSlots.size() * sizeof(uint64_t));
                }
                cCtx.frames[cCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&cCtx);
                }
                const bool ok = runLoop<false>(module, cCtx, nullptr, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &cCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                if (ok) {
                    outBox->completeWith({});
                } else {
                    outBox->failWith(cCtx.thrownExceptionObj, std::move(cCtx.error));
                }
            };
            src->onReady([pool, task = std::move(task)]() mutable {
                if (pool && pool->submit(task)) return;
                task();
            });
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::IncomingCatchError: {
            // baseRegs[0]=srcId, [1]=handlerObj, [2]=vslot, [3]=poolObj (optional 0)
            const uint64_t srcId = baseRegs[0];
            ObjectHeader* fnObj = asObjPtr(baseRegs[1]);
            const uint16_t vslot = static_cast<uint16_t>(baseRegs[2]);
            ObjectHeader* poolObj = asObjPtr(baseRegs[3]);
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> src;
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> pool;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(srcId); it != rt_->incomings.end()) src = it->second;
                if (poolObj && poolObj->classIdx < module.classes.size() && heap_.objectSlots(poolObj)[0] != 0) {
                    if (auto pit = rt_->threadPools.find(heap_.objectSlots(poolObj)[0]); pit != rt_->threadPools.end()) {
                        pool = pit->second;
                    }
                }
            }
            if (!src || !fnObj) { outError = "NullPointerException in Incoming.catchError"; return false; }
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = src->elemKind;
            outBox->elemSlots = src->elemSlots;
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            auto task = [this, &module, src, outBox, fnObj, vslot]() {
                if (!src->thrownEx && src->error.empty()) {
                    if (src->elemKind == 1 && src->resultSlots.size() >= ir::kStringSlots) {
                        std::vector<uint64_t> copy(ir::kStringSlots, 0u);
                        const StringFrame sf = StringFrame::loadFromSlots(src->resultSlots.data());
                        StringFrame::storeToSlots(copy.data(), sf.clone());
                        outBox->completeWith(std::move(copy));
                    } else {
                        outBox->completeWith(src->resultSlots);
                    }
                    return;
                }
                if (fnObj->classIdx >= module.classes.size()) {
                    outBox->failWith(nullptr, "InvalidClassIndexError in Incoming.catchError");
                    return;
                }
                const auto& vt = module.classes[fnObj->classIdx].vtable;
                if (vslot >= vt.size() || vt[vslot] == 0xFFFFu || vt[vslot] >= module.functions.size()) {
                    outBox->failWith(nullptr, "AbstractMethodError in Incoming.catchError");
                    return;
                }
                const uint16_t fnIdx = vt[vslot];
                ExecContext cCtx;
                cCtx.isWorker = true;
                cCtx.stack.assign(kWorkerStackSlots, 0u);
                cCtx.stack[0] = fromObjPtr(fnObj);
                const std::string errMsg = src->error.empty() ? "AsyncException" : src->error;
                StringFrame::storeToSlots(cCtx.stack.data() + 1, StringFrame::makeFromView(errMsg));
                cCtx.frames[cCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&cCtx);
                }
                const bool ok = runLoop<false>(module, cCtx, nullptr, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &cCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                if (ok) {
                    outBox->completeWith(std::move(cCtx.returnSlots));
                } else {
                    outBox->failWith(cCtx.thrownExceptionObj, std::move(cCtx.error));
                }
            };
            src->onReady([pool, task = std::move(task)]() mutable {
                if (pool && pool->submit(task)) return;
                task();
            });
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::IncomingThenCompose: {
            // baseRegs[0]=srcId, [1]=fnObj, [2]=vslot, [3]=outElemKind, [4]=outElemSlots, [5]=poolObj (optional 0)
            const uint64_t srcId = baseRegs[0];
            ObjectHeader* fnObj = asObjPtr(baseRegs[1]);
            const uint16_t vslot = static_cast<uint16_t>(baseRegs[2]);
            const uint8_t outKind = static_cast<uint8_t>(baseRegs[3]);
            const uint8_t outSlots = static_cast<uint8_t>(baseRegs[4]);
            ObjectHeader* poolObj = asObjPtr(baseRegs[5]);
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> src;
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> pool;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(srcId); it != rt_->incomings.end()) src = it->second;
                if (poolObj && poolObj->classIdx < module.classes.size() && heap_.objectSlots(poolObj)[0] != 0) {
                    if (auto pit = rt_->threadPools.find(heap_.objectSlots(poolObj)[0]); pit != rt_->threadPools.end()) {
                        pool = pit->second;
                    }
                }
            }
            if (!src || !fnObj) { outError = "NullPointerException in Incoming.thenCompose"; return false; }
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = outKind;
            outBox->elemSlots = outSlots;
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            auto task = [this, &module, src, outBox, fnObj, vslot]() {
                if (src->thrownEx || !src->error.empty()) {
                    outBox->failWith(src->thrownEx, src->error);
                    return;
                }
                if (fnObj->classIdx >= module.classes.size()) {
                    outBox->failWith(nullptr, "InvalidClassIndexError in Incoming.thenCompose");
                    return;
                }
                const auto& vt = module.classes[fnObj->classIdx].vtable;
                if (vslot >= vt.size() || vt[vslot] == 0xFFFFu || vt[vslot] >= module.functions.size()) {
                    outBox->failWith(nullptr, "AbstractMethodError in Incoming.thenCompose");
                    return;
                }
                const uint16_t fnIdx = vt[vslot];
                ExecContext cCtx;
                cCtx.isWorker = true;
                cCtx.stack.assign(kWorkerStackSlots, 0u);
                cCtx.stack[0] = fromObjPtr(fnObj);
                if (src->elemKind == 1 && src->resultSlots.size() >= ir::kStringSlots) {
                    const StringFrame sf = StringFrame::loadFromSlots(src->resultSlots.data());
                    StringFrame::storeToSlots(cCtx.stack.data() + 1, sf.clone());
                } else if (!src->resultSlots.empty()) {
                    std::memcpy(cCtx.stack.data() + 1, src->resultSlots.data(), src->resultSlots.size() * sizeof(uint64_t));
                }
                cCtx.frames[cCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&cCtx);
                }
                const bool ok = runLoop<false>(module, cCtx, nullptr, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &cCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                if (!ok) {
                    outBox->failWith(cCtx.thrownExceptionObj, std::move(cCtx.error));
                    return;
                }
                const uint64_t innerId = cCtx.returnSlots.empty() ? 0 : cCtx.returnSlots[0];
                std::shared_ptr<ConcurrencyRuntime::IncomingBox> innerBox;
                {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    if (auto it = rt_->incomings.find(innerId); it != rt_->incomings.end()) innerBox = it->second;
                }
                if (!innerBox) {
                    outBox->failWith(nullptr, "NullPointerException in Incoming.thenCompose result");
                    return;
                }
                innerBox->onReady([innerBox, outBox]() {
                    if (innerBox->thrownEx || !innerBox->error.empty()) {
                        outBox->failWith(innerBox->thrownEx, innerBox->error);
                    } else if (innerBox->elemKind == 1 && innerBox->resultSlots.size() >= ir::kStringSlots) {
                        std::vector<uint64_t> copy(ir::kStringSlots, 0u);
                        const StringFrame sf = StringFrame::loadFromSlots(innerBox->resultSlots.data());
                        StringFrame::storeToSlots(copy.data(), sf.clone());
                        outBox->completeWith(std::move(copy));
                    } else {
                        outBox->completeWith(innerBox->resultSlots);
                    }
                });
            };
            src->onReady([pool, task = std::move(task)]() mutable {
                if (pool && pool->submit(task)) return;
                task();
            });
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::IncomingWaitTimeout: {
            // baseRegs[0]=id, [1]=timeoutMs
            const uint64_t id = baseRegs[0];
            const int64_t timeoutMs = static_cast<int64_t>(baseRegs[1]);
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            if (!ib) { outError = "NullPointerException in Incoming.waitTimeout"; return false; }
            if (!ib->ready.load(std::memory_order_acquire)) {
                std::unique_lock<std::mutex> lk(ib->mtx);
                const bool done = ib->cv.wait_for(
                    lk, std::chrono::milliseconds(std::max<int64_t>(0, timeoutMs)),
                    [&]() { return ib->ready.load(std::memory_order_acquire); });
                if (!done) {
                    outError = "TimeoutException in Incoming.waitTimeout";
                    return false;
                }
            }
            {
                std::lock_guard<std::mutex> jlk(ib->joinMtx);
                if (ib->worker.joinable()) ib->worker.join();
                ib->joined = true;
            }
            if (ib->thrownEx) {
                if (outException) {
                    *outException = ib->thrownEx;
                    ib->thrownEx = nullptr;
                }
                outError = std::move(ib->error);
                return false;
            }
            if (!ib->error.empty()) {
                outError = ib->error;
                return false;
            }
            if (ib->elemKind == 1 && ib->resultSlots.size() >= ir::kStringSlots) {
                const StringFrame sf = StringFrame::loadFromSlots(ib->resultSlots.data());
                StringFrame::storeToSlots(baseRegs, sf.clone());
            } else if (!ib->resultSlots.empty()) {
                std::memcpy(baseRegs, ib->resultSlots.data(), ib->resultSlots.size() * sizeof(uint64_t));
            }
            return true;
        }
        case HostFuncId::IncomingOrTimeout: {
            // baseRegs[0]=srcId, [1]=timeoutMs
            const uint64_t srcId = baseRegs[0];
            const int64_t timeoutMs = static_cast<int64_t>(baseRegs[1]);
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> src;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(srcId); it != rt_->incomings.end()) src = it->second;
            }
            if (!src) { outError = "NullPointerException in Incoming.orTimeout"; return false; }
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = src->elemKind;
            outBox->elemSlots = src->elemSlots;
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            src->onReady([src, outBox]() {
                if (src->thrownEx || !src->error.empty()) {
                    outBox->failWith(src->thrownEx, src->error);
                } else if (src->elemKind == 1 && src->resultSlots.size() >= ir::kStringSlots) {
                    std::vector<uint64_t> copy(ir::kStringSlots, 0u);
                    const StringFrame sf = StringFrame::loadFromSlots(src->resultSlots.data());
                    StringFrame::storeToSlots(copy.data(), sf.clone());
                    outBox->completeWith(std::move(copy));
                } else {
                    outBox->completeWith(src->resultSlots);
                }
            });
            if (!outBox->ready.load(std::memory_order_acquire)) {
                auto rtPtr = rt_.get();
                std::thread waiter([rtPtr, src, outBox, timeoutMs]() {
                    std::unique_lock<std::mutex> lk(src->mtx);
                    const bool done = src->cv.wait_for(
                        lk, std::chrono::milliseconds(std::max<int64_t>(0, timeoutMs)),
                        [&]() {
                            return src->ready.load(std::memory_order_acquire) ||
                                   outBox->ready.load(std::memory_order_acquire) ||
                                   rtPtr->shuttingDown.load(std::memory_order_acquire);
                        });
                    lk.unlock();
                    if (!done && !rtPtr->shuttingDown.load(std::memory_order_acquire)) {
                        outBox->failWith(nullptr, "TimeoutException in Incoming.orTimeout");
                    }
                });
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                rt_->timeoutWaiters.push_back(std::move(waiter));
            }
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::IncomingCancel: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            if (!ib) { baseRegs[0] = 0u; return true; }
            baseRegs[0] = ib->failWith(nullptr, "CancellationException", true) ? 1u : 0u;
            return true;
        }
        case HostFuncId::IncomingIsCancelled: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            bool c = false;
            if (ib) {
                std::lock_guard<std::mutex> lk(ib->mtx);
                c = ib->cancelled;
            }
            baseRegs[0] = c ? 1u : 0u;
            return true;
        }
        case HostFuncId::IncomingWhenComplete: {
            // baseRegs[0]=srcId, [1]=biConsumerObj, [2]=vslot, [3]=poolObj (optional 0)
            const uint64_t srcId = baseRegs[0];
            ObjectHeader* fnObj = asObjPtr(baseRegs[1]);
            const uint16_t vslot = static_cast<uint16_t>(baseRegs[2]);
            ObjectHeader* poolObj = asObjPtr(baseRegs[3]);
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> src;
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> pool;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(srcId); it != rt_->incomings.end()) src = it->second;
                if (poolObj && poolObj->classIdx < module.classes.size() && heap_.objectSlots(poolObj)[0] != 0) {
                    if (auto pit = rt_->threadPools.find(heap_.objectSlots(poolObj)[0]); pit != rt_->threadPools.end()) {
                        pool = pit->second;
                    }
                }
            }
            if (!src || !fnObj) { outError = "NullPointerException in Incoming.whenComplete"; return false; }
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = src->elemKind;
            outBox->elemSlots = src->elemSlots;
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            auto task = [this, &module, src, outBox, fnObj, vslot]() {
                const bool hasErr = (src->thrownEx != nullptr || !src->error.empty());
                if (fnObj->classIdx < module.classes.size()) {
                    const auto& vt = module.classes[fnObj->classIdx].vtable;
                    if (vslot < vt.size() && vt[vslot] != 0xFFFFu && vt[vslot] < module.functions.size()) {
                        const uint16_t fnIdx = vt[vslot];
                        ExecContext cCtx;
                        cCtx.isWorker = true;
                        cCtx.stack.assign(kWorkerStackSlots, 0u);
                        cCtx.stack[0] = fromObjPtr(fnObj);
                        const uint8_t valSlots = std::max<uint8_t>(1, src->elemSlots);
                        if (!hasErr) {
                            if (src->elemKind == 1 && src->resultSlots.size() >= ir::kStringSlots) {
                                const StringFrame sf = StringFrame::loadFromSlots(src->resultSlots.data());
                                StringFrame::storeToSlots(cCtx.stack.data() + 1, sf.clone());
                            } else if (!src->resultSlots.empty()) {
                                std::memcpy(cCtx.stack.data() + 1, src->resultSlots.data(), src->resultSlots.size() * sizeof(uint64_t));
                            }
                        } else if (src->elemKind == 1) {
                            StringFrame::storeToSlots(cCtx.stack.data() + 1, StringFrame::makeFromView(""));
                        }
                        const std::string errStr = hasErr ? (src->error.empty() ? "AsyncException" : src->error) : "";
                        StringFrame::storeToSlots(cCtx.stack.data() + 1 + valSlots, StringFrame::makeFromView(errStr));
                        cCtx.frames[cCtx.frameCount++] = CallFrame{
                            .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                        };
                        {
                            std::lock_guard<std::mutex> lk(activeCtxMutex_);
                            activeCtxs_.push_back(&cCtx);
                        }
                        (void)runLoop<false>(module, cCtx, nullptr, activeOutput_);
                        {
                            std::lock_guard<std::mutex> lk(activeCtxMutex_);
                            auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &cCtx);
                            if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                        }
                    }
                }
                if (hasErr) {
                    outBox->failWith(src->thrownEx, src->error);
                } else if (src->elemKind == 1 && src->resultSlots.size() >= ir::kStringSlots) {
                    std::vector<uint64_t> copy(ir::kStringSlots, 0u);
                    const StringFrame sf = StringFrame::loadFromSlots(src->resultSlots.data());
                    StringFrame::storeToSlots(copy.data(), sf.clone());
                    outBox->completeWith(std::move(copy));
                } else {
                    outBox->completeWith(src->resultSlots);
                }
            };
            src->onReady([pool, task = std::move(task)]() mutable {
                if (pool && pool->submit(task)) return;
                task();
            });
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::IncomingHandle: {
            // baseRegs[0]=srcId, [1]=biFnObj, [2]=vslot, [3]=outElemKind, [4]=outElemSlots, [5]=poolObj (optional 0)
            const uint64_t srcId = baseRegs[0];
            ObjectHeader* fnObj = asObjPtr(baseRegs[1]);
            const uint16_t vslot = static_cast<uint16_t>(baseRegs[2]);
            const uint8_t outKind = static_cast<uint8_t>(baseRegs[3]);
            const uint8_t outSlots = static_cast<uint8_t>(baseRegs[4]);
            ObjectHeader* poolObj = asObjPtr(baseRegs[5]);
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> src;
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> pool;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(srcId); it != rt_->incomings.end()) src = it->second;
                if (poolObj && poolObj->classIdx < module.classes.size() && heap_.objectSlots(poolObj)[0] != 0) {
                    if (auto pit = rt_->threadPools.find(heap_.objectSlots(poolObj)[0]); pit != rt_->threadPools.end()) {
                        pool = pit->second;
                    }
                }
            }
            if (!src || !fnObj) { outError = "NullPointerException in Incoming.handle"; return false; }
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = outKind;
            outBox->elemSlots = outSlots;
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            auto task = [this, &module, src, outBox, fnObj, vslot]() {
                if (fnObj->classIdx >= module.classes.size()) {
                    outBox->failWith(nullptr, "InvalidClassIndexError in Incoming.handle");
                    return;
                }
                const auto& vt = module.classes[fnObj->classIdx].vtable;
                if (vslot >= vt.size() || vt[vslot] == 0xFFFFu || vt[vslot] >= module.functions.size()) {
                    outBox->failWith(nullptr, "AbstractMethodError in Incoming.handle");
                    return;
                }
                const uint16_t fnIdx = vt[vslot];
                const bool hasErr = (src->thrownEx != nullptr || !src->error.empty());
                ExecContext cCtx;
                cCtx.isWorker = true;
                cCtx.stack.assign(kWorkerStackSlots, 0u);
                cCtx.stack[0] = fromObjPtr(fnObj);
                const uint8_t valSlots = std::max<uint8_t>(1, src->elemSlots);
                if (!hasErr) {
                    if (src->elemKind == 1 && src->resultSlots.size() >= ir::kStringSlots) {
                        const StringFrame sf = StringFrame::loadFromSlots(src->resultSlots.data());
                        StringFrame::storeToSlots(cCtx.stack.data() + 1, sf.clone());
                    } else if (!src->resultSlots.empty()) {
                        std::memcpy(cCtx.stack.data() + 1, src->resultSlots.data(), src->resultSlots.size() * sizeof(uint64_t));
                    }
                } else if (src->elemKind == 1) {
                    StringFrame::storeToSlots(cCtx.stack.data() + 1, StringFrame::makeFromView(""));
                }
                const std::string errStr = hasErr ? (src->error.empty() ? "AsyncException" : src->error) : "";
                StringFrame::storeToSlots(cCtx.stack.data() + 1 + valSlots, StringFrame::makeFromView(errStr));
                cCtx.frames[cCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&cCtx);
                }
                const bool ok = runLoop<false>(module, cCtx, nullptr, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &cCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                if (ok) {
                    outBox->completeWith(std::move(cCtx.returnSlots));
                } else {
                    outBox->failWith(cCtx.thrownExceptionObj, std::move(cCtx.error));
                }
            };
            src->onReady([pool, task = std::move(task)]() mutable {
                if (pool && pool->submit(task)) return;
                task();
            });
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::IncomingThenCombine: {
            // baseRegs[0]=srcId, [1]=otherId, [2]=biFnObj, [3]=vslot, [4]=outElemKind, [5]=outElemSlots, [6]=poolObj (optional 0)
            const uint64_t srcId = baseRegs[0];
            const uint64_t otherId = baseRegs[1];
            ObjectHeader* fnObj = asObjPtr(baseRegs[2]);
            const uint16_t vslot = static_cast<uint16_t>(baseRegs[3]);
            const uint8_t outKind = static_cast<uint8_t>(baseRegs[4]);
            const uint8_t outSlots = static_cast<uint8_t>(baseRegs[5]);
            ObjectHeader* poolObj = asObjPtr(baseRegs[6]);
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> src;
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> other;
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> pool;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(srcId); it != rt_->incomings.end()) src = it->second;
                if (auto it = rt_->incomings.find(otherId); it != rt_->incomings.end()) other = it->second;
                if (poolObj && poolObj->classIdx < module.classes.size() && heap_.objectSlots(poolObj)[0] != 0) {
                    if (auto pit = rt_->threadPools.find(heap_.objectSlots(poolObj)[0]); pit != rt_->threadPools.end()) {
                        pool = pit->second;
                    }
                }
            }
            if (!src || !other || !fnObj) { outError = "NullPointerException in Incoming.thenCombine"; return false; }
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = outKind;
            outBox->elemSlots = outSlots;
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            auto remaining = std::make_shared<std::atomic<int>>(2);
            auto finish = [this, &module, src, other, outBox, fnObj, vslot, pool, remaining]() {
                if (remaining->fetch_sub(1, std::memory_order_acq_rel) != 1) return;
                auto task = [this, &module, src, other, outBox, fnObj, vslot]() {
                    if (src->thrownEx || !src->error.empty()) {
                        outBox->failWith(src->thrownEx, src->error);
                        return;
                    }
                    if (other->thrownEx || !other->error.empty()) {
                        outBox->failWith(other->thrownEx, other->error);
                        return;
                    }
                    if (fnObj->classIdx >= module.classes.size()) {
                        outBox->failWith(nullptr, "InvalidClassIndexError in Incoming.thenCombine");
                        return;
                    }
                    const auto& vt = module.classes[fnObj->classIdx].vtable;
                    if (vslot >= vt.size() || vt[vslot] == 0xFFFFu || vt[vslot] >= module.functions.size()) {
                        outBox->failWith(nullptr, "AbstractMethodError in Incoming.thenCombine");
                        return;
                    }
                    const uint16_t fnIdx = vt[vslot];
                    ExecContext cCtx;
                    cCtx.isWorker = true;
                    cCtx.stack.assign(kWorkerStackSlots, 0u);
                    cCtx.stack[0] = fromObjPtr(fnObj);
                    const uint8_t sA = std::max<uint8_t>(1, src->elemSlots);
                    if (src->elemKind == 1 && src->resultSlots.size() >= ir::kStringSlots) {
                        const StringFrame sf = StringFrame::loadFromSlots(src->resultSlots.data());
                        StringFrame::storeToSlots(cCtx.stack.data() + 1, sf.clone());
                    } else if (!src->resultSlots.empty()) {
                        std::memcpy(cCtx.stack.data() + 1, src->resultSlots.data(), src->resultSlots.size() * sizeof(uint64_t));
                    }
                    if (other->elemKind == 1 && other->resultSlots.size() >= ir::kStringSlots) {
                        const StringFrame sf = StringFrame::loadFromSlots(other->resultSlots.data());
                        StringFrame::storeToSlots(cCtx.stack.data() + 1 + sA, sf.clone());
                    } else if (!other->resultSlots.empty()) {
                        std::memcpy(cCtx.stack.data() + 1 + sA, other->resultSlots.data(), other->resultSlots.size() * sizeof(uint64_t));
                    }
                    cCtx.frames[cCtx.frameCount++] = CallFrame{
                        .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                    };
                    {
                        std::lock_guard<std::mutex> lk(activeCtxMutex_);
                        activeCtxs_.push_back(&cCtx);
                    }
                    const bool ok = runLoop<false>(module, cCtx, nullptr, activeOutput_);
                    {
                        std::lock_guard<std::mutex> lk(activeCtxMutex_);
                        auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &cCtx);
                        if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                    }
                    if (ok) {
                        outBox->completeWith(std::move(cCtx.returnSlots));
                    } else {
                        outBox->failWith(cCtx.thrownExceptionObj, std::move(cCtx.error));
                    }
                };
                if (pool && pool->submit(task)) return;
                task();
            };
            src->onReady(finish);
            other->onReady(finish);
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::IncomingRunAsync: {
            // baseRegs[0]=actionObj, [1]=vslot, [2]=poolObj (optional 0), [3]=ownsAction (0/1)
            ObjectHeader* actionObj = asObjPtr(baseRegs[0]);
            const uint16_t vslot = static_cast<uint16_t>(baseRegs[1]);
            ObjectHeader* poolObj = asObjPtr(baseRegs[2]);
            const bool ownsAction = (baseRegs[3] != 0);
            if (!actionObj) { outError = "NullPointerException in Incoming.runAsync"; return false; }
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> pool;
            if (poolObj && poolObj->classIdx < module.classes.size() && heap_.objectSlots(poolObj)[0] != 0) {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threadPools.find(heap_.objectSlots(poolObj)[0]); it != rt_->threadPools.end()) {
                    pool = it->second;
                }
            }
            if (!pool) pool = rt_->getOrCreateDefaultPool();
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = 0;
            outBox->elemSlots = 0;
            heap_.setMultithreaded(true);
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            auto task = [this, &module, outBox, actionObj, vslot, ownsAction]() {
                if (actionObj->classIdx >= module.classes.size()) {
                    outBox->failWith(nullptr, "InvalidClassIndexError in Incoming.runAsync");
                    if (ownsAction && actionObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                        (void)heap_.freeOwned(actionObj, module);
                    }
                    return;
                }
                const auto& vt = module.classes[actionObj->classIdx].vtable;
                if (vslot >= vt.size() || vt[vslot] == 0xFFFFu || vt[vslot] >= module.functions.size()) {
                    outBox->failWith(nullptr, "AbstractMethodError in Incoming.runAsync");
                    if (ownsAction && actionObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                        (void)heap_.freeOwned(actionObj, module);
                    }
                    return;
                }
                const uint16_t fnIdx = vt[vslot];
                ExecContext cCtx;
                cCtx.isWorker = true;
                cCtx.stack.assign(kWorkerStackSlots, 0u);
                cCtx.stack[0] = fromObjPtr(actionObj);
                cCtx.frames[cCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&cCtx);
                }
                const bool ok = runLoop<false>(module, cCtx, nullptr, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &cCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                if (ownsAction && actionObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                    (void)heap_.freeOwned(actionObj, module);
                }
                if (ok) {
                    outBox->completeWith({});
                } else {
                    outBox->failWith(cCtx.thrownExceptionObj, std::move(cCtx.error));
                }
            };
            if (!pool->submit(std::move(task))) {
                if (ownsAction && actionObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                    (void)heap_.freeOwned(actionObj, module);
                }
                outBox->failWith(nullptr, "RejectedExecutionException: ThreadPool is shutdown");
            }
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::IncomingAllOf: {
            // baseRegs[0]=count, baseRegs[1..count]=incomingIds
            const size_t count = static_cast<size_t>(baseRegs[0]);
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = 0;
            outBox->elemSlots = 0;
            heap_.setMultithreaded(true);
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            if (count == 0) {
                outBox->completeWith({});
                baseRegs[0] = outId;
                return true;
            }
            std::vector<std::shared_ptr<ConcurrencyRuntime::IncomingBox>> list;
            list.reserve(count);
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                for (size_t i = 0; i < count; ++i) {
                    if (auto it = rt_->incomings.find(baseRegs[1 + i]); it != rt_->incomings.end()) {
                        list.push_back(it->second);
                    }
                }
            }
            if (list.empty()) {
                outBox->completeWith({});
                baseRegs[0] = outId;
                return true;
            }
            auto remaining = std::make_shared<std::atomic<size_t>>(list.size());
            for (auto& src : list) {
                src->onReady([src, outBox, remaining]() {
                    if (src->thrownEx || !src->error.empty()) {
                        outBox->failWith(src->thrownEx, src->error);
                        return;
                    }
                    if (remaining->fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        outBox->completeWith({});
                    }
                });
            }
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::IncomingAnyOf: {
            // baseRegs[0]=elemKind, [1]=elemSlots, [2]=count, [3..3+count-1]=incomingIds
            const uint8_t elemKind = static_cast<uint8_t>(baseRegs[0]);
            const uint8_t elemSlots = static_cast<uint8_t>(baseRegs[1]);
            const size_t count = static_cast<size_t>(baseRegs[2]);
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = elemKind;
            outBox->elemSlots = elemSlots;
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            std::vector<std::shared_ptr<ConcurrencyRuntime::IncomingBox>> list;
            list.reserve(count);
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                for (size_t i = 0; i < count; ++i) {
                    if (auto it = rt_->incomings.find(baseRegs[3 + i]); it != rt_->incomings.end()) {
                        list.push_back(it->second);
                    }
                }
            }
            if (list.empty()) {
                outBox->failWith(nullptr, "Incoming.anyOf called with no tasks");
                baseRegs[0] = outId;
                return true;
            }
            for (auto& src : list) {
                src->onReady([src, outBox]() {
                    if (src->thrownEx || !src->error.empty()) {
                        outBox->failWith(src->thrownEx, src->error);
                    } else if (src->elemKind == 1 && src->resultSlots.size() >= ir::kStringSlots) {
                        std::vector<uint64_t> copy(ir::kStringSlots, 0u);
                        const StringFrame sf = StringFrame::loadFromSlots(src->resultSlots.data());
                        StringFrame::storeToSlots(copy.data(), sf.clone());
                        outBox->completeWith(std::move(copy));
                    } else {
                        outBox->completeWith(src->resultSlots);
                    }
                });
            }
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::IncomingSupplyAsync: {
            // baseRegs[0]=supplierObj, [1]=vslot, [2]=poolObj(0=default), [3]=outKind, [4]=outSlots
            ObjectHeader* fnObj = asObjPtr(baseRegs[0]);
            const uint16_t vslot = static_cast<uint16_t>(baseRegs[1]);
            ObjectHeader* poolObj = asObjPtr(baseRegs[2]);
            const uint8_t outKind = static_cast<uint8_t>(baseRegs[3]);
            const uint8_t outSlots = static_cast<uint8_t>(baseRegs[4]);
            if (!fnObj) { outError = "NullPointerException in Incoming.supplyAsync"; return false; }
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> pool;
            if (poolObj && heap_.objectSlots(poolObj)[0] != 0) {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threadPools.find(heap_.objectSlots(poolObj)[0]); it != rt_->threadPools.end()) {
                    pool = it->second;
                }
            }
            if (!pool) pool = rt_->getOrCreateDefaultPool();
            auto outBox = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            outBox->elemKind = outKind;
            outBox->elemSlots = outSlots;
            heap_.setMultithreaded(true);
            uint64_t outId = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                outId = rt_->nextHandle++;
                rt_->incomings.emplace(outId, outBox);
            }
            if (!pool->submit([this, &module, fnObj, vslot, outBox]() {
                if (fnObj->classIdx >= module.classes.size()) {
                    outBox->failWith(nullptr, "InvalidClassIndexError in Incoming.supplyAsync");
                    return;
                }
                const auto& vt = module.classes[fnObj->classIdx].vtable;
                if (vslot >= vt.size() || vt[vslot] == 0xFFFFu || vt[vslot] >= module.functions.size()) {
                    outBox->failWith(nullptr, "AbstractMethodError in Incoming.supplyAsync");
                    return;
                }
                const uint16_t fnIdx = vt[vslot];
                ExecContext wCtx;
                wCtx.isWorker = true;
                wCtx.stack.assign(kWorkerStackSlots, 0u);
                wCtx.stack[0] = fromObjPtr(fnObj);
                wCtx.frames[wCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&wCtx);
                }
                const bool ok = runLoop<false>(module, wCtx, nullptr, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &wCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                if (ok) {
                    outBox->completeWith(std::move(wCtx.returnSlots));
                } else {
                    outBox->failWith(wCtx.thrownExceptionObj, std::move(wCtx.error));
                }
            })) {
                outBox->failWith(nullptr, "ThreadPool is shut down");
            }
            baseRegs[0] = outId;
            return true;
        }
        case HostFuncId::ThreadPoolNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in ThreadPool"; return false; }
            const int64_t sz = std::max<int64_t>(1, asI64(baseRegs[1]));
            auto tp = std::make_shared<ConcurrencyRuntime::ThreadPoolBox>(static_cast<size_t>(sz));
            heap_.setMultithreaded(true);
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextHandle++;
            rt_->threadPools.emplace(id, std::move(tp));
            heap_.objectSlots(obj)[0] = id;
            return true;
        }
        case HostFuncId::ThreadPoolSubmit: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            ObjectHeader* actionObj = asObjPtr(baseRegs[1]);
            const uint16_t runVslot = static_cast<uint16_t>(baseRegs[2]);
            const bool ownsAction = (baseRegs[3] != 0);
            if (!obj || !actionObj) { outError = "NullPointerException in ThreadPool.submit"; return false; }
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> tp;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threadPools.find(heap_.objectSlots(obj)[0]); it != rt_->threadPools.end()) {
                    tp = it->second;
                }
            }
            if (!tp) { outError = "ThreadPool is shut down"; return false; }
            if (actionObj->classIdx >= module.classes.size()) {
                outError = "InvalidClassIndexError in ThreadPool.submit"; return false;
            }
            const auto& vt = module.classes[actionObj->classIdx].vtable;
            if (runVslot >= vt.size() || vt[runVslot] == 0xFFFFu || vt[runVslot] >= module.functions.size()) {
                outError = "AbstractMethodError: Action.run not implemented"; return false;
            }
            const uint16_t fnIdx = vt[runVslot];
            tp->submit([this, &module, actionObj, fnIdx, ownsAction]() {
                ExecContext wCtx;
                wCtx.isWorker = true;
                wCtx.stack.assign(kWorkerStackSlots, 0u);
                wCtx.stack[0] = fromObjPtr(actionObj);
                wCtx.frames[wCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    activeCtxs_.push_back(&wCtx);
                }
                (void)runLoop<false>(module, wCtx, nullptr, activeOutput_);
                {
                    std::lock_guard<std::mutex> lk(activeCtxMutex_);
                    auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), &wCtx);
                    if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                }
                if (ownsAction && actionObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                    (void)heap_.freeOwned(actionObj, module);
                }
            });
            return true;
        }
        case HostFuncId::ThreadPoolShutdown: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) return true;
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> tp;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threadPools.find(heap_.objectSlots(obj)[0]); it != rt_->threadPools.end()) {
                    tp = std::move(it->second);
                    rt_->threadPools.erase(it);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            if (tp) tp->shutdown();
            return true;
        }
        case HostFuncId::ThreadPoolSize: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { baseRegs[0] = 0; return true; }
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            if (auto it = rt_->threadPools.find(heap_.objectSlots(obj)[0]); it != rt_->threadPools.end()) {
                baseRegs[0] = static_cast<uint64_t>(it->second->numThreads);
            } else {
                baseRegs[0] = 0;
            }
            return true;
        }
        case HostFuncId::ThreadPoolFree: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) return true;
            std::shared_ptr<ConcurrencyRuntime::ThreadPoolBox> tp;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threadPools.find(heap_.objectSlots(obj)[0]); it != rt_->threadPools.end()) {
                    tp = std::move(it->second);
                    rt_->threadPools.erase(it);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            if (tp) tp->shutdown();
            return true;
        }
        case HostFuncId::IncomingRetain: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            if (ib) ib->refCount.fetch_add(1u, std::memory_order_relaxed);
            return true;
        }
        case HostFuncId::IncomingFree: {
            const uint64_t id = baseRegs[0];
            if (id == 0) return true;
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) {
                    ib = it->second;
                    if (ib->refCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                        rt_->incomings.erase(it);
                    } else {
                        ib.reset();
                    }
                }
            }
            if (ib) {
                {
                    std::lock_guard<std::mutex> jlk(ib->joinMtx);
                    if (ib->worker.joinable()) ib->worker.join();
                    ib->joined = true;
                }
                ConcurrencyRuntime::destroyBoxPayload(ib->elemKind, ib->elemSlots, ib->resultSlots, heap_, module);
                if (ib->thrownEx && ib->thrownEx->color == static_cast<uint8_t>(HeapColor::Owned)) {
                    (void)heap_.freeOwned(ib->thrownEx, module);
                    ib->thrownEx = nullptr;
                }
            }
            baseRegs[0] = 0;
            return true;
        }

        case HostFuncId::HttpClientNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpClient"; return false; }
            const int timeoutMs = static_cast<int>(asI64(baseRegs[1]));
            auto cli = std::make_shared<http::HttpClientState>(timeoutMs);
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextIoId++;
            rt_->httpClients.emplace(id, std::move(cli));
            heap_.objectSlots(obj)[0] = id;
            return true;
        }
        case HostFuncId::HttpClientClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::shared_ptr<http::HttpClientState> cli;
                    {
                        std::lock_guard<std::mutex> lk(rt_->regMutex);
                        if (auto it = rt_->httpClients.find(id); it != rt_->httpClients.end()) {
                            cli = std::move(it->second);
                            rt_->httpClients.erase(it);
                        }
                        heap_.objectSlots(obj)[0] = 0;
                    }
                    if (cli) cli->closeAll();
                }
            }
            return true;
        }
        case HostFuncId::HttpClientRequest: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpClient.request"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const uint16_t respClsIdx = static_cast<uint16_t>(baseRegs[2]);
            StringFrame mSf = StringFrame::loadFromSlots(baseRegs + 3);
            StringFrame uSf = StringFrame::loadFromSlots(baseRegs + 3 + ir::kStringSlots);
            StringFrame bSf = StringFrame::loadFromSlots(baseRegs + 3 + 2 * ir::kStringSlots);
            StringFrame ctSf = StringFrame::loadFromSlots(baseRegs + 3 + 3 * ir::kStringSlots);
            const std::string method(mSf.view());
            const std::string url(uSf.view());
            const std::string body(bSf.view());
            const std::string contentType(ctSf.view());
            mSf.destroy();
            uSf.destroy();
            bSf.destroy();
            ctSf.destroy();

            std::shared_ptr<http::HttpClientState> cli;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (auto it = rt_->httpClients.find(id); it != rt_->httpClients.end()) cli = it->second;
            }
            auto makeHttpEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView(msg));
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            if (!cli) {
                makeHttpEx("HttpClient is closed");
                return true;
            }
            http::HttpResponseData respData;
            std::string err;
            if (!cli->performRequest(method, url, body, contentType, respData, err)) {
                makeHttpEx(err);
                return true;
            }
            if (respClsIdx == 0xFFFFu || respClsIdx >= module.classes.size()) {
                outError = "Invalid HttpResponse class index";
                return false;
            }
            ObjectHeader* rObj = heap_.allocObject(respClsIdx, module.classes[respClsIdx].totalSlots, HeapColor::Owned, &module);
            if (!rObj) { outError = "OutOfMemoryError in HttpClient.request"; return false; }
            auto rBox = std::make_shared<ConcurrencyRuntime::HttpResponseBox>();
            rBox->statusCode = respData.statusCode;
            rBox->headers = std::move(respData.headers);
            rBox->body = std::move(respData.body);
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t rid = rt_->nextIoId++;
                rt_->httpResponses.emplace(rid, std::move(rBox));
                heap_.objectSlots(rObj)[0] = rid;
            }
            baseRegs[0] = fromObjPtr(rObj);
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::HttpResponseFree: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    rt_->httpResponses.erase(id);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            return true;
        }
        case HostFuncId::HttpResponseStatus: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpResponse.status"; return false; }
            std::shared_ptr<ConcurrencyRuntime::HttpResponseBox> rb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpResponses.find(heap_.objectSlots(obj)[0]); it != rt_->httpResponses.end()) rb = it->second;
            }
            baseRegs[0] = fromI64(rb ? rb->statusCode : 0);
            return true;
        }
        case HostFuncId::HttpResponseBody: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpResponse.body"; return false; }
            std::shared_ptr<ConcurrencyRuntime::HttpResponseBox> rb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpResponses.find(heap_.objectSlots(obj)[0]); it != rt_->httpResponses.end()) rb = it->second;
            }
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(rb ? std::string_view(rb->body) : std::string_view{}));
            return true;
        }
        case HostFuncId::HttpResponseHeader: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpResponse.header"; return false; }
            StringFrame nSf = StringFrame::loadFromSlots(baseRegs + 1);
            const std::string name(nSf.view());
            nSf.destroy();
            std::shared_ptr<ConcurrencyRuntime::HttpResponseBox> rb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpResponses.find(heap_.objectSlots(obj)[0]); it != rt_->httpResponses.end()) rb = it->second;
            }
            std::string_view found;
            if (rb) {
                for (const auto& [k, v] : rb->headers) {
                    if (http::iequals(k, name)) {
                        found = v;
                        break;
                    }
                }
            }
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(found));
            return true;
        }
        case HostFuncId::HttpServerNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpServer"; return false; }
            const int port = static_cast<int>(asI64(baseRegs[1]));
            StringFrame hSf = StringFrame::loadFromSlots(baseRegs + 2);
            const std::string host(hSf.view());
            hSf.destroy();

            auto sb = std::make_shared<ConcurrencyRuntime::HttpServerBox>();
            std::string err;
            if (!sb->engine.initSocket(host, port, err)) {
                outError = err;
                return false;
            }
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextIoId++;
            rt_->httpServers.emplace(id, std::move(sb));
            heap_.objectSlots(obj)[0] = id;
            return true;
        }
        case HostFuncId::HttpServerPort: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpServer.port"; return false; }
            std::shared_ptr<ConcurrencyRuntime::HttpServerBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpServers.find(heap_.objectSlots(obj)[0]); it != rt_->httpServers.end()) sb = it->second;
            }
            baseRegs[0] = fromI64(sb ? sb->engine.port() : 0);
            return true;
        }
        case HostFuncId::HttpServerRoute: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            ObjectHeader* handlerObj = asObjPtr(baseRegs[1]);
            const uint16_t handleVslot = static_cast<uint16_t>(baseRegs[2]);
            StringFrame mSf = StringFrame::loadFromSlots(baseRegs + 3);
            StringFrame pSf = StringFrame::loadFromSlots(baseRegs + 3 + ir::kStringSlots);
            std::string method(mSf.view());
            std::string pattern(pSf.view());
            mSf.destroy();
            pSf.destroy();
            if (!obj || !handlerObj) { outError = "NullPointerException in HttpServer.route"; return false; }

            std::shared_ptr<ConcurrencyRuntime::HttpServerBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpServers.find(heap_.objectSlots(obj)[0]); it != rt_->httpServers.end()) sb = it->second;
            }
            if (!sb) { outError = "IllegalStateException in HttpServer.route"; return false; }
            ConcurrencyRuntime::HttpRouteEntry entry;
            entry.method = std::move(method);
            entry.pattern = std::move(pattern);
            entry.isController = false;
            entry.handlerOrController = handlerObj;
            entry.handleVslot = handleVslot;
            std::lock_guard<std::mutex> rlk(sb->routesMutex);
            sb->routes.push_back(std::move(entry));
            return true;
        }
        case HostFuncId::HttpServerRegisterController: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            ObjectHeader* ctrlObj = asObjPtr(baseRegs[1]);
            if (!obj || !ctrlObj) { outError = "NullPointerException in HttpServer.registerController"; return false; }
            std::shared_ptr<ConcurrencyRuntime::HttpServerBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpServers.find(heap_.objectSlots(obj)[0]); it != rt_->httpServers.end()) sb = it->second;
            }
            if (!sb) { outError = "IllegalStateException in HttpServer.registerController"; return false; }

            const ir::ReflectTypeEntry* ctrlType = nullptr;
            for (const auto& rt : module.reflectTypes) {
                if (rt.classIdx == ctrlObj->classIdx) {
                    ctrlType = &rt;
                    break;
                }
            }
            if (!ctrlType) {
                outError = "Controller reflection metadata not found";
                return false;
            }
            std::string basePath;
            for (const auto& m : ctrlType->marks) {
                if (m.kebabName == "controller" && !m.fields.empty() && m.fields[0].kind == 2) {
                    basePath = m.fields[0].strVal;
                    break;
                }
            }

            auto joinPaths = [](std::string_view base, std::string_view sub) -> std::string {
                std::string res;
                while (!base.empty() && base.back() == '/') base.remove_suffix(1);
                while (!sub.empty() && sub.front() == '/') sub.remove_prefix(1);
                if (!base.empty()) {
                    if (base.front() != '/') res.push_back('/');
                    res.append(base);
                }
                if (!sub.empty()) {
                    res.push_back('/');
                    res.append(sub);
                }
                if (res.empty()) res = "/";
                return res;
            };

            std::lock_guard<std::mutex> rlk(sb->routesMutex);
            for (const uint32_t midx : ctrlType->methodIndices) {
                if (midx >= module.reflectMethods.size()) continue;
                const auto& rm = module.reflectMethods[midx];
                std::string httpMethod;
                std::string subPath;
                for (const auto& m : rm.marks) {
                    if (m.kebabName == "get") {
                        httpMethod = "GET";
                        subPath = (!m.fields.empty() && m.fields[0].kind == 2) ? m.fields[0].strVal : "/";
                        break;
                    }
                    if (m.kebabName == "post") {
                        httpMethod = "POST";
                        subPath = (!m.fields.empty() && m.fields[0].kind == 2) ? m.fields[0].strVal : "/";
                        break;
                    }
                }
                if (httpMethod.empty()) continue;

                std::string key = ctrlType->name + "::" + rm.name;
                if (rm.unifier != "0") {
                    key.push_back('^');
                    key.append(rm.unifier);
                }
                auto fIt = module.funcIndex.find(key);
                if (fIt == module.funcIndex.end()) continue;

                ConcurrencyRuntime::HttpRouteEntry entry;
                entry.method = std::move(httpMethod);
                entry.pattern = joinPaths(basePath, subPath);
                entry.isController = true;
                entry.handlerOrController = ctrlObj;
                entry.fnIdx = fIt->second;
                entry.returnsString = (rm.returnTypeName == "string");

                for (const uint32_t pidx : rm.paramIndices) {
                    if (pidx >= module.reflectParams.size()) continue;
                    const auto& rp = module.reflectParams[pidx];
                    ConcurrencyRuntime::HttpRouteEntry::ParamBind bind;
                    bool matchedMark = false;
                    for (const auto& pm : rp.marks) {
                        if (pm.kebabName == "path") {
                            bind.kind = ConcurrencyRuntime::HttpRouteEntry::ParamBind::Kind::Path;
                            bind.name = (!pm.fields.empty() && pm.fields[0].kind == 2 && !pm.fields[0].strVal.empty())
                                ? pm.fields[0].strVal : rp.name;
                            bind.isInt = (rp.typeName == "int");
                            matchedMark = true;
                            break;
                        }
                        if (pm.kebabName == "body") {
                            bind.kind = ConcurrencyRuntime::HttpRouteEntry::ParamBind::Kind::Body;
                            matchedMark = true;
                            break;
                        }
                    }
                    if (!matchedMark) {
                        bind.kind = ConcurrencyRuntime::HttpRouteEntry::ParamBind::Kind::Context;
                    }
                    entry.binds.push_back(std::move(bind));
                }
                sb->routes.push_back(std::move(entry));
            }
            return true;
        }
        case HostFuncId::HttpServerStart: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t ctxClsIdx = static_cast<uint16_t>(baseRegs[1]);
            if (!obj) { outError = "NullPointerException in HttpServer.start"; return false; }
            std::shared_ptr<ConcurrencyRuntime::HttpServerBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpServers.find(heap_.objectSlots(obj)[0]); it != rt_->httpServers.end()) sb = it->second;
            }
            if (!sb) { outError = "IllegalStateException in HttpServer.start"; return false; }

            heap_.setMultithreaded(true);
            auto wCtx = std::make_shared<ExecContext>();
            wCtx->isWorker = true;
            wCtx->stack.assign(kWorkerStackSlots, 0u);

            std::string err;
            const bool started = sb->engine.start(
                [this, &module, sb, wCtx, ctxClsIdx](const http::HttpRequestView& req, http::HttpResponseData& resp) {
                    ConcurrencyRuntime::HttpRouteEntry matched;
                    bool hasMatch = false;
                    std::vector<std::pair<std::string_view, std::string_view>> params;
                    {
                        std::lock_guard<std::mutex> rlk(sb->routesMutex);
                        for (const auto& r : sb->routes) {
                            if (http::iequals(r.method, req.method) &&
                                http::matchRoutePattern(r.pattern, req.path, params)) {
                                matched = r;
                                hasMatch = true;
                                break;
                            }
                        }
                    }
                    if (!hasMatch) {
                        resp.statusCode = 404;
                        resp.body = "Not Found";
                        return;
                    }

                    http::HttpRequestView reqWithParams = req;
                    reqWithParams.pathParams = std::move(params);

                    wCtx->frameCount = 0;
                    wCtx->ok = true;
                    wCtx->error.clear();
                    wCtx->activeException = nullptr;
                    wCtx->thrownExceptionObj = nullptr;
                    wCtx->returnSlots.clear();
                    heap_.enterArena(4096, &wCtx->arena);

                    uint64_t ctxId = 0;
                    ObjectHeader* ctxObj = nullptr;
                    if (ctxClsIdx != 0xFFFFu && ctxClsIdx < module.classes.size()) {
                        ctxObj = heap_.allocObject(
                            ctxClsIdx, module.classes[ctxClsIdx].totalSlots,
                            HeapColor::Arena, &module, &wCtx->arena);
                        if (ctxObj) {
                            auto cBox = std::make_shared<ConcurrencyRuntime::HttpContextBox>();
                            cBox->req = &reqWithParams;
                            cBox->resp = &resp;
                            std::lock_guard<std::mutex> lk(rt_->regMutex);
                            ctxId = rt_->nextIoId++;
                            rt_->httpContexts.emplace(ctxId, std::move(cBox));
                            heap_.objectSlots(ctxObj)[0] = ctxId;
                        }
                    }

                    uint16_t fnIdx = 0xFFFFu;
                    if (!matched.isController) {
                        ObjectHeader* hObj = matched.handlerOrController;
                        if (hObj && hObj->classIdx < module.classes.size()) {
                            const auto& vt = module.classes[hObj->classIdx].vtable;
                            if (matched.handleVslot < vt.size()) fnIdx = vt[matched.handleVslot];
                        }
                        if (fnIdx != 0xFFFFu && fnIdx < module.functions.size()) {
                            wCtx->stack[0] = fromObjPtr(hObj);
                            wCtx->stack[1] = fromObjPtr(ctxObj);
                            wCtx->frames[0] = CallFrame{
                                .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 1
                            };
                            wCtx->frameCount = 1;
                            {
                                std::lock_guard<std::mutex> lk(activeCtxMutex_);
                                activeCtxs_.push_back(wCtx.get());
                            }
                            (void)runLoop<false>(module, *wCtx, nullptr, activeOutput_);
                            {
                                std::lock_guard<std::mutex> lk(activeCtxMutex_);
                                auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), wCtx.get());
                                if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                            }
                        }
                    } else {
                        fnIdx = matched.fnIdx;
                        if (fnIdx < module.functions.size()) {
                            wCtx->stack[0] = fromObjPtr(matched.handlerOrController);
                            uint32_t regOff = 1;
                            std::vector<uint32_t> strParamSlots;
                            for (const auto& bind : matched.binds) {
                                if (bind.kind == ConcurrencyRuntime::HttpRouteEntry::ParamBind::Kind::Context) {
                                    wCtx->stack[regOff++] = fromObjPtr(ctxObj);
                                } else if (bind.kind == ConcurrencyRuntime::HttpRouteEntry::ParamBind::Kind::Path) {
                                    const std::string_view val = reqWithParams.getParam(bind.name);
                                    if (bind.isInt) {
                                        int64_t iv = 0;
                                        std::from_chars(val.data(), val.data() + val.size(), iv);
                                        wCtx->stack[regOff++] = fromI64(iv);
                                    } else {
                                        StringFrame::storeToSlots(&wCtx->stack[regOff], StringFrame::makeFromView(val));
                                        strParamSlots.push_back(regOff);
                                        regOff += ir::kStringSlots;
                                    }
                                } else if (bind.kind == ConcurrencyRuntime::HttpRouteEntry::ParamBind::Kind::Body) {
                                    StringFrame::storeToSlots(&wCtx->stack[regOff], StringFrame::makeFromView(reqWithParams.body));
                                    strParamSlots.push_back(regOff);
                                    regOff += ir::kStringSlots;
                                }
                            }
                            wCtx->frames[0] = CallFrame{
                                .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 1
                            };
                            wCtx->frameCount = 1;
                            {
                                std::lock_guard<std::mutex> lk(activeCtxMutex_);
                                activeCtxs_.push_back(wCtx.get());
                            }
                            const bool hOk = runLoop<false>(module, *wCtx, nullptr, activeOutput_);
                            {
                                std::lock_guard<std::mutex> lk(activeCtxMutex_);
                                auto it = std::find(activeCtxs_.begin(), activeCtxs_.end(), wCtx.get());
                                if (it != activeCtxs_.end()) activeCtxs_.erase(it);
                            }
                            if (hOk &&
                                matched.returnsString && !resp.bodyExplicitlySet &&
                                wCtx->returnSlots.size() >= ir::kStringSlots) {
                                StringFrame retSf = StringFrame::loadFromSlots(wCtx->returnSlots.data());
                                resp.body.assign(retSf.view());
                                retSf.destroy();
                            }
                            for (const uint32_t sOff : strParamSlots) {
                                StringFrame psf = StringFrame::loadFromSlots(&wCtx->stack[sOff]);
                                psf.destroy();
                            }
                        }
                    }

                    if (!wCtx->ok) {
                        resp.statusCode = 500;
                        resp.body = "Internal Server Error";
                    }
                    if (ctxId != 0) {
                        std::lock_guard<std::mutex> lk(rt_->regMutex);
                        rt_->httpContexts.erase(ctxId);
                    }
                    heap_.exitArena(module, &wCtx->arena);
                },
                err);
            if (!started) {
                outError = err;
                return false;
            }
            return true;
        }
        case HostFuncId::HttpServerStop: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::shared_ptr<ConcurrencyRuntime::HttpServerBox> sb;
                    {
                        std::lock_guard<std::mutex> lk(rt_->regMutex);
                        if (auto it = rt_->httpServers.find(id); it != rt_->httpServers.end()) {
                            sb = std::move(it->second);
                            rt_->httpServers.erase(it);
                        }
                        heap_.objectSlots(obj)[0] = 0;
                    }
                    if (sb) sb->engine.stop();
                }
            }
            return true;
        }
        case HostFuncId::HttpContextFree: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    rt_->httpContexts.erase(id);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            return true;
        }
        case HostFuncId::HttpContextMethod:
        case HostFuncId::HttpContextPath:
        case HostFuncId::HttpContextBody: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpContext"; return false; }
            std::shared_ptr<ConcurrencyRuntime::HttpContextBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpContexts.find(heap_.objectSlots(obj)[0]); it != rt_->httpContexts.end()) cb = it->second;
            }
            std::string_view sv;
            if (cb && cb->req) {
                const auto hid = static_cast<HostFuncId>(hostId);
                sv = (hid == HostFuncId::HttpContextMethod) ? cb->req->method
                   : (hid == HostFuncId::HttpContextPath)   ? cb->req->path
                                                            : cb->req->body;
            }
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(sv));
            return true;
        }
        case HostFuncId::HttpContextHeader:
        case HostFuncId::HttpContextQuery:
        case HostFuncId::HttpContextParam: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpContext"; return false; }
            StringFrame kSf = StringFrame::loadFromSlots(baseRegs + 1);
            const std::string key(kSf.view());
            kSf.destroy();
            std::shared_ptr<ConcurrencyRuntime::HttpContextBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpContexts.find(heap_.objectSlots(obj)[0]); it != rt_->httpContexts.end()) cb = it->second;
            }
            std::string_view sv;
            if (cb && cb->req) {
                const auto hid = static_cast<HostFuncId>(hostId);
                sv = (hid == HostFuncId::HttpContextHeader) ? cb->req->getHeader(key)
                   : (hid == HostFuncId::HttpContextQuery)  ? cb->req->getQuery(key)
                                                            : cb->req->getParam(key);
            }
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(sv));
            return true;
        }
        case HostFuncId::HttpContextStatus: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpContext.status"; return false; }
            const int code = static_cast<int>(asI64(baseRegs[1]));
            std::shared_ptr<ConcurrencyRuntime::HttpContextBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpContexts.find(heap_.objectSlots(obj)[0]); it != rt_->httpContexts.end()) cb = it->second;
            }
            if (cb && cb->resp) cb->resp->statusCode = code;
            return true;
        }
        case HostFuncId::HttpContextSetHeader: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpContext.setHeader"; return false; }
            StringFrame kSf = StringFrame::loadFromSlots(baseRegs + 1);
            StringFrame vSf = StringFrame::loadFromSlots(baseRegs + 1 + ir::kStringSlots);
            const std::string key(kSf.view());
            const std::string val(vSf.view());
            kSf.destroy();
            vSf.destroy();
            std::shared_ptr<ConcurrencyRuntime::HttpContextBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpContexts.find(heap_.objectSlots(obj)[0]); it != rt_->httpContexts.end()) cb = it->second;
            }
            if (cb && cb->resp) {
                auto stripCrlf = [](std::string s) {
                    s.erase(std::remove_if(s.begin(), s.end(), [](char c) { return c == '\r' || c == '\n'; }), s.end());
                    return s;
                };
                cb->resp->setHeader(stripCrlf(key), stripCrlf(val));
            }
            return true;
        }
        case HostFuncId::HttpContextText:
        case HostFuncId::HttpContextJson: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpContext"; return false; }
            StringFrame cSf = StringFrame::loadFromSlots(baseRegs + 1);
            const std::string content(cSf.view());
            cSf.destroy();
            std::shared_ptr<ConcurrencyRuntime::HttpContextBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpContexts.find(heap_.objectSlots(obj)[0]); it != rt_->httpContexts.end()) cb = it->second;
            }
            if (cb && cb->resp) {
                cb->resp->body = content;
                cb->resp->bodyExplicitlySet = true;
                if (static_cast<HostFuncId>(hostId) == HostFuncId::HttpContextJson) {
                    cb->resp->setHeader("Content-Type", "application/json; charset=utf-8");
                }
            }
            return true;
        }
        case HostFuncId::HttpContextSend: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in HttpContext.send"; return false; }
            const int code = static_cast<int>(asI64(baseRegs[1]));
            StringFrame cSf = StringFrame::loadFromSlots(baseRegs + 2);
            const std::string content(cSf.view());
            cSf.destroy();
            std::shared_ptr<ConcurrencyRuntime::HttpContextBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->httpContexts.find(heap_.objectSlots(obj)[0]); it != rt_->httpContexts.end()) cb = it->second;
            }
            if (cb && cb->resp) {
                cb->resp->statusCode = code;
                cb->resp->body = content;
                cb->resp->bodyExplicitlySet = true;
            }
            return true;
        }

        case HostFuncId::ConsoleRead: {
            std::istream& in = activeInput_ ? *activeInput_ : std::cin;
            std::string tok;
            in >> tok;
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(tok));
            return true;
        }
        case HostFuncId::DbOpenMysql: {
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[0]);
            const uint16_t connClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const int port = static_cast<int>(static_cast<int64_t>(baseRegs[2]));
            const std::string host(StringFrame::loadFromSlots(baseRegs + 3).view());
            const std::string user(StringFrame::loadFromSlots(baseRegs + 3 + ir::kStringSlots).view());
            const std::string pass(StringFrame::loadFromSlots(baseRegs + 3 + 2 * ir::kStringSlots).view());
            const std::string dbName(StringFrame::loadFromSlots(baseRegs + 3 + 3 * ir::kStringSlots).view());
            auto makeSqlEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView(msg));
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            const auto& api = db::MysqlApi::instance();
            if (!api.loaded) {
                makeSqlEx(api.loadError.empty() ? "MySQL/MariaDB runtime library not available" : api.loadError);
                return true;
            }
            db::MYSQL* raw = api.init(nullptr);
            if (!raw) {
                makeSqlEx("mysql_init failed");
                return true;
            }
            if (!api.realConnect(raw, host.c_str(), user.c_str(), pass.c_str(),
                                 dbName.empty() ? nullptr : dbName.c_str(),
                                 static_cast<unsigned int>(port > 0 ? port : 3306), nullptr, 0)) {
                const std::string err = api.error(raw);
                api.close(raw);
                makeSqlEx(err.empty() ? "MySQL connection failed" : err);
                return true;
            }
            if (connClsIdx == 0xFFFFu || connClsIdx >= module.classes.size()) {
                api.close(raw);
                outError = "Invalid Connection class index";
                return false;
            }
            ObjectHeader* cObj = heap_.allocObject(connClsIdx, module.classes[connClsIdx].totalSlots, HeapColor::Owned, &module);
            if (!cObj) { api.close(raw); outError = "OutOfMemoryError in Database.openMysql"; return false; }
            auto myState = std::make_shared<db::MysqlDbState>();
            myState->handle = raw;
            auto box = std::make_shared<ConcurrencyRuntime::DbConnBox>();
            box->isMysql = true;
            box->mysql = std::move(myState);
            const uint16_t hSlot = module.classes[connClsIdx].totalSlots > 0
                ? static_cast<uint16_t>(module.classes[connClsIdx].totalSlots - 1) : 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t id = rt_->nextIoId++;
                rt_->dbConns.emplace(id, std::move(box));
                heap_.objectSlots(cObj)[hSlot] = id;
            }
            baseRegs[0] = fromObjPtr(cObj);
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::DbOpenSqlite:
        case HostFuncId::DbOpenSqliteWal:
        case HostFuncId::DbOpenUrl: {
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[0]);
            const uint16_t connClsIdx = static_cast<uint16_t>(baseRegs[1]);
            std::string path(StringFrame::loadFromSlots(baseRegs + 2).view());
            auto makeSqlEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView(msg));
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            db::MysqlConnParams myParams;
            if (static_cast<HostFuncId>(hostId) == HostFuncId::DbOpenUrl && db::parseMysqlUrl(path, myParams)) {
                const auto& api = db::MysqlApi::instance();
                if (!api.loaded) {
                    makeSqlEx(api.loadError.empty() ? "MySQL/MariaDB runtime library not available" : api.loadError);
                    return true;
                }
                db::MYSQL* raw = api.init(nullptr);
                if (!raw) { makeSqlEx("mysql_init failed"); return true; }
                if (!api.realConnect(raw, myParams.host.c_str(), myParams.user.c_str(), myParams.password.c_str(),
                                     myParams.database.empty() ? nullptr : myParams.database.c_str(),
                                     static_cast<unsigned int>(myParams.port > 0 ? myParams.port : 3306), nullptr, 0)) {
                    const std::string err = api.error(raw);
                    api.close(raw);
                    makeSqlEx(err.empty() ? "MySQL connection failed" : err);
                    return true;
                }
            if (connClsIdx == 0xFFFFu || connClsIdx >= module.classes.size()) {
                    api.close(raw);
                    outError = "Invalid Connection class index";
                    return false;
                }
                ObjectHeader* cObj = heap_.allocObject(connClsIdx, module.classes[connClsIdx].totalSlots, HeapColor::Owned, &module);
                if (!cObj) { api.close(raw); outError = "OutOfMemoryError in Database.open"; return false; }
                auto myState = std::make_shared<db::MysqlDbState>();
                myState->handle = raw;
                auto box = std::make_shared<ConcurrencyRuntime::DbConnBox>();
                box->isMysql = true;
                box->mysql = std::move(myState);
                const uint16_t hSlot = module.classes[connClsIdx].totalSlots > 0
                    ? static_cast<uint16_t>(module.classes[connClsIdx].totalSlots - 1) : 0;
                {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    const uint64_t id = rt_->nextIoId++;
                    rt_->dbConns.emplace(id, std::move(box));
                    heap_.objectSlots(cObj)[hSlot] = id;
                }
                baseRegs[0] = fromObjPtr(cObj);
                baseRegs[1] = 0;
                return true;
            }
            if (static_cast<HostFuncId>(hostId) == HostFuncId::DbOpenUrl) {
                if (path.starts_with("sqlite://")) {
                    path = path.substr(9);
                } else if (path.find("://") != std::string::npos) {
                    makeSqlEx("Unsupported database URL scheme: " + path);
                    return true;
                }
            }
            const auto& api = db::SqliteApi::instance();
            if (!api.loaded) {
                makeSqlEx(api.loadError.empty() ? "SQLite runtime library not available" : api.loadError);
                return true;
            }
            db::sqlite3* rawDb = nullptr;
            const int rc = api.open(path.c_str(), &rawDb);
            if (rc != db::kSqliteOk || !rawDb) {
                const std::string err = rawDb ? api.errmsg(rawDb) : "Failed to open SQLite database";
                if (rawDb) api.close(rawDb);
                makeSqlEx(err);
                return true;
            }
            if (static_cast<HostFuncId>(hostId) == HostFuncId::DbOpenSqliteWal) {
                const int64_t timeoutMs = asI64(baseRegs[2 + ir::kStringSlots]);
                char* pragmaErr = nullptr;
                api.exec(rawDb, "PRAGMA journal_mode=WAL;", nullptr, nullptr, &pragmaErr);
                if (pragmaErr) api.freeFn(pragmaErr);
                if (timeoutMs > 0) {
                    const std::string busySql = "PRAGMA busy_timeout=" + std::to_string(timeoutMs) + ";";
                    char* busyErr = nullptr;
                    api.exec(rawDb, busySql.c_str(), nullptr, nullptr, &busyErr);
                    if (busyErr) api.freeFn(busyErr);
                }
            }
            if (connClsIdx == 0xFFFFu || connClsIdx >= module.classes.size()) {
                api.close(rawDb);
                outError = "Invalid Connection class index";
                return false;
            }
            ObjectHeader* cObj = heap_.allocObject(connClsIdx, module.classes[connClsIdx].totalSlots, HeapColor::Owned, &module);
            if (!cObj) { api.close(rawDb); outError = "OutOfMemoryError in Database.openSqlite"; return false; }
            auto dbState = std::make_shared<db::SqliteDbState>();
            dbState->handle = rawDb;
            auto box = std::make_shared<ConcurrencyRuntime::DbConnBox>();
            box->isMysql = false;
            box->sqlite = std::move(dbState);
            const uint16_t hSlot = module.classes[connClsIdx].totalSlots > 0
                ? static_cast<uint16_t>(module.classes[connClsIdx].totalSlots - 1) : 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t id = rt_->nextIoId++;
                rt_->dbConns.emplace(id, std::move(box));
                heap_.objectSlots(cObj)[hSlot] = id;
            }
            baseRegs[0] = fromObjPtr(cObj);
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::DbConnIsOpen:
        case HostFuncId::DbConnLastInsertId:
        case HostFuncId::DbConnChanges:
        case HostFuncId::DbConnClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const HostFuncId fid = static_cast<HostFuncId>(hostId);
            if (!obj) {
                if (fid == HostFuncId::DbConnClose) return true;
                baseRegs[0] = 0;
                return true;
            }
            const uint16_t hSlot = (obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0)
                ? static_cast<uint16_t>(module.classes[obj->classIdx].totalSlots - 1) : 0;
            const uint64_t id = heap_.objectSlots(obj)[hSlot];
            std::shared_ptr<ConcurrencyRuntime::DbConnBox> box;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->dbConns.find(id); it != rt_->dbConns.end()) {
                    box = it->second;
                    if (fid == HostFuncId::DbConnClose) rt_->dbConns.erase(it);
                }
            }
            if (fid == HostFuncId::DbConnClose) {
                if (box) box->close();
                heap_.objectSlots(obj)[hSlot] = 0;
                if (hSlot > 0) heap_.objectSlots(obj)[0] = 1; // phase = Closed
                return true;
            }
            if (fid == HostFuncId::DbConnIsOpen) {
                baseRegs[0] = (box && box->isOpen()) ? 1u : 0u;
                return true;
            }
            if (!box || !box->isOpen()) {
                baseRegs[0] = 0;
                return true;
            }
            if (box->isMysql) {
                const auto& api = db::MysqlApi::instance();
                if (fid == HostFuncId::DbConnLastInsertId) {
                    baseRegs[0] = api.insertId(box->mysql->handle);
                } else {
                    baseRegs[0] = box->mysql->lastAffected;
                }
            } else {
                const auto& api = db::SqliteApi::instance();
                if (fid == HostFuncId::DbConnLastInsertId) {
                    baseRegs[0] = static_cast<uint64_t>(api.lastInsertRowid(box->sqlite->handle));
                } else {
                    baseRegs[0] = static_cast<uint64_t>(static_cast<int64_t>(api.changes(box->sqlite->handle)));
                }
            }
            return true;
        }
        case HostFuncId::DbConnExecute: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const std::string sql(StringFrame::loadFromSlots(baseRegs + 2).view());
            auto makeSqlEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView(msg));
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            std::shared_ptr<ConcurrencyRuntime::DbConnBox> box;
            if (obj) {
                const uint16_t hSlot = (obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0)
                    ? static_cast<uint16_t>(module.classes[obj->classIdx].totalSlots - 1) : 0;
                const uint64_t id = heap_.objectSlots(obj)[hSlot];
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->dbConns.find(id); it != rt_->dbConns.end()) box = it->second;
            }
            if (!box || !box->isOpen()) {
                makeSqlEx("Database connection is closed");
                return true;
            }
            if (box->isMysql) {
                const auto& api = db::MysqlApi::instance();
                if (api.realQuery(box->mysql->handle, sql.data(), static_cast<unsigned long>(sql.size())) != 0) {
                    makeSqlEx(api.error(box->mysql->handle));
                    return true;
                }
                if (db::MYSQL_RES* r = api.storeResult(box->mysql->handle)) {
                    api.freeResult(r);
                }
                const uint64_t aff = api.affectedRows(box->mysql->handle);
                box->mysql->lastAffected = (aff == static_cast<uint64_t>(-1)) ? 0 : aff;
                baseRegs[0] = box->mysql->lastAffected;
                baseRegs[1] = 0;
                return true;
            }
            const auto& api = db::SqliteApi::instance();
            char* errMsg = nullptr;
            const int rc = api.exec(box->sqlite->handle, sql.c_str(), nullptr, nullptr, &errMsg);
            if (rc != db::kSqliteOk) {
                const std::string msg = errMsg ? errMsg : api.errmsg(box->sqlite->handle);
                if (errMsg) api.freeFn(errMsg);
                makeSqlEx(msg);
                return true;
            }
            baseRegs[0] = static_cast<uint64_t>(static_cast<int64_t>(api.changes(box->sqlite->handle)));
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::DbConnQuery:
        case HostFuncId::DbConnPrepare: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const uint16_t outClsIdx = static_cast<uint16_t>(baseRegs[2]);
            const std::string sql(StringFrame::loadFromSlots(baseRegs + 3).view());
            auto makeSqlEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView(msg));
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            std::shared_ptr<ConcurrencyRuntime::DbConnBox> box;
            if (obj) {
                const uint16_t hSlot = (obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0)
                    ? static_cast<uint16_t>(module.classes[obj->classIdx].totalSlots - 1) : 0;
                const uint64_t id = heap_.objectSlots(obj)[hSlot];
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->dbConns.find(id); it != rt_->dbConns.end()) box = it->second;
            }
            if (!box || !box->isOpen()) {
                makeSqlEx("Database connection is closed");
                return true;
            }
            if (outClsIdx == 0xFFFFu || outClsIdx >= module.classes.size()) {
                outError = "Invalid SQL result/statement class index";
                return false;
            }
            const uint16_t outSlot = module.classes[outClsIdx].totalSlots > 0
                ? static_cast<uint16_t>(module.classes[outClsIdx].totalSlots - 1) : 0;

            if (box->isMysql) {
                if (static_cast<HostFuncId>(hostId) == HostFuncId::DbConnQuery) {
                    const auto& api = db::MysqlApi::instance();
                    if (api.realQuery(box->mysql->handle, sql.data(), static_cast<unsigned long>(sql.size())) != 0) {
                        makeSqlEx(api.error(box->mysql->handle));
                        return true;
                    }
                    db::MYSQL_RES* rawRes = api.storeResult(box->mysql->handle);
                    if (!rawRes && api.error(box->mysql->handle)[0] != '\0') {
                        makeSqlEx(api.error(box->mysql->handle));
                        return true;
                    }
                    ObjectHeader* outObj = heap_.allocObject(outClsIdx, module.classes[outClsIdx].totalSlots, HeapColor::Owned, &module);
                    if (!outObj) { if (rawRes) api.freeResult(rawRes); outError = "OutOfMemoryError in Connection.query"; return false; }
                    auto resState = std::make_shared<db::MysqlResultState>();
                    resState->db = box->mysql;
                    resState->res = rawRes;
                    auto rbox = std::make_shared<ConcurrencyRuntime::DbResultBox>();
                    rbox->isMysql = true;
                    rbox->mysql = std::move(resState);
                    {
                        std::lock_guard<std::mutex> lk(rt_->regMutex);
                        const uint64_t id = rt_->nextIoId++;
                        rt_->dbResults.emplace(id, std::move(rbox));
                        heap_.objectSlots(outObj)[outSlot] = id;
                    }
                    baseRegs[0] = fromObjPtr(outObj);
                    baseRegs[1] = 0;
                    return true;
                } else {
                    ObjectHeader* outObj = heap_.allocObject(outClsIdx, module.classes[outClsIdx].totalSlots, HeapColor::Owned, &module);
                    if (!outObj) { outError = "OutOfMemoryError in Connection.prepare"; return false; }
                    auto stState = std::make_shared<db::MysqlStmtState>();
                    stState->db = box->mysql;
                    stState->sqlTemplate = sql;
                    auto sbox = std::make_shared<ConcurrencyRuntime::DbStmtBox>();
                    sbox->isMysql = true;
                    sbox->mysql = std::move(stState);
                    {
                        std::lock_guard<std::mutex> lk(rt_->regMutex);
                        const uint64_t id = rt_->nextIoId++;
                        rt_->dbStmts.emplace(id, std::move(sbox));
                        heap_.objectSlots(outObj)[outSlot] = id;
                    }
                    baseRegs[0] = fromObjPtr(outObj);
                    baseRegs[1] = 0;
                    return true;
                }
            }

            const auto& api = db::SqliteApi::instance();
            db::sqlite3_stmt* rawStmt = nullptr;
            const int rc = api.prepareV2(box->sqlite->handle, sql.c_str(), static_cast<int>(sql.size()), &rawStmt, nullptr);
            if (rc != db::kSqliteOk || !rawStmt) {
                makeSqlEx(api.errmsg(box->sqlite->handle));
                return true;
            }
            ObjectHeader* outObj = heap_.allocObject(outClsIdx, module.classes[outClsIdx].totalSlots, HeapColor::Owned, &module);
            if (!outObj) { api.finalize(rawStmt); outError = "OutOfMemoryError in Connection"; return false; }
            auto stState = std::make_shared<db::SqliteStmtState>();
            stState->db = box->sqlite;
            stState->stmt = rawStmt;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t id = rt_->nextIoId++;
                if (static_cast<HostFuncId>(hostId) == HostFuncId::DbConnQuery) {
                    auto rbox = std::make_shared<ConcurrencyRuntime::DbResultBox>();
                    rbox->isMysql = false;
                    rbox->sqlite = std::move(stState);
                    rt_->dbResults.emplace(id, std::move(rbox));
                } else {
                    auto sbox = std::make_shared<ConcurrencyRuntime::DbStmtBox>();
                    sbox->isMysql = false;
                    sbox->sqlite = std::move(stState);
                    rt_->dbStmts.emplace(id, std::move(sbox));
                }
                heap_.objectSlots(outObj)[outSlot] = id;
            }
            baseRegs[0] = fromObjPtr(outObj);
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::DbConnBeginTx: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const uint16_t txClsIdx = static_cast<uint16_t>(baseRegs[2]);
            auto makeSqlEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView(msg));
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            std::shared_ptr<ConcurrencyRuntime::DbConnBox> box;
            if (obj) {
                const uint16_t hSlot = (obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0)
                    ? static_cast<uint16_t>(module.classes[obj->classIdx].totalSlots - 1) : 0;
                const uint64_t id = heap_.objectSlots(obj)[hSlot];
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->dbConns.find(id); it != rt_->dbConns.end()) box = it->second;
            }
            if (!box || !box->isOpen()) {
                makeSqlEx("Database connection is closed");
                return true;
            }
            if (txClsIdx == 0xFFFFu || txClsIdx >= module.classes.size()) {
                outError = "Invalid Transaction class index";
                return false;
            }
            const uint16_t txSlot = module.classes[txClsIdx].totalSlots > 0
                ? static_cast<uint16_t>(module.classes[txClsIdx].totalSlots - 1) : 0;

            if (box->isMysql) {
                const auto& api = db::MysqlApi::instance();
                if (api.autocommit(box->mysql->handle, 0) != 0) {
                    makeSqlEx(api.error(box->mysql->handle));
                    return true;
                }
                ObjectHeader* txObj = heap_.allocObject(txClsIdx, module.classes[txClsIdx].totalSlots, HeapColor::Owned, &module);
                if (!txObj) { api.autocommit(box->mysql->handle, 1); outError = "OutOfMemoryError in beginTransaction"; return false; }
                auto txState = std::make_shared<db::MysqlTxState>();
                txState->db = box->mysql;
                auto tbox = std::make_shared<ConcurrencyRuntime::DbTxBox>();
                tbox->isMysql = true;
                tbox->mysql = std::move(txState);
                {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    const uint64_t id = rt_->nextIoId++;
                    rt_->dbTxs.emplace(id, std::move(tbox));
                    heap_.objectSlots(txObj)[txSlot] = id;
                }
                baseRegs[0] = fromObjPtr(txObj);
                baseRegs[1] = 0;
                return true;
            }

            const auto& api = db::SqliteApi::instance();
            char* errMsg = nullptr;
            const int rc = api.exec(box->sqlite->handle, "BEGIN TRANSACTION", nullptr, nullptr, &errMsg);
            if (rc != db::kSqliteOk) {
                const std::string msg = errMsg ? errMsg : api.errmsg(box->sqlite->handle);
                if (errMsg) api.freeFn(errMsg);
                makeSqlEx(msg);
                return true;
            }
            ObjectHeader* txObj = heap_.allocObject(txClsIdx, module.classes[txClsIdx].totalSlots, HeapColor::Owned, &module);
            if (!txObj) { outError = "OutOfMemoryError in beginTransaction"; return false; }
            auto txState = std::make_shared<db::SqliteTxState>();
            txState->db = box->sqlite;
            auto tbox = std::make_shared<ConcurrencyRuntime::DbTxBox>();
            tbox->isMysql = false;
            tbox->sqlite = std::move(txState);
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t id = rt_->nextIoId++;
                rt_->dbTxs.emplace(id, std::move(tbox));
                heap_.objectSlots(txObj)[txSlot] = id;
            }
            baseRegs[0] = fromObjPtr(txObj);
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::DbStmtBindInt:
        case HostFuncId::DbStmtBindLong:
        case HostFuncId::DbStmtBindDouble:
        case HostFuncId::DbStmtBindBool:
        case HostFuncId::DbStmtBindString:
        case HostFuncId::DbStmtBindNull:
        case HostFuncId::DbStmtClearBindings:
        case HostFuncId::DbStmtReset:
        case HostFuncId::DbStmtClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const HostFuncId fid = static_cast<HostFuncId>(hostId);
            if (!obj) return true;
            const uint16_t hSlot = (obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0)
                ? static_cast<uint16_t>(module.classes[obj->classIdx].totalSlots - 1) : 0;
            const uint64_t id = heap_.objectSlots(obj)[hSlot];
            std::shared_ptr<ConcurrencyRuntime::DbStmtBox> sbox;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->dbStmts.find(id); it != rt_->dbStmts.end()) {
                    sbox = it->second;
                    if (fid == HostFuncId::DbStmtClose) rt_->dbStmts.erase(it);
                }
            }
            if (fid == HostFuncId::DbStmtClose) {
                if (sbox) {
                    if (sbox->sqlite) sbox->sqlite->close();
                    if (sbox->mysql) sbox->mysql->close();
                }
                heap_.objectSlots(obj)[hSlot] = 0;
                if (hSlot > 0) heap_.objectSlots(obj)[0] = 1;
                return true;
            }
            if (!sbox) return true;
            const int idx = static_cast<int>(static_cast<int64_t>(baseRegs[1]));
            if (sbox->isMysql && sbox->mysql && !sbox->mysql->closed) {
                db::MysqlBoundParam p;
                if (fid == HostFuncId::DbStmtBindInt || fid == HostFuncId::DbStmtBindLong) {
                    p.kind = db::MysqlBoundParam::Kind::Int;
                    p.iVal = static_cast<int64_t>(baseRegs[2]);
                    sbox->mysql->setParam(idx, std::move(p));
                } else if (fid == HostFuncId::DbStmtBindDouble) {
                    p.kind = db::MysqlBoundParam::Kind::Double;
                    std::memcpy(&p.dVal, baseRegs + 2, sizeof(double));
                    sbox->mysql->setParam(idx, std::move(p));
                } else if (fid == HostFuncId::DbStmtBindBool) {
                    p.kind = db::MysqlBoundParam::Kind::Bool;
                    p.iVal = (baseRegs[2] != 0) ? 1 : 0;
                    sbox->mysql->setParam(idx, std::move(p));
                } else if (fid == HostFuncId::DbStmtBindString) {
                    p.kind = db::MysqlBoundParam::Kind::String;
                    p.sVal = std::string(StringFrame::loadFromSlots(baseRegs + 2).view());
                    sbox->mysql->setParam(idx, std::move(p));
                } else if (fid == HostFuncId::DbStmtBindNull) {
                    p.kind = db::MysqlBoundParam::Kind::Null;
                    sbox->mysql->setParam(idx, std::move(p));
                } else if (fid == HostFuncId::DbStmtClearBindings || fid == HostFuncId::DbStmtReset) {
                    sbox->mysql->params.clear();
                }
                return true;
            }
            const auto& api = db::SqliteApi::instance();
            if (api.loaded && sbox->sqlite && !sbox->sqlite->closed && sbox->sqlite->stmt) {
                if (fid == HostFuncId::DbStmtBindInt) {
                    api.bindInt(sbox->sqlite->stmt, idx, static_cast<int>(static_cast<int64_t>(baseRegs[2])));
                } else if (fid == HostFuncId::DbStmtBindLong) {
                    api.bindInt64(sbox->sqlite->stmt, idx, static_cast<int64_t>(baseRegs[2]));
                } else if (fid == HostFuncId::DbStmtBindDouble) {
                    double d = 0.0;
                    std::memcpy(&d, baseRegs + 2, sizeof(double));
                    api.bindDouble(sbox->sqlite->stmt, idx, d);
                } else if (fid == HostFuncId::DbStmtBindBool) {
                    api.bindInt(sbox->sqlite->stmt, idx, baseRegs[2] != 0 ? 1 : 0);
                } else if (fid == HostFuncId::DbStmtBindString) {
                    const std::string_view sv = StringFrame::loadFromSlots(baseRegs + 2).view();
                    api.bindText(sbox->sqlite->stmt, idx, sv.data(), static_cast<int>(sv.size()), reinterpret_cast<void (*)(void*)>(-1));
                } else if (fid == HostFuncId::DbStmtBindNull) {
                    api.bindNull(sbox->sqlite->stmt, idx);
                } else if (fid == HostFuncId::DbStmtClearBindings) {
                    api.clearBindings(sbox->sqlite->stmt);
                } else if (fid == HostFuncId::DbStmtReset) {
                    api.reset(sbox->sqlite->stmt);
                    sbox->sqlite->hasRow = false;
                }
            }
            return true;
        }
        case HostFuncId::DbStmtExecuteUpdate: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            auto makeSqlEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView(msg));
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            std::shared_ptr<ConcurrencyRuntime::DbStmtBox> sbox;
            if (obj) {
                const uint16_t hSlot = (obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0)
                    ? static_cast<uint16_t>(module.classes[obj->classIdx].totalSlots - 1) : 0;
                const uint64_t id = heap_.objectSlots(obj)[hSlot];
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->dbStmts.find(id); it != rt_->dbStmts.end()) sbox = it->second;
            }
            if (!sbox) {
                makeSqlEx("PreparedStatement is closed");
                return true;
            }
            if (sbox->isMysql) {
                if (!sbox->mysql || sbox->mysql->closed || !sbox->mysql->db || sbox->mysql->db->closed || !sbox->mysql->db->handle) {
                    makeSqlEx("PreparedStatement is closed");
                    return true;
                }
                const auto& api = db::MysqlApi::instance();
                const std::string finalSql = sbox->mysql->buildSql();
                if (api.realQuery(sbox->mysql->db->handle, finalSql.data(), static_cast<unsigned long>(finalSql.size())) != 0) {
                    makeSqlEx(api.error(sbox->mysql->db->handle));
                    return true;
                }
                if (db::MYSQL_RES* r = api.storeResult(sbox->mysql->db->handle)) api.freeResult(r);
                const uint64_t aff = api.affectedRows(sbox->mysql->db->handle);
                sbox->mysql->db->lastAffected = (aff == static_cast<uint64_t>(-1)) ? 0 : aff;
                baseRegs[0] = sbox->mysql->db->lastAffected;
                baseRegs[1] = 0;
                return true;
            }
            if (!sbox->sqlite || sbox->sqlite->closed || !sbox->sqlite->stmt || !sbox->sqlite->db || !sbox->sqlite->db->handle) {
                makeSqlEx("PreparedStatement is closed");
                return true;
            }
            const auto& api = db::SqliteApi::instance();
            const int rc = api.step(sbox->sqlite->stmt);
            if (rc != db::kSqliteDone && rc != db::kSqliteRow) {
                const std::string msg = api.errmsg(sbox->sqlite->db->handle);
                api.reset(sbox->sqlite->stmt);
                makeSqlEx(msg);
                return true;
            }
            const int ch = api.changes(sbox->sqlite->db->handle);
            api.reset(sbox->sqlite->stmt);
            baseRegs[0] = static_cast<uint64_t>(static_cast<int64_t>(ch));
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::DbStmtExecuteQuery: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const uint16_t resClsIdx = static_cast<uint16_t>(baseRegs[2]);
            auto makeSqlEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView(msg));
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            std::shared_ptr<ConcurrencyRuntime::DbStmtBox> sbox;
            if (obj) {
                const uint16_t hSlot = (obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0)
                    ? static_cast<uint16_t>(module.classes[obj->classIdx].totalSlots - 1) : 0;
                const uint64_t id = heap_.objectSlots(obj)[hSlot];
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->dbStmts.find(id); it != rt_->dbStmts.end()) sbox = it->second;
            }
            if (!sbox) {
                makeSqlEx("PreparedStatement is closed");
                return true;
            }
            if (resClsIdx == 0xFFFFu || resClsIdx >= module.classes.size()) {
                outError = "Invalid ResultSet class index";
                return false;
            }
            const uint16_t outSlot = module.classes[resClsIdx].totalSlots > 0
                ? static_cast<uint16_t>(module.classes[resClsIdx].totalSlots - 1) : 0;

            if (sbox->isMysql) {
                if (!sbox->mysql || sbox->mysql->closed || !sbox->mysql->db || sbox->mysql->db->closed || !sbox->mysql->db->handle) {
                    makeSqlEx("PreparedStatement is closed");
                    return true;
                }
                const auto& api = db::MysqlApi::instance();
                const std::string finalSql = sbox->mysql->buildSql();
                if (api.realQuery(sbox->mysql->db->handle, finalSql.data(), static_cast<unsigned long>(finalSql.size())) != 0) {
                    makeSqlEx(api.error(sbox->mysql->db->handle));
                    return true;
                }
                db::MYSQL_RES* rawRes = api.storeResult(sbox->mysql->db->handle);
                ObjectHeader* rObj = heap_.allocObject(resClsIdx, module.classes[resClsIdx].totalSlots, HeapColor::Owned, &module);
                if (!rObj) { if (rawRes) api.freeResult(rawRes); outError = "OutOfMemoryError in executeQuery"; return false; }
                auto resState = std::make_shared<db::MysqlResultState>();
                resState->db = sbox->mysql->db;
                resState->res = rawRes;
                auto rbox = std::make_shared<ConcurrencyRuntime::DbResultBox>();
                rbox->isMysql = true;
                rbox->mysql = std::move(resState);
                {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    const uint64_t rid = rt_->nextIoId++;
                    rt_->dbResults.emplace(rid, std::move(rbox));
                    heap_.objectSlots(rObj)[outSlot] = rid;
                }
                baseRegs[0] = fromObjPtr(rObj);
                baseRegs[1] = 0;
                return true;
            }

            if (!sbox->sqlite || sbox->sqlite->closed || !sbox->sqlite->stmt) {
                makeSqlEx("PreparedStatement is closed");
                return true;
            }
            const auto& api = db::SqliteApi::instance();
            api.reset(sbox->sqlite->stmt);
            sbox->sqlite->hasRow = false;
            ObjectHeader* rObj = heap_.allocObject(resClsIdx, module.classes[resClsIdx].totalSlots, HeapColor::Owned, &module);
            if (!rObj) { outError = "OutOfMemoryError in executeQuery"; return false; }
            auto rbox = std::make_shared<ConcurrencyRuntime::DbResultBox>();
            rbox->isMysql = false;
            rbox->sqlite = sbox->sqlite;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t rid = rt_->nextIoId++;
                rt_->dbResults.emplace(rid, std::move(rbox));
                heap_.objectSlots(rObj)[outSlot] = rid;
            }
            baseRegs[0] = fromObjPtr(rObj);
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::DbResultNext:
        case HostFuncId::DbResultColCount:
        case HostFuncId::DbResultColName:
        case HostFuncId::DbResultIsNullIdx:
        case HostFuncId::DbResultIsNullName:
        case HostFuncId::DbResultGetIntIdx:
        case HostFuncId::DbResultGetIntName:
        case HostFuncId::DbResultGetLongIdx:
        case HostFuncId::DbResultGetLongName:
        case HostFuncId::DbResultGetDoubleIdx:
        case HostFuncId::DbResultGetDoubleName:
        case HostFuncId::DbResultGetBoolIdx:
        case HostFuncId::DbResultGetBoolName:
        case HostFuncId::DbResultGetStringIdx:
        case HostFuncId::DbResultGetStringName:
        case HostFuncId::DbResultClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const HostFuncId fid = static_cast<HostFuncId>(hostId);
            if (!obj) {
                if (fid == HostFuncId::DbResultClose) return true;
                if (fid == HostFuncId::DbResultColName || fid == HostFuncId::DbResultGetStringIdx || fid == HostFuncId::DbResultGetStringName) {
                    StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(""));
                } else {
                    baseRegs[0] = 0;
                }
                return true;
            }
            const uint16_t hSlot = (obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0)
                ? static_cast<uint16_t>(module.classes[obj->classIdx].totalSlots - 1) : 0;
            const uint64_t id = heap_.objectSlots(obj)[hSlot];
            std::shared_ptr<ConcurrencyRuntime::DbResultBox> rbox;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->dbResults.find(id); it != rt_->dbResults.end()) {
                    rbox = it->second;
                    if (fid == HostFuncId::DbResultClose) rt_->dbResults.erase(it);
                }
            }
            if (fid == HostFuncId::DbResultClose) {
                if (rbox) {
                    if (rbox->mysql) rbox->mysql->close();
                    if (rbox->sqlite) {
                        if (rbox->sqlite.use_count() <= 1) {
                            rbox->sqlite->close();
                        } else if (rbox->sqlite->stmt && !rbox->sqlite->closed) {
                            const auto& api = db::SqliteApi::instance();
                            if (api.loaded) api.reset(rbox->sqlite->stmt);
                            rbox->sqlite->hasRow = false;
                        }
                    }
                }
                heap_.objectSlots(obj)[hSlot] = 0;
                if (hSlot > 0) heap_.objectSlots(obj)[0] = 1;
                return true;
            }
            if (!rbox) {
                if (fid == HostFuncId::DbResultColName || fid == HostFuncId::DbResultGetStringIdx || fid == HostFuncId::DbResultGetStringName) {
                    StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(""));
                } else {
                    baseRegs[0] = 0;
                }
                return true;
            }

            const bool byName = (fid == HostFuncId::DbResultIsNullName || fid == HostFuncId::DbResultGetIntName ||
                                 fid == HostFuncId::DbResultGetLongName || fid == HostFuncId::DbResultGetDoubleName ||
                                 fid == HostFuncId::DbResultGetBoolName || fid == HostFuncId::DbResultGetStringName);

            if (rbox->isMysql) {
                const auto& api = db::MysqlApi::instance();
                auto& mr = rbox->mysql;
                if (!api.loaded || !mr || mr->closed || !mr->res) {
                    if (fid == HostFuncId::DbResultColName || fid == HostFuncId::DbResultGetStringIdx || fid == HostFuncId::DbResultGetStringName) {
                        StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(""));
                    } else {
                        baseRegs[0] = 0;
                    }
                    return true;
                }
                mr->cacheColumns();
                if (fid == HostFuncId::DbResultNext) {
                    mr->curRow = api.fetchRow(mr->res);
                    mr->curLengths = mr->curRow ? api.fetchLengths(mr->res) : nullptr;
                    baseRegs[0] = mr->curRow ? 1u : 0u;
                    return true;
                }
                if (fid == HostFuncId::DbResultColCount) {
                    baseRegs[0] = static_cast<uint64_t>(mr->numCols);
                    return true;
                }
                if (fid == HostFuncId::DbResultColName) {
                    const int cIdx = static_cast<int>(static_cast<int64_t>(baseRegs[1]));
                    const std::string_view sv = (cIdx >= 0 && static_cast<unsigned int>(cIdx) < mr->numCols)
                        ? std::string_view(mr->colNames[static_cast<size_t>(cIdx)]) : std::string_view{};
                    StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(sv));
                    return true;
                }
                const int col = byName
                    ? mr->findColumn(StringFrame::loadFromSlots(baseRegs + 1).view())
                    : static_cast<int>(static_cast<int64_t>(baseRegs[1]));
                const bool validCol = (mr->curRow != nullptr && col >= 0 && static_cast<unsigned int>(col) < mr->numCols);
                const bool isNullVal = (!validCol || mr->curRow[col] == nullptr);
                if (fid == HostFuncId::DbResultIsNullIdx || fid == HostFuncId::DbResultIsNullName) {
                    baseRegs[0] = isNullVal ? 1u : 0u;
                    return true;
                }
                if (isNullVal) {
                    if (fid == HostFuncId::DbResultGetStringIdx || fid == HostFuncId::DbResultGetStringName) {
                        StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(""));
                    } else {
                        baseRegs[0] = 0;
                    }
                    return true;
                }
                const unsigned long len = mr->curLengths ? mr->curLengths[col] : static_cast<unsigned long>(std::strlen(mr->curRow[col]));
                const std::string_view sv(mr->curRow[col], len);
                if (fid == HostFuncId::DbResultGetIntIdx || fid == HostFuncId::DbResultGetIntName ||
                    fid == HostFuncId::DbResultGetLongIdx || fid == HostFuncId::DbResultGetLongName) {
                    int64_t v = 0;
                    std::from_chars(sv.data(), sv.data() + sv.size(), v);
                    baseRegs[0] = static_cast<uint64_t>(v);
                } else if (fid == HostFuncId::DbResultGetDoubleIdx || fid == HostFuncId::DbResultGetDoubleName) {
                    const std::string tmp(sv);
                    const double d = std::strtod(tmp.c_str(), nullptr);
                    uint64_t bits = 0;
                    std::memcpy(&bits, &d, sizeof(double));
                    baseRegs[0] = bits;
                } else if (fid == HostFuncId::DbResultGetBoolIdx || fid == HostFuncId::DbResultGetBoolName) {
                    baseRegs[0] = (!sv.empty() && sv != "0" && sv != "false" && sv != "FALSE") ? 1u : 0u;
                } else {
                    StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(sv));
                }
                return true;
            }

            const auto& api = db::SqliteApi::instance();
            auto& stState = rbox->sqlite;
            if (!api.loaded || !stState || stState->closed || !stState->stmt) {
                if (fid == HostFuncId::DbResultColName || fid == HostFuncId::DbResultGetStringIdx || fid == HostFuncId::DbResultGetStringName) {
                    StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(""));
                } else {
                    baseRegs[0] = 0;
                }
                return true;
            }
            if (fid == HostFuncId::DbResultNext) {
                const int rc = api.step(stState->stmt);
                stState->hasRow = (rc == db::kSqliteRow);
                baseRegs[0] = stState->hasRow ? 1u : 0u;
                return true;
            }
            if (fid == HostFuncId::DbResultColCount) {
                baseRegs[0] = static_cast<uint64_t>(static_cast<int64_t>(api.columnCount(stState->stmt)));
                return true;
            }
            if (fid == HostFuncId::DbResultColName) {
                const int cIdx = static_cast<int>(static_cast<int64_t>(baseRegs[1]));
                const char* cn = api.columnName(stState->stmt, cIdx);
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(cn ? std::string_view(cn) : std::string_view{}));
                return true;
            }
            const int col = byName
                ? stState->findColumn(StringFrame::loadFromSlots(baseRegs + 1).view())
                : static_cast<int>(static_cast<int64_t>(baseRegs[1]));
            const int cnt = api.columnCount(stState->stmt);
            const bool validCol = stState->hasRow && col >= 0 && col < cnt;
            if (fid == HostFuncId::DbResultIsNullIdx || fid == HostFuncId::DbResultIsNullName) {
                baseRegs[0] = (!validCol || api.columnType(stState->stmt, col) == db::kSqliteNull) ? 1u : 0u;
                return true;
            }
            if (!validCol) {
                if (fid == HostFuncId::DbResultGetStringIdx || fid == HostFuncId::DbResultGetStringName) {
                    StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(""));
                } else {
                    baseRegs[0] = 0;
                }
                return true;
            }
            if (fid == HostFuncId::DbResultGetIntIdx || fid == HostFuncId::DbResultGetIntName) {
                baseRegs[0] = static_cast<uint64_t>(static_cast<int64_t>(api.columnInt(stState->stmt, col)));
            } else if (fid == HostFuncId::DbResultGetLongIdx || fid == HostFuncId::DbResultGetLongName) {
                baseRegs[0] = static_cast<uint64_t>(api.columnInt64(stState->stmt, col));
            } else if (fid == HostFuncId::DbResultGetDoubleIdx || fid == HostFuncId::DbResultGetDoubleName) {
                const double d = api.columnDouble(stState->stmt, col);
                uint64_t bits = 0;
                std::memcpy(&bits, &d, sizeof(double));
                baseRegs[0] = bits;
            } else if (fid == HostFuncId::DbResultGetBoolIdx || fid == HostFuncId::DbResultGetBoolName) {
                baseRegs[0] = (api.columnInt(stState->stmt, col) != 0) ? 1u : 0u;
            } else {
                const unsigned char* txt = api.columnText(stState->stmt, col);
                const int bytes = api.columnBytes(stState->stmt, col);
                const std::string_view sv = (txt && bytes > 0)
                    ? std::string_view(reinterpret_cast<const char*>(txt), static_cast<size_t>(bytes))
                    : std::string_view{};
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(sv));
            }
            return true;
        }
        case HostFuncId::DbTxCommit:
        case HostFuncId::DbTxRollback:
        case HostFuncId::DbTxClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const HostFuncId fid = static_cast<HostFuncId>(hostId);
            if (!obj) {
                if (fid == HostFuncId::DbTxClose) return true;
                baseRegs[0] = 0;
                baseRegs[1] = 0;
                return true;
            }
            const uint16_t hSlot = (obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0)
                ? static_cast<uint16_t>(module.classes[obj->classIdx].totalSlots - 1) : 0;
            const uint64_t id = heap_.objectSlots(obj)[hSlot];
            std::shared_ptr<ConcurrencyRuntime::DbTxBox> tbox;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->dbTxs.find(id); it != rt_->dbTxs.end()) {
                    tbox = it->second;
                    if (fid == HostFuncId::DbTxClose) rt_->dbTxs.erase(it);
                }
            }
            if (fid == HostFuncId::DbTxClose) {
                if (tbox) {
                    std::string ignored;
                    if (tbox->sqlite) tbox->sqlite->rollback(ignored);
                    if (tbox->mysql) tbox->mysql->rollback(ignored);
                }
                heap_.objectSlots(obj)[hSlot] = 0;
                if (hSlot > 0) heap_.objectSlots(obj)[0] = 1;
                return true;
            }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            auto makeSqlEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView(msg));
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            if (!tbox) {
                makeSqlEx("Transaction is closed");
                return true;
            }
            std::string err;
            bool ok = false;
            if (tbox->isMysql && tbox->mysql) {
                ok = (fid == HostFuncId::DbTxCommit) ? tbox->mysql->commit(err) : tbox->mysql->rollback(err);
            } else if (tbox->sqlite) {
                ok = (fid == HostFuncId::DbTxCommit) ? tbox->sqlite->commit(err) : tbox->sqlite->rollback(err);
            } else {
                err = "Transaction is closed";
            }
            if (hSlot > 0) heap_.objectSlots(obj)[0] = 1;
            if (!ok) {
                makeSqlEx(err);
                return true;
            }
            baseRegs[0] = 1;
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::DbOpenPostgres: {
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[0]);
            ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                : nullptr;
            if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("PostgreSQL runtime library not available"));
            baseRegs[0] = 0;
            baseRegs[1] = fromObjPtr(exObj);
            return true;
        }
        case HostFuncId::DbTxSavepoint:
        case HostFuncId::DbTxRollbackTo:
        case HostFuncId::DbTxReleaseSavepoint: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const HostFuncId fid = static_cast<HostFuncId>(hostId);
            auto makeSqlEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView(msg));
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            if (!obj) {
                makeSqlEx("Null database handle for savepoint");
                return true;
            }
            std::string spName(StringFrame::loadFromSlots(baseRegs + 2).view());
            bool validName = !spName.empty();
            for (unsigned char ch : spName) {
                if (!(std::isalnum(ch) || ch == '_')) { validName = false; break; }
            }
            if (!validName) {
                makeSqlEx("Invalid savepoint identifier: " + spName);
                return true;
            }
            const uint16_t hSlot = (obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0)
                ? static_cast<uint16_t>(module.classes[obj->classIdx].totalSlots - 1) : 0;
            const uint64_t id = heap_.objectSlots(obj)[hSlot];
            std::shared_ptr<ConcurrencyRuntime::DbTxBox> tbox;
            std::shared_ptr<ConcurrencyRuntime::DbConnBox> cbox;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->dbTxs.find(id); it != rt_->dbTxs.end()) tbox = it->second;
                if (auto it = rt_->dbConns.find(id); it != rt_->dbConns.end()) cbox = it->second;
            }
            const std::string sql =
                (fid == HostFuncId::DbTxSavepoint)      ? ("SAVEPOINT " + spName) :
                (fid == HostFuncId::DbTxRollbackTo)     ? ("ROLLBACK TO SAVEPOINT " + spName) :
                                                          ("RELEASE SAVEPOINT " + spName);
            std::string err;
            bool ok = false;
            db::sqlite3* sqliteHandle = nullptr;
            if (tbox && tbox->sqlite && !tbox->sqlite->finished && tbox->sqlite->db && !tbox->sqlite->db->closed) {
                sqliteHandle = tbox->sqlite->db->handle;
            } else if (cbox && cbox->sqlite && !cbox->sqlite->closed) {
                sqliteHandle = cbox->sqlite->handle;
            }
            if (sqliteHandle) {
                const auto& api = db::SqliteApi::instance();
                char* errMsg = nullptr;
                const int rc = api.exec(sqliteHandle, sql.c_str(), nullptr, nullptr, &errMsg);
                if (rc == db::kSqliteOk) {
                    ok = true;
                } else {
                    err = errMsg ? errMsg : api.errmsg(sqliteHandle);
                    if (errMsg) api.freeFn(errMsg);
                }
            } else if ((tbox && tbox->isMysql && tbox->mysql && tbox->mysql->db && tbox->mysql->db->handle) ||
                       (cbox && cbox->isMysql && cbox->mysql && cbox->mysql->handle)) {
                db::MYSQL* myHandle = (tbox && tbox->mysql && tbox->mysql->db) ? tbox->mysql->db->handle : cbox->mysql->handle;
                const auto& api = db::MysqlApi::instance();
                if (api.query(myHandle, sql.c_str()) == 0) {
                    ok = true;
                } else {
                    err = api.error(myHandle);
                }
            } else {
                err = "Transaction or connection is closed";
            }
            if (!ok) {
                makeSqlEx(err.empty() ? "Savepoint operation failed" : err);
                return true;
            }
            baseRegs[0] = 1;
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::TcpConnect: {
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[0]);
            const uint16_t sockClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const int64_t port = asI64(baseRegs[2]);
            const int64_t timeoutMs = asI64(baseRegs[3]);
            const std::string host(StringFrame::loadFromSlots(baseRegs + 4).view());
            auto makeSockEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj && !module.classes[exClsIdx].stringFieldOffsets.empty()) {
                    StringFrame::storeToSlots(heap_.objectSlots(exObj) + module.classes[exClsIdx].stringFieldOffsets[0],
                                              StringFrame::makeFromView(msg));
                }
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            if (port <= 0 || port > 65535) {
                makeSockEx("Invalid TCP port: " + std::to_string(port));
                return true;
            }
#if defined(_WIN32)
            static bool wsaInit = []() { WSADATA wsa; return WSAStartup(MAKEWORD(2, 2), &wsa) == 0; }();
            (void)wsaInit;
#endif
            struct addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            struct addrinfo* resInfo = nullptr;
            const std::string portStr = std::to_string(port);
            if (::getaddrinfo(host.c_str(), portStr.c_str(), &hints, &resInfo) != 0 || !resInfo) {
                makeSockEx("Failed to resolve host: " + host);
                return true;
            }
            http::sock::SocketHandle fd = http::sock::kInvalid;
            int lastErr = 0;
            for (struct addrinfo* p = resInfo; p != nullptr; p = p->ai_next) {
#if defined(_WIN32)
                SOCKET s = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
                if (s == INVALID_SOCKET) continue;
                u_long nb = 1;
                ::ioctlsocket(s, FIONBIO, &nb);
                int crc = ::connect(s, p->ai_addr, static_cast<int>(p->ai_addrlen));
                if (crc == 0 || WSAGetLastError() == WSAEWOULDBLOCK) {
                    WSAPOLLFD pfd{};
                    pfd.fd = s;
                    pfd.events = POLLOUT;
                    int prc = ::WSAPoll(&pfd, 1, static_cast<int>(timeoutMs > 0 ? timeoutMs : 5000));
                    int soErr = 0;
                    int slen = sizeof(soErr);
                    if (prc > 0 && ::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &slen) == 0 && soErr == 0) {
                        u_long blk = 0;
                        ::ioctlsocket(s, FIONBIO, &blk);
                        fd = s;
                        break;
                    }
                    lastErr = soErr;
                }
                ::closesocket(s);
#else
                int s = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
                if (s < 0) continue;
                int flags = ::fcntl(s, F_GETFL, 0);
                ::fcntl(s, F_SETFL, flags | O_NONBLOCK);
                int crc = ::connect(s, p->ai_addr, p->ai_addrlen);
                if (crc == 0 || errno == EINPROGRESS) {
                    struct pollfd pfd{};
                    pfd.fd = s;
                    pfd.events = POLLOUT;
                    int prc = ::poll(&pfd, 1, static_cast<int>(timeoutMs > 0 ? timeoutMs : 5000));
                    int soErr = 0;
                    socklen_t slen = sizeof(soErr);
                    if (prc > 0 && ::getsockopt(s, SOL_SOCKET, SO_ERROR, &soErr, &slen) == 0 && soErr == 0) {
                        ::fcntl(s, F_SETFL, flags);
                        fd = s;
                        break;
                    }
                    lastErr = (prc == 0) ? ETIMEDOUT : (soErr != 0 ? soErr : errno);
                } else {
                    lastErr = errno;
                }
                ::close(s);
#endif
            }
            ::freeaddrinfo(resInfo);
            if (fd == http::sock::kInvalid) {
                makeSockEx("TCP connect failed to " + host + ":" + portStr + " (err=" + std::to_string(lastErr) + ")");
                return true;
            }
            if (sockClsIdx == 0xFFFFu || sockClsIdx >= module.classes.size()) {
                http::sock::close(fd);
                outError = "Invalid TcpSocket class index";
                return false;
            }
            ObjectHeader* sObj = heap_.allocObject(sockClsIdx, module.classes[sockClsIdx].totalSlots, HeapColor::Owned, &module);
            if (!sObj) {
                http::sock::close(fd);
                outError = "OutOfMemoryError in TcpSocket.connect";
                return false;
            }
            const uint16_t hSlot = module.classes[sockClsIdx].totalSlots > 0
                ? static_cast<uint16_t>(module.classes[sockClsIdx].totalSlots - 1) : 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t id = rt_->nextIoId++;
                rt_->tcpSockets.emplace(id, fd);
                heap_.objectSlots(sObj)[hSlot] = id;
            }
            baseRegs[0] = fromObjPtr(sObj);
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::TcpSend: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const std::string_view data = StringFrame::loadFromSlots(baseRegs + 2).view();
            auto makeSockEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj && !module.classes[exClsIdx].stringFieldOffsets.empty()) {
                    StringFrame::storeToSlots(heap_.objectSlots(exObj) + module.classes[exClsIdx].stringFieldOffsets[0],
                                              StringFrame::makeFromView(msg));
                }
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            http::sock::SocketHandle fd = http::sock::kInvalid;
            if (obj && obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0) {
                const uint64_t id = heap_.objectSlots(obj)[module.classes[obj->classIdx].totalSlots - 1];
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->tcpSockets.find(id); it != rt_->tcpSockets.end()) fd = it->second;
            }
            if (fd == http::sock::kInvalid) {
                makeSockEx("TcpSocket is closed");
                return true;
            }
            size_t totalSent = 0;
            while (totalSent < data.size()) {
#if defined(_WIN32)
                const int n = ::send(fd, data.data() + totalSent, static_cast<int>(data.size() - totalSent), 0);
#else
                const ssize_t n = ::send(fd, data.data() + totalSent, data.size() - totalSent, 0);
#endif
                if (n <= 0) {
                    makeSockEx("TcpSocket.send failed");
                    return true;
                }
                totalSent += static_cast<size_t>(n);
            }
            baseRegs[0] = static_cast<uint64_t>(totalSent);
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::TcpRecv: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const int64_t reqBytes = asI64(baseRegs[2]);
            const size_t maxBytes = static_cast<size_t>(std::clamp<int64_t>(reqBytes, 1, 65536));
            auto makeSockEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj && !module.classes[exClsIdx].stringFieldOffsets.empty()) {
                    StringFrame::storeToSlots(heap_.objectSlots(exObj) + module.classes[exClsIdx].stringFieldOffsets[0],
                                              StringFrame::makeFromView(msg));
                }
                StringFrame::storeToSlots(baseRegs, StringFrame::makeStatic("", 0));
                baseRegs[ir::kStringSlots] = fromObjPtr(exObj);
            };
            http::sock::SocketHandle fd = http::sock::kInvalid;
            if (obj && obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0) {
                const uint64_t id = heap_.objectSlots(obj)[module.classes[obj->classIdx].totalSlots - 1];
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->tcpSockets.find(id); it != rt_->tcpSockets.end()) fd = it->second;
            }
            if (fd == http::sock::kInvalid) {
                makeSockEx("TcpSocket is closed");
                return true;
            }
            std::string buf(maxBytes, '\0');
#if defined(_WIN32)
            const int n = ::recv(fd, buf.data(), static_cast<int>(maxBytes), 0);
#else
            const ssize_t n = ::recv(fd, buf.data(), maxBytes, 0);
#endif
            if (n < 0) {
                makeSockEx("TcpSocket.recv failed");
                return true;
            }
            buf.resize(static_cast<size_t>(n));
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(buf));
            baseRegs[ir::kStringSlots] = 0;
            return true;
        }
        case HostFuncId::TcpSendBytes: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            auto* arr = reinterpret_cast<ArrayHeader*>(asObjPtr(baseRegs[2]));
            auto makeSockEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj && !module.classes[exClsIdx].stringFieldOffsets.empty()) {
                    StringFrame::storeToSlots(heap_.objectSlots(exObj) + module.classes[exClsIdx].stringFieldOffsets[0],
                                              StringFrame::makeFromView(msg));
                }
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            http::sock::SocketHandle fd = http::sock::kInvalid;
            if (obj && obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0) {
                const uint64_t id = heap_.objectSlots(obj)[module.classes[obj->classIdx].totalSlots - 1];
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->tcpSockets.find(id); it != rt_->tcpSockets.end()) fd = it->second;
            }
            if (fd == http::sock::kInvalid) {
                makeSockEx("TcpSocket is closed");
                return true;
            }
            std::vector<uint8_t> raw;
            if (arr && arr->length > 0) {
                raw.resize(arr->length);
                const uint64_t* slots = heap_.arrayData(arr);
                for (uint64_t i = 0; i < arr->length; ++i) {
                    raw[i] = static_cast<uint8_t>(slots[i] & 0xFFu);
                }
            }
            size_t totalSent = 0;
            while (totalSent < raw.size()) {
#if defined(_WIN32)
                const int n = ::send(fd, reinterpret_cast<const char*>(raw.data() + totalSent),
                                     static_cast<int>(raw.size() - totalSent), 0);
#else
                const ssize_t n = ::send(fd, raw.data() + totalSent, raw.size() - totalSent, 0);
#endif
                if (n <= 0) {
                    makeSockEx("TcpSocket.sendBytes failed");
                    return true;
                }
                totalSent += static_cast<size_t>(n);
            }
            baseRegs[0] = static_cast<uint64_t>(totalSent);
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::TcpRecvBytes: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const int64_t reqBytes = asI64(baseRegs[2]);
            const size_t maxBytes = static_cast<size_t>(std::clamp<int64_t>(reqBytes, 1, 65536));
            auto makeSockEx = [&](std::string_view msg) {
                ObjectHeader* exObj = (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Owned, &module)
                    : nullptr;
                if (exObj && !module.classes[exClsIdx].stringFieldOffsets.empty()) {
                    StringFrame::storeToSlots(heap_.objectSlots(exObj) + module.classes[exClsIdx].stringFieldOffsets[0],
                                              StringFrame::makeFromView(msg));
                }
                baseRegs[0] = 0;
                baseRegs[1] = fromObjPtr(exObj);
            };
            http::sock::SocketHandle fd = http::sock::kInvalid;
            if (obj && obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0) {
                const uint64_t id = heap_.objectSlots(obj)[module.classes[obj->classIdx].totalSlots - 1];
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->tcpSockets.find(id); it != rt_->tcpSockets.end()) fd = it->second;
            }
            if (fd == http::sock::kInvalid) {
                makeSockEx("TcpSocket is closed");
                return true;
            }
            std::vector<uint8_t> buf(maxBytes, 0u);
#if defined(_WIN32)
            const int n = ::recv(fd, reinterpret_cast<char*>(buf.data()), static_cast<int>(maxBytes), 0);
#else
            const ssize_t n = ::recv(fd, buf.data(), maxBytes, 0);
#endif
            if (n < 0) {
                makeSockEx("TcpSocket.recvBytes failed");
                return true;
            }
            ArrayHeader* arr = heap_.allocArray(static_cast<uint64_t>(n), 1, false, HeapColor::Safe, false);
            uint64_t* slots = heap_.arrayData(arr);
            for (int64_t i = 0; i < static_cast<int64_t>(n); ++i) {
                slots[i] = static_cast<uint64_t>(buf[static_cast<size_t>(i)]);
            }
            baseRegs[0] = fromObjPtr(&arr->header);
            baseRegs[1] = 0;
            return true;
        }
        case HostFuncId::PackedToBytes: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj || obj->classIdx >= module.classes.size()) {
                outError = "NullPointerException in packed frame toBytes";
                return false;
            }
            const auto& meta = module.classes[obj->classIdx];
            const uint64_t byteLen = meta.packedByteSize;
            ArrayHeader* arr = heap_.allocArray(byteLen, 1, false, HeapColor::Safe, false);
            const auto* raw = reinterpret_cast<const uint8_t*>(heap_.objectSlots(obj));
            uint64_t* slots = heap_.arrayData(arr);
            for (uint64_t i = 0; i < byteLen; ++i) {
                slots[i] = static_cast<uint64_t>(raw[i]);
            }
            baseRegs[0] = fromObjPtr(&arr->header);
            return true;
        }
        case HostFuncId::PackedFromBytes: {
            const uint16_t clsIdx = static_cast<uint16_t>(baseRegs[0]);
            auto* arr = reinterpret_cast<ArrayHeader*>(asObjPtr(baseRegs[1]));
            const bool allocOwned = (baseRegs[2] != 0);
            if (clsIdx >= module.classes.size()) {
                outError = "InvalidClassIndexError in packed frame fromBytes";
                return false;
            }
            const auto& meta = module.classes[clsIdx];
            ObjectHeader* obj = heap_.allocObject(
                clsIdx, meta.totalSlots, allocOwned ? HeapColor::Owned : HeapColor::Safe, &module);
            if (arr && arr->length > 0 && meta.packedByteSize > 0) {
                auto* dstRaw = reinterpret_cast<uint8_t*>(heap_.objectSlots(obj));
                const uint64_t* slots = heap_.arrayData(arr);
                const size_t n = std::min<size_t>(static_cast<size_t>(arr->length), static_cast<size_t>(meta.packedByteSize));
                for (size_t i = 0; i < n; ++i) {
                    dstRaw[i] = static_cast<uint8_t>(slots[i] & 0xFFu);
                }
            }
            baseRegs[0] = fromObjPtr(obj);
            return true;
        }
        case HostFuncId::TcpIsOpen: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            bool open = false;
            if (obj && obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0) {
                const uint64_t id = heap_.objectSlots(obj)[module.classes[obj->classIdx].totalSlots - 1];
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                open = rt_->tcpSockets.contains(id);
            }
            baseRegs[0] = open ? 1u : 0u;
            return true;
        }
        case HostFuncId::TcpClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj && obj->classIdx < module.classes.size() && module.classes[obj->classIdx].totalSlots > 0) {
                const uint16_t hSlot = static_cast<uint16_t>(module.classes[obj->classIdx].totalSlots - 1);
                const uint64_t id = heap_.objectSlots(obj)[hSlot];
                http::sock::SocketHandle fd = http::sock::kInvalid;
                {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    if (auto it = rt_->tcpSockets.find(id); it != rt_->tcpSockets.end()) {
                        fd = it->second;
                        rt_->tcpSockets.erase(it);
                    }
                }
                if (fd != http::sock::kInvalid) {
                    http::sock::close(fd);
                }
                heap_.objectSlots(obj)[hSlot] = 0;
            }
            return true;
        }
        case HostFuncId::ConsoleReadLine: {
            std::istream& in = activeInput_ ? *activeInput_ : std::cin;
            std::string line;
            if (in.peek() == '\n') in.get();
            std::getline(in, line);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(line));
            return true;
        }
        case HostFuncId::ConsoleReadInt:
        case HostFuncId::ConsoleReadLong:
        case HostFuncId::ConsoleReadDouble:
        case HostFuncId::ConsoleReadBool: {
            auto throwConsoleEx = [&](std::string msg) -> bool {
                if (outException) {
                    uint16_t exClsIdx = 0xFFFFu;
                    for (uint16_t ci = 0; ci < module.classes.size(); ++ci) {
                        if (module.classes[ci].name == "IllegalStateException") { exClsIdx = ci; break; }
                        if (module.classes[ci].name == "RuntimeException" || module.classes[ci].name == "Exception") {
                            exClsIdx = ci;
                        }
                    }
                    if (exClsIdx != 0xFFFFu && exClsIdx < module.classes.size()) {
                        ObjectHeader* exObj = heap_.allocObject(
                            exClsIdx, module.classes[exClsIdx].totalSlots,
                            (!ctx.arena.arenas.empty()) ? HeapColor::Arena : ((ctx.isWorker || (ctx.frameCount > 0 && ctx.frames[ctx.frameCount - 1].fn && ctx.frames[ctx.frameCount - 1].fn->isNoGc)) ? HeapColor::Owned : HeapColor::Safe), &module);
                        if (exObj && !module.classes[exClsIdx].stringFieldOffsets.empty()) {
                            const uint16_t msgOff = module.classes[exClsIdx].stringFieldOffsets[0];
                            StringFrame::storeToSlots(heap_.objectSlots(exObj) + msgOff,
                                                      StringFrame::makeFromView(msg));
                        }
                        *outException = exObj;
                    }
                }
                outError = std::move(msg);
                return false;
            };
            const HostFuncId fid = static_cast<HostFuncId>(hostId);
            std::istream& in = activeInput_ ? *activeInput_ : std::cin;
            std::string tok;
            if (!(in >> tok)) {
                return throwConsoleEx(fid == HostFuncId::ConsoleReadBool
                    ? "FormatException: unexpected end of input"
                    : "NumberFormatException: unexpected end of input");
            }
            if (fid == HostFuncId::ConsoleReadDouble) {
                double v = 0.0;
                const auto [ptr, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), v);
                if (ec != std::errc{} || ptr != tok.data() + tok.size()) {
                    return throwConsoleEx("NumberFormatException: invalid double '" + tok + "'");
                }
                baseRegs[0] = fromF64(v);
                return true;
            }
            if (fid == HostFuncId::ConsoleReadBool) {
                if (tok != "true" && tok != "1" && tok != "false" && tok != "0") {
                    return throwConsoleEx("FormatException: invalid boolean '" + tok + "'");
                }
                baseRegs[0] = (tok == "true" || tok == "1") ? 1u : 0u;
                return true;
            }
            int64_t v = 0;
            const auto [ptr, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), v);
            if (ec != std::errc{} || ptr != tok.data() + tok.size()) {
                return throwConsoleEx("NumberFormatException: invalid integer '" + tok + "'");
            }
            baseRegs[0] = fromI64(v);
            return true;
        }
        case HostFuncId::PrintWriterNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in PrintWriter"; return false; }
            StringFrame pSf = StringFrame::loadFromSlots(baseRegs + 1);
            const std::string p(pSf.view());
            pSf.destroy();
            const bool append = (baseRegs[1 + ir::kStringSlots] != 0);
            const auto mode = append ? (std::ios::out | std::ios::app) : (std::ios::out | std::ios::trunc);
            auto ofs = std::make_unique<std::ofstream>(p, mode);
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextIoId++;
            rt_->printWriters.emplace(id, std::move(ofs));
            heap_.objectSlots(obj)[0] = id;
            return true;
        }
        case HostFuncId::PrintWriterPrint:
        case HostFuncId::PrintWriterPrintln: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in PrintWriter"; return false; }
            const int64_t typeTag = asI64(baseRegs[1]);
            std::string outText;
            if (typeTag == 3) {
                StringFrame sf = StringFrame::loadFromSlots(baseRegs + 2);
                outText.assign(sf.view());
                sf.destroy();
            } else if (typeTag == 1) {
                char buf[64];
                outText.assign(formatDoubleBuf(asF64(baseRegs[2]), buf, sizeof(buf)));
            } else if (typeTag == 2) {
                outText = (baseRegs[2] != 0) ? "true" : "false";
            } else {
                outText = std::to_string(asI64(baseRegs[2]));
            }
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            if (auto it = rt_->printWriters.find(heap_.objectSlots(obj)[0]); it != rt_->printWriters.end() && it->second && it->second->is_open()) {
                *(it->second) << outText;
                if (static_cast<HostFuncId>(hostId) == HostFuncId::PrintWriterPrintln) {
                    *(it->second) << '\n';
                }
            }
            return true;
        }
        case HostFuncId::PrintWriterFlush: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) return true;
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            if (auto it = rt_->printWriters.find(heap_.objectSlots(obj)[0]); it != rt_->printWriters.end() && it->second) {
                it->second->flush();
            }
            return true;
        }
        case HostFuncId::PrintWriterClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    rt_->printWriters.erase(id);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            return true;
        }
        case HostFuncId::ScannerNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in Scanner"; return false; }
            StringFrame sSf = StringFrame::loadFromSlots(baseRegs + 1);
            const std::string src(sSf.view());
            sSf.destroy();
            const bool fromFile = (baseRegs[1 + ir::kStringSlots] != 0);
            auto sb = std::make_shared<ConcurrencyRuntime::ScannerBox>();
            if (fromFile) {
                auto ifs = std::make_unique<std::ifstream>(src);
                sb->stream = ifs.get();
                sb->ownedStream = std::move(ifs);
            } else if (!src.empty()) {
                auto iss = std::make_unique<std::istringstream>(src);
                sb->stream = iss.get();
                sb->ownedStream = std::move(iss);
            } else {
                sb->stream = activeInput_ ? activeInput_ : &std::cin;
            }
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextIoId++;
            rt_->scanners.emplace(id, std::move(sb));
            heap_.objectSlots(obj)[0] = id;
            return true;
        }
        case HostFuncId::ScannerHasNext: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in Scanner.hasNext"; return false; }
            std::shared_ptr<ConcurrencyRuntime::ScannerBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->scanners.find(heap_.objectSlots(obj)[0]); it != rt_->scanners.end()) sb = it->second;
            }
            bool has = false;
            if (sb && !sb->closed && sb->stream) {
                *(sb->stream) >> std::ws;
                has = (sb->stream->peek() != std::char_traits<char>::eof());
            }
            baseRegs[0] = has ? 1u : 0u;
            return true;
        }
        case HostFuncId::ScannerNext: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in Scanner.next"; return false; }
            std::shared_ptr<ConcurrencyRuntime::ScannerBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->scanners.find(heap_.objectSlots(obj)[0]); it != rt_->scanners.end()) sb = it->second;
            }
            std::string tok;
            if (sb && !sb->closed && sb->stream) *(sb->stream) >> tok;
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(tok));
            return true;
        }
        case HostFuncId::ScannerNextLine: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in Scanner.nextLine"; return false; }
            std::shared_ptr<ConcurrencyRuntime::ScannerBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->scanners.find(heap_.objectSlots(obj)[0]); it != rt_->scanners.end()) sb = it->second;
            }
            std::string line;
            if (sb && !sb->closed && sb->stream) {
                if (sb->stream->peek() == '\n') sb->stream->get();
                std::getline(*(sb->stream), line);
                if (!line.empty() && line.back() == '\r') line.pop_back();
            }
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(line));
            return true;
        }
        case HostFuncId::ScannerNextInt:
        case HostFuncId::ScannerNextLong: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in Scanner"; return false; }
            std::shared_ptr<ConcurrencyRuntime::ScannerBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->scanners.find(heap_.objectSlots(obj)[0]); it != rt_->scanners.end()) sb = it->second;
            }
            int64_t v = 0;
            if (sb && !sb->closed && sb->stream) *(sb->stream) >> v;
            baseRegs[0] = fromI64(v);
            return true;
        }
        case HostFuncId::ScannerNextDouble: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in Scanner.nextDouble"; return false; }
            std::shared_ptr<ConcurrencyRuntime::ScannerBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->scanners.find(heap_.objectSlots(obj)[0]); it != rt_->scanners.end()) sb = it->second;
            }
            double v = 0.0;
            if (sb && !sb->closed && sb->stream) *(sb->stream) >> v;
            baseRegs[0] = fromF64(v);
            return true;
        }
        case HostFuncId::ScannerNextBool: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in Scanner.nextBool"; return false; }
            std::shared_ptr<ConcurrencyRuntime::ScannerBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->scanners.find(heap_.objectSlots(obj)[0]); it != rt_->scanners.end()) sb = it->second;
            }
            std::string tok;
            if (sb && !sb->closed && sb->stream) *(sb->stream) >> tok;
            baseRegs[0] = (tok == "true" || tok == "1") ? 1u : 0u;
            return true;
        }
        case HostFuncId::ScannerClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    rt_->scanners.erase(id);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            return true;
        }
        case HostFuncId::MathSqrt: {
            baseRegs[0] = fromF64(std::sqrt(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathCbrt: {
            baseRegs[0] = fromF64(std::cbrt(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathPow: {
            baseRegs[0] = fromF64(std::pow(asF64(baseRegs[0]), asF64(baseRegs[1])));
            return true;
        }
        case HostFuncId::MathExp: {
            baseRegs[0] = fromF64(std::exp(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathLog: {
            baseRegs[0] = fromF64(std::log(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathLog10: {
            baseRegs[0] = fromF64(std::log10(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathLog2: {
            baseRegs[0] = fromF64(std::log2(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathFloor: {
            baseRegs[0] = fromF64(std::floor(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathCeil: {
            baseRegs[0] = fromF64(std::ceil(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathRound: {
            baseRegs[0] = fromI64(static_cast<int64_t>(std::llround(asF64(baseRegs[0]))));
            return true;
        }
        case HostFuncId::MathSin: {
            baseRegs[0] = fromF64(std::sin(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathCos: {
            baseRegs[0] = fromF64(std::cos(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathTan: {
            baseRegs[0] = fromF64(std::tan(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathAsin: {
            baseRegs[0] = fromF64(std::asin(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathAcos: {
            baseRegs[0] = fromF64(std::acos(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathAtan: {
            baseRegs[0] = fromF64(std::atan(asF64(baseRegs[0])));
            return true;
        }
        case HostFuncId::MathAtan2: {
            baseRegs[0] = fromF64(std::atan2(asF64(baseRegs[0]), asF64(baseRegs[1])));
            return true;
        }
        case HostFuncId::MathHypot: {
            baseRegs[0] = fromF64(std::hypot(asF64(baseRegs[0]), asF64(baseRegs[1])));
            return true;
        }
        case HostFuncId::MathRandom: {
            thread_local std::mt19937_64 rng(std::random_device{}());
            thread_local std::uniform_real_distribution<double> dist(0.0, 1.0);
            baseRegs[0] = fromF64(dist(rng));
            return true;
        }
        case HostFuncId::StringTrim: {
            StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            const std::string trimmed(http::trimView(sf.view()));
            sf.destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(trimmed));
            return true;
        }
        case HostFuncId::StringCharAt: {
            StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            const int64_t idx = asI64(baseRegs[ir::kStringSlots]);
            const std::string_view sv = sf.view();
            std::string ch;
            if (idx >= 0 && static_cast<size_t>(idx) < sv.size()) {
                ch.push_back(sv[static_cast<size_t>(idx)]);
            }
            sf.destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(ch));
            return true;
        }
        case HostFuncId::StringCharCodeAt: {
            StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            const int64_t idx = asI64(baseRegs[ir::kStringSlots]);
            const std::string_view sv = sf.view();
            int64_t code = -1;
            if (idx >= 0 && static_cast<size_t>(idx) < sv.size()) {
                code = static_cast<unsigned char>(sv[static_cast<size_t>(idx)]);
            }
            sf.destroy();
            baseRegs[0] = fromI64(code);
            return true;
        }
        case HostFuncId::StringSubstring: {
            StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            int64_t start = asI64(baseRegs[ir::kStringSlots]);
            int64_t end = asI64(baseRegs[ir::kStringSlots + 1]);
            const std::string_view sv = sf.view();
            const int64_t n = static_cast<int64_t>(sv.size());
            if (start < 0) start = 0;
            if (start > n) start = n;
            if (end < 0 || end > n) end = n;
            std::string sub;
            if (end > start) {
                sub.assign(sv.substr(static_cast<size_t>(start), static_cast<size_t>(end - start)));
            }
            sf.destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(sub));
            return true;
        }
        case HostFuncId::StringIndexOf: {
            StringFrame sSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame nSf = StringFrame::loadFromSlots(baseRegs + ir::kStringSlots);
            const size_t pos = sSf.view().find(nSf.view());
            sSf.destroy();
            nSf.destroy();
            baseRegs[0] = fromI64(pos == std::string_view::npos ? -1 : static_cast<int64_t>(pos));
            return true;
        }
        case HostFuncId::StringStartsWith:
        case HostFuncId::StringEndsWith: {
            StringFrame sSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame aSf = StringFrame::loadFromSlots(baseRegs + ir::kStringSlots);
            const bool res = (static_cast<HostFuncId>(hostId) == HostFuncId::StringStartsWith)
                ? sSf.view().starts_with(aSf.view())
                : sSf.view().ends_with(aSf.view());
            sSf.destroy();
            aSf.destroy();
            baseRegs[0] = res ? 1u : 0u;
            return true;
        }
        case HostFuncId::StringToLower:
        case HostFuncId::StringToUpper: {
            StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            const bool toUpper = (static_cast<HostFuncId>(hostId) == HostFuncId::StringToUpper);
            std::string out(sf.view());
            for (char& ch : out) {
                const unsigned char uch = static_cast<unsigned char>(ch);
                ch = static_cast<char>(toUpper ? std::toupper(uch) : std::tolower(uch));
            }
            sf.destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(out));
            return true;
        }
        case HostFuncId::StringIsEmpty: {
            StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            const bool empty = sf.view().empty();
            sf.destroy();
            baseRegs[0] = empty ? 1u : 0u;
            return true;
        }
        case HostFuncId::StringIsBlank: {
            StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            const bool blank = http::trimView(sf.view()).empty();
            sf.destroy();
            baseRegs[0] = blank ? 1u : 0u;
            return true;
        }
        case HostFuncId::StringContains: {
            StringFrame sSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame aSf = StringFrame::loadFromSlots(baseRegs + ir::kStringSlots);
            const bool res = (sSf.view().find(aSf.view()) != std::string_view::npos);
            sSf.destroy();
            aSf.destroy();
            baseRegs[0] = res ? 1u : 0u;
            return true;
        }
        case HostFuncId::StringLastIndexOf: {
            StringFrame sSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame aSf = StringFrame::loadFromSlots(baseRegs + ir::kStringSlots);
            const size_t pos = sSf.view().rfind(aSf.view());
            sSf.destroy();
            aSf.destroy();
            baseRegs[0] = fromI64(pos == std::string_view::npos ? -1 : static_cast<int64_t>(pos));
            return true;
        }
        case HostFuncId::StringEqualsIgnoreCase: {
            StringFrame sSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame aSf = StringFrame::loadFromSlots(baseRegs + ir::kStringSlots);
            const std::string_view a = sSf.view();
            const std::string_view b = aSf.view();
            bool eq = (a.size() == b.size());
            if (eq) {
                for (size_t i = 0; i < a.size(); ++i) {
                    if (std::tolower(static_cast<unsigned char>(a[i])) !=
                        std::tolower(static_cast<unsigned char>(b[i]))) {
                        eq = false;
                        break;
                    }
                }
            }
            sSf.destroy();
            aSf.destroy();
            baseRegs[0] = eq ? 1u : 0u;
            return true;
        }
        case HostFuncId::StringRepeat: {
            StringFrame sf = StringFrame::loadFromSlots(baseRegs);
            const int64_t count = asI64(baseRegs[ir::kStringSlots]);
            const std::string_view sv = sf.view();
            std::string out;
            if (count > 0 && !sv.empty()) {
                out.reserve(sv.size() * static_cast<size_t>(count));
                for (int64_t i = 0; i < count; ++i) out.append(sv);
            }
            sf.destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(out));
            return true;
        }
        case HostFuncId::StringReplace: {
            StringFrame sSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame oSf = StringFrame::loadFromSlots(baseRegs + ir::kStringSlots);
            StringFrame nSf = StringFrame::loadFromSlots(baseRegs + 2 * ir::kStringSlots);
            const std::string_view src = sSf.view();
            const std::string_view from = oSf.view();
            const std::string_view to = nSf.view();
            std::string out;
            if (from.empty()) {
                out.assign(src);
            } else {
                size_t pos = 0;
                while (true) {
                    const size_t found = src.find(from, pos);
                    if (found == std::string_view::npos) {
                        out.append(src.substr(pos));
                        break;
                    }
                    out.append(src.substr(pos, found - pos));
                    out.append(to);
                    pos = found + from.size();
                }
            }
            sSf.destroy();
            oSf.destroy();
            nSf.destroy();
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(out));
            return true;
        }
        case HostFuncId::StringSplit: {
            StringFrame sSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame dSf = StringFrame::loadFromSlots(baseRegs + ir::kStringSlots);
            const std::string_view src = sSf.view();
            const std::string_view delim = dSf.view();
            std::vector<std::string_view> parts;
            if (delim.empty()) {
                parts.push_back(src);
            } else {
                size_t pos = 0;
                while (true) {
                    const size_t found = src.find(delim, pos);
                    if (found == std::string_view::npos) {
                        parts.push_back(src.substr(pos));
                        break;
                    }
                    parts.push_back(src.substr(pos, found - pos));
                    pos = found + delim.size();
                }
            }
            ArrayHeader* arr = heap_.allocArray(
                static_cast<uint64_t>(parts.size()), ir::kStringSlots,
                true, HeapColor::Safe, false, nullptr);
            if (!arr) {
                sSf.destroy();
                dSf.destroy();
                outError = "OutOfMemoryError in string.split";
                return false;
            }
            uint64_t* data = heap_.arrayData(arr);
            for (size_t i = 0; i < parts.size(); ++i) {
                StringFrame::storeToSlots(data + i * ir::kStringSlots, StringFrame::makeFromView(parts[i]));
            }
            sSf.destroy();
            dSf.destroy();
            baseRegs[0] = fromObjPtr(&arr->header);
            return true;
        }
        case HostFuncId::TimeNowMillis: {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            baseRegs[0] = fromI64(static_cast<int64_t>(ms));
            return true;
        }
        case HostFuncId::TimeNowNanos: {
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            baseRegs[0] = fromI64(static_cast<int64_t>(ns));
            return true;
        }
        case HostFuncId::TimeSleepMillis: {
            const int64_t ms = asI64(baseRegs[0]);
            if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            return true;
        }
        case HostFuncId::MutexNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in MutexLock"; return false; }
            auto mtx = std::make_shared<std::mutex>();
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextIoId++;
            rt_->mutexes.emplace(id, std::move(mtx));
            heap_.objectSlots(obj)[0] = id;
            return true;
        }
        case HostFuncId::MutexAcquire: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in MutexLock.acquire"; return false; }
            std::shared_ptr<std::mutex> mtx;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->mutexes.find(heap_.objectSlots(obj)[0]); it != rt_->mutexes.end()) mtx = it->second;
            }
            if (mtx) mtx->lock();
            return true;
        }
        case HostFuncId::MutexRelease: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in MutexLock.release"; return false; }
            std::shared_ptr<std::mutex> mtx;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->mutexes.find(heap_.objectSlots(obj)[0]); it != rt_->mutexes.end()) mtx = it->second;
            }
            if (mtx) mtx->unlock();
            return true;
        }
        case HostFuncId::MutexTryAcquire: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in MutexLock.tryAcquire"; return false; }
            std::shared_ptr<std::mutex> mtx;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->mutexes.find(heap_.objectSlots(obj)[0]); it != rt_->mutexes.end()) mtx = it->second;
            }
            baseRegs[0] = (mtx && mtx->try_lock()) ? 1u : 0u;
            return true;
        }
        case HostFuncId::MutexFree: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    rt_->mutexes.erase(id);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            return true;
        }
        case HostFuncId::ValueHashCode: {
            const bool isStr = (baseRegs[0] != 0);
            if (isStr) {
                StringFrame sf = StringFrame::loadFromSlots(baseRegs + 1);
                uint64_t h = 14695981039346656037ULL;
                for (unsigned char c : sf.view()) {
                    h ^= c;
                    h *= 1099511628211ULL;
                }
                sf.destroy();
                baseRegs[0] = fromI64(static_cast<int64_t>(h));
            } else {
                uint64_t x = baseRegs[1];
                x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
                x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
                x = x ^ (x >> 31);
                baseRegs[0] = fromI64(static_cast<int64_t>(x));
            }
            return true;
        }
        case HostFuncId::ObjectDefaultToString: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) {
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView("null"));
                return true;
            }
            const std::string_view clsName = (obj->classIdx < module.classes.size())
                ? std::string_view(module.classes[obj->classIdx].name)
                : std::string_view("Object");
            char buf[64];
            std::snprintf(buf, sizeof(buf), "@0x%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(obj)));
            std::string res(clsName);
            res.append(buf);
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(res));
            return true;
        }
        case HostFuncId::StringCompare: {
            using ir::kStringSlots;
            StringFrame a = StringFrame::loadFromSlots(baseRegs);
            StringFrame b = StringFrame::loadFromSlots(baseRegs + kStringSlots);
            const int cmp = a.view().compare(b.view());
            a.destroy();
            b.destroy();
            baseRegs[0] = fromI64(cmp < 0 ? -1 : (cmp > 0 ? 1 : 0));
            return true;
        }
        case HostFuncId::TimeEpochToParts: {
            const int64_t ms = asI64(baseRegs[0]);
            const bool utc = (baseRegs[1] != 0);
            int64_t sec = ms / 1000;
            int64_t rem = ms % 1000;
            if (rem < 0) { rem += 1000; sec -= 1; }
            std::time_t tt = static_cast<std::time_t>(sec);
            std::tm tmBuf{};
#ifdef _WIN32
            if (utc) gmtime_s(&tmBuf, &tt);
            else     localtime_s(&tmBuf, &tt);
#else
            if (utc) gmtime_r(&tt, &tmBuf);
            else     localtime_r(&tt, &tmBuf);
#endif
            ArrayHeader* arr = heap_.allocArray(9, 1, false, HeapColor::Safe, false);
            if (!arr) { outError = "OutOfMemoryError in Time.epochToParts"; return false; }
            uint64_t* data = heap_.arrayData(arr);
            data[0] = fromI64(tmBuf.tm_year + 1900);
            data[1] = fromI64(tmBuf.tm_mon + 1);
            data[2] = fromI64(tmBuf.tm_mday);
            data[3] = fromI64(tmBuf.tm_hour);
            data[4] = fromI64(tmBuf.tm_min);
            data[5] = fromI64(tmBuf.tm_sec);
            data[6] = fromI64(rem);
            data[7] = fromI64(tmBuf.tm_wday);
            data[8] = fromI64(tmBuf.tm_yday + 1);
            baseRegs[0] = fromObjPtr(reinterpret_cast<ObjectHeader*>(arr));
            return true;
        }
        case HostFuncId::TimePartsToEpoch: {
            std::tm tmBuf{};
            tmBuf.tm_year = static_cast<int>(asI64(baseRegs[0])) - 1900;
            tmBuf.tm_mon  = static_cast<int>(asI64(baseRegs[1])) - 1;
            tmBuf.tm_mday = static_cast<int>(asI64(baseRegs[2]));
            tmBuf.tm_hour = static_cast<int>(asI64(baseRegs[3]));
            tmBuf.tm_min  = static_cast<int>(asI64(baseRegs[4]));
            tmBuf.tm_sec  = static_cast<int>(asI64(baseRegs[5]));
            tmBuf.tm_isdst = -1;
            const int64_t ms = asI64(baseRegs[6]);
            const bool utc = (baseRegs[7] != 0);
            std::time_t tt = 0;
#ifdef _WIN32
            tt = utc ? _mkgmtime(&tmBuf) : std::mktime(&tmBuf);
#else
            tt = utc ? timegm(&tmBuf) : std::mktime(&tmBuf);
#endif
            baseRegs[0] = fromI64(static_cast<int64_t>(tt) * 1000LL + ms);
            return true;
        }
        case HostFuncId::TimeLocalOffsetSec: {
            std::time_t now = std::time(nullptr);
            std::tm utcTm{};
            std::tm locTm{};
#ifdef _WIN32
            gmtime_s(&utcTm, &now);
            localtime_s(&locTm, &now);
            const std::time_t utcEpoch = _mkgmtime(&utcTm);
            const std::time_t locEpoch = _mkgmtime(&locTm);
#else
            gmtime_r(&now, &utcTm);
            localtime_r(&now, &locTm);
            const std::time_t utcEpoch = timegm(&utcTm);
            const std::time_t locEpoch = timegm(&locTm);
#endif
            baseRegs[0] = fromI64(static_cast<int64_t>(locEpoch - utcEpoch));
            return true;
        }
        case HostFuncId::ProcessExec:
        case HostFuncId::ProcessRun:
        case HostFuncId::ArchiveRun: {
            using ir::kStringSlots;
            auto makeStrArr = [&](const std::vector<std::string>& vals) -> bool {
                ArrayHeader* arr = heap_.allocArray(vals.size(), kStringSlots, true, HeapColor::Safe, false);
                if (!arr) { outError = "OutOfMemoryError allocating string array"; return false; }
                uint64_t* data = heap_.arrayData(arr);
                for (size_t i = 0; i < vals.size(); ++i) {
                    StringFrame::storeToSlots(data + i * kStringSlots, StringFrame::makeFromView(vals[i]));
                }
                baseRegs[0] = fromObjPtr(reinterpret_cast<ObjectHeader*>(arr));
                return true;
            };
#ifndef _WIN32
            auto runArgv = [&](const std::vector<std::string>& argv) -> std::vector<std::string> {
                int outPipe[2]{-1, -1};
                int errPipe[2]{-1, -1};
                if (pipe(outPipe) != 0 || pipe(errPipe) != 0) {
                    if (outPipe[0] >= 0) { close(outPipe[0]); close(outPipe[1]); }
                    if (errPipe[0] >= 0) { close(errPipe[0]); close(errPipe[1]); }
                    return {"-1", "", "pipe() failed"};
                }
                pid_t pid = fork();
                if (pid < 0) {
                    close(outPipe[0]); close(outPipe[1]);
                    close(errPipe[0]); close(errPipe[1]);
                    return {"-1", "", "fork() failed"};
                }
                if (pid == 0) {
                    dup2(outPipe[1], STDOUT_FILENO);
                    dup2(errPipe[1], STDERR_FILENO);
                    close(outPipe[0]); close(outPipe[1]);
                    close(errPipe[0]); close(errPipe[1]);
                    std::vector<char*> cargs;
                    cargs.reserve(argv.size() + 1);
                    for (const auto& s : argv) cargs.push_back(const_cast<char*>(s.c_str()));
                    cargs.push_back(nullptr);
                    execvp(cargs[0], cargs.data());
                    _exit(127);
                }
                close(outPipe[1]);
                close(errPipe[1]);
                auto readFd = [](int fd) -> std::string {
                    std::string buf;
                    char tmp[4096];
                    for (;;) {
                        const ssize_t n = read(fd, tmp, sizeof(tmp));
                        if (n <= 0) break;
                        buf.append(tmp, static_cast<size_t>(n));
                    }
                    close(fd);
                    return buf;
                };
                std::string outStr = readFd(outPipe[0]);
                std::string errStr = readFd(errPipe[0]);
                int status = 0;
                waitpid(pid, &status, 0);
                int code = -1;
                if (WIFEXITED(status)) code = WEXITSTATUS(status);
                else if (WIFSIGNALED(status)) code = 128 + WTERMSIG(status);
                return {std::to_string(code), std::move(outStr), std::move(errStr)};
            };
#endif
            if (hostId == static_cast<uint16_t>(HostFuncId::ProcessExec)) {
                StringFrame cmdSf = StringFrame::loadFromSlots(baseRegs);
                std::string cmd(cmdSf.view());
                cmdSf.destroy();
#ifndef _WIN32
                return makeStrArr(runArgv({"/bin/sh", "-c", cmd}));
#else
                FILE* fp = _popen(cmd.c_str(), "r");
                if (!fp) return makeStrArr({"-1", "", "_popen failed"});
                std::string outStr;
                char tmp[4096];
                while (fgets(tmp, sizeof(tmp), fp)) outStr += tmp;
                int code = _pclose(fp);
                return makeStrArr({std::to_string(code), std::move(outStr), ""});
#endif
            }
            if (hostId == static_cast<uint16_t>(HostFuncId::ProcessRun)) {
                StringFrame progSf = StringFrame::loadFromSlots(baseRegs);
                std::string prog(progSf.view());
                progSf.destroy();
                std::vector<std::string> argv{prog};
                if (auto* arr = reinterpret_cast<ArrayHeader*>(asObjPtr(baseRegs[kStringSlots]))) {
                    const uint64_t* data = heap_.arrayData(arr);
                    for (uint64_t i = 0; i < arr->length; ++i) {
                        StringFrame s = StringFrame::loadFromSlots(data + i * kStringSlots);
                        argv.emplace_back(s.view());
                    }
                }
#ifndef _WIN32
                return makeStrArr(runArgv(argv));
#else
                return makeStrArr({"-1", "", "Process.run not supported on Windows yet"});
#endif
            }
            // ArchiveRun
            StringFrame opSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame archSf = StringFrame::loadFromSlots(baseRegs + kStringSlots);
            StringFrame tgtSf = StringFrame::loadFromSlots(baseRegs + kStringSlots * 2);
            StringFrame extSf = StringFrame::loadFromSlots(baseRegs + kStringSlots * 3);
            std::string op(opSf.view()), archPath(archSf.view()), tgtPath(tgtSf.view()), extra(extSf.view());
            opSf.destroy(); archSf.destroy(); tgtSf.destroy(); extSf.destroy();
#ifndef _WIN32
            std::vector<std::string> argv;
            if (op == "zip_create") {
                argv = {"zip", "-r", "-q", archPath, tgtPath};
            } else if (op == "zip_extract") {
                std::error_code ec;
                std::filesystem::create_directories(tgtPath, ec);
                argv = {"unzip", "-o", "-q", archPath, "-d", tgtPath};
            } else if (op == "zip_list") {
                argv = {"unzip", "-Z1", archPath};
            } else if (op == "tar_create") {
                const bool gz = archPath.ends_with(".gz") || archPath.ends_with(".tgz");
                const std::string flag = gz ? "-czf" : "-cf";
                if (!extra.empty()) argv = {"tar", flag, archPath, "-C", extra, tgtPath};
                else argv = {"tar", flag, archPath, tgtPath};
            } else if (op == "tar_extract") {
                std::error_code ec;
                std::filesystem::create_directories(tgtPath, ec);
                argv = {"tar", "-xf", archPath, "-C", tgtPath};
            } else if (op == "tar_list") {
                argv = {"tar", "-tf", archPath};
            } else {
                return makeStrArr({"-1", "", "Unknown archive operation: " + op});
            }
            return makeStrArr(runArgv(argv));
#else
            return makeStrArr({"-1", "", "Archive operations not supported on Windows"});
#endif
        }
        case HostFuncId::ProcessEnvGet: {
            using ir::kStringSlots;
            StringFrame nameSf = StringFrame::loadFromSlots(baseRegs);
            std::string name(nameSf.view());
            nameSf.destroy();
            const char* val = std::getenv(name.c_str());
            const size_t len = val ? 1 : 0;
            ArrayHeader* arr = heap_.allocArray(len, kStringSlots, true, HeapColor::Safe, false);
            if (!arr) { outError = "OutOfMemoryError in Process.env"; return false; }
            if (val) {
                StringFrame::storeToSlots(heap_.arrayData(arr), StringFrame::makeFromView(val));
            }
            baseRegs[0] = fromObjPtr(reinterpret_cast<ObjectHeader*>(arr));
            return true;
        }
        case HostFuncId::ProcessEnvSet: {
            using ir::kStringSlots;
            StringFrame nameSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame valSf = StringFrame::loadFromSlots(baseRegs + kStringSlots);
            std::string name(nameSf.view()), val(valSf.view());
            nameSf.destroy(); valSf.destroy();
#ifdef _WIN32
            const bool ok = (_putenv_s(name.c_str(), val.c_str()) == 0);
#else
            const bool ok = (setenv(name.c_str(), val.c_str(), 1) == 0);
#endif
            baseRegs[0] = ok ? 1u : 0u;
            return true;
        }
        case HostFuncId::ProcessCwd: {
            std::error_code ec;
            const auto p = std::filesystem::current_path(ec);
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(ec ? "" : p.string()));
            return true;
        }
        case HostFuncId::ProcessSetCwd: {
            StringFrame pathSf = StringFrame::loadFromSlots(baseRegs);
            std::string path(pathSf.view());
            pathSf.destroy();
            std::error_code ec;
            std::filesystem::current_path(path, ec);
            baseRegs[0] = ec ? 0u : 1u;
            return true;
        }
        case HostFuncId::ProcessPid: {
#ifdef _WIN32
            baseRegs[0] = fromI64(static_cast<int64_t>(_getpid()));
#else
            baseRegs[0] = fromI64(static_cast<int64_t>(getpid()));
#endif
            return true;
        }
        case HostFuncId::ProcessExit: {
            std::exit(static_cast<int>(asI64(baseRegs[0])));
        }
        case HostFuncId::RegexIsValid: {
            StringFrame patSf = StringFrame::loadFromSlots(baseRegs);
            std::string pat(patSf.view());
            patSf.destroy();
            bool valid = true;
            try { (void)std::regex(pat); } catch (const std::regex_error&) { valid = false; }
            baseRegs[0] = valid ? 1u : 0u;
            return true;
        }
        case HostFuncId::RegexMatches:
        case HostFuncId::RegexContains: {
            using ir::kStringSlots;
            StringFrame patSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame txtSf = StringFrame::loadFromSlots(baseRegs + kStringSlots);
            std::string pat(patSf.view()), txt(txtSf.view());
            patSf.destroy(); txtSf.destroy();
            bool res = false;
            try {
                std::regex re(pat);
                res = (hostId == static_cast<uint16_t>(HostFuncId::RegexMatches))
                    ? std::regex_match(txt, re)
                    : std::regex_search(txt, re);
            } catch (const std::regex_error&) { res = false; }
            baseRegs[0] = res ? 1u : 0u;
            return true;
        }
        case HostFuncId::RegexFind:
        case HostFuncId::RegexFindAll:
        case HostFuncId::RegexSplit: {
            using ir::kStringSlots;
            StringFrame patSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame txtSf = StringFrame::loadFromSlots(baseRegs + kStringSlots);
            std::string pat(patSf.view()), txt(txtSf.view());
            patSf.destroy(); txtSf.destroy();
            std::vector<std::string> items;
            try {
                std::regex re(pat);
                if (hostId == static_cast<uint16_t>(HostFuncId::RegexFind)) {
                    std::smatch m;
                    if (std::regex_search(txt, m, re)) {
                        items.push_back(std::to_string(m.position(0)));
                        items.push_back(std::to_string(m.position(0) + m.length(0)));
                        for (size_t i = 0; i < m.size(); ++i) items.push_back(m[i].str());
                    }
                } else if (hostId == static_cast<uint16_t>(HostFuncId::RegexFindAll)) {
                    auto it = std::sregex_iterator(txt.begin(), txt.end(), re);
                    auto end = std::sregex_iterator();
                    for (; it != end; ++it) items.push_back((*it)[0].str());
                } else {
                    auto it = std::sregex_token_iterator(txt.begin(), txt.end(), re, -1);
                    auto end = std::sregex_token_iterator();
                    for (; it != end; ++it) items.push_back(it->str());
                }
            } catch (const std::regex_error&) { items.clear(); }
            ArrayHeader* arr = heap_.allocArray(items.size(), kStringSlots, true, HeapColor::Safe, false);
            if (!arr) { outError = "OutOfMemoryError in Regex"; return false; }
            uint64_t* data = heap_.arrayData(arr);
            for (size_t i = 0; i < items.size(); ++i) {
                StringFrame::storeToSlots(data + i * kStringSlots, StringFrame::makeFromView(items[i]));
            }
            baseRegs[0] = fromObjPtr(reinterpret_cast<ObjectHeader*>(arr));
            return true;
        }
        case HostFuncId::RegexReplace: {
            using ir::kStringSlots;
            StringFrame patSf = StringFrame::loadFromSlots(baseRegs);
            StringFrame txtSf = StringFrame::loadFromSlots(baseRegs + kStringSlots);
            StringFrame repSf = StringFrame::loadFromSlots(baseRegs + kStringSlots * 2);
            const bool firstOnly = (baseRegs[kStringSlots * 3] != 0);
            std::string pat(patSf.view()), txt(txtSf.view()), rep(repSf.view());
            patSf.destroy(); txtSf.destroy(); repSf.destroy();
            std::string out = txt;
            try {
                std::regex re(pat);
                const auto flags = firstOnly ? std::regex_constants::format_first_only
                                             : std::regex_constants::match_default;
                out = std::regex_replace(txt, re, rep, flags);
            } catch (const std::regex_error&) {}
            StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(out));
            return true;
        }
        case HostFuncId::KarNew: {
            const int64_t h = nextKarHandle_++;
            karHandles_[h] = core::KarArchive{};
            baseRegs[0] = fromI64(h);
            return true;
        }
        case HostFuncId::KarOpen: {
            StringFrame pathSf = StringFrame::loadFromSlots(baseRegs);
            std::string path(pathSf.view());
            pathSf.destroy();
            auto arch = core::KarArchive::readFromFile(path, nullptr);
            if (!arch) { baseRegs[0] = fromI64(-1); return true; }
            const int64_t h = nextKarHandle_++;
            karHandles_[h] = std::move(*arch);
            baseRegs[0] = fromI64(h);
            return true;
        }
        case HostFuncId::KarAddText: {
            using ir::kStringSlots;
            const int64_t h = asI64(baseRegs[0]);
            StringFrame entrySf = StringFrame::loadFromSlots(baseRegs + 1);
            StringFrame contentSf = StringFrame::loadFromSlots(baseRegs + 1 + kStringSlots);
            std::string entry(entrySf.view()), content(contentSf.view());
            entrySf.destroy(); contentSf.destroy();
            auto it = karHandles_.find(h);
            if (it == karHandles_.end()) { baseRegs[0] = 0u; return true; }
            it->second.addTextEntry(std::move(entry), content);
            baseRegs[0] = 1u;
            return true;
        }
        case HostFuncId::KarAddFile: {
            using ir::kStringSlots;
            const int64_t h = asI64(baseRegs[0]);
            StringFrame entrySf = StringFrame::loadFromSlots(baseRegs + 1);
            StringFrame diskSf = StringFrame::loadFromSlots(baseRegs + 1 + kStringSlots);
            std::string entry(entrySf.view()), disk(diskSf.view());
            entrySf.destroy(); diskSf.destroy();
            auto it = karHandles_.find(h);
            if (it == karHandles_.end()) { baseRegs[0] = 0u; return true; }
            std::ifstream in(disk, std::ios::binary);
            if (!in) { baseRegs[0] = 0u; return true; }
            std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            it->second.addEntry(std::move(entry), std::move(bytes));
            baseRegs[0] = 1u;
            return true;
        }
        case HostFuncId::KarHasEntry: {
            const int64_t h = asI64(baseRegs[0]);
            StringFrame entrySf = StringFrame::loadFromSlots(baseRegs + 1);
            std::string entry(entrySf.view());
            entrySf.destroy();
            auto it = karHandles_.find(h);
            baseRegs[0] = (it != karHandles_.end() && it->second.findEntry(entry) != nullptr) ? 1u : 0u;
            return true;
        }
        case HostFuncId::KarReadText: {
            using ir::kStringSlots;
            const int64_t h = asI64(baseRegs[0]);
            StringFrame entrySf = StringFrame::loadFromSlots(baseRegs + 1);
            std::string entry(entrySf.view());
            entrySf.destroy();
            auto it = karHandles_.find(h);
            const core::KarEntry* found = (it != karHandles_.end()) ? it->second.findEntry(entry) : nullptr;
            ArrayHeader* arr = heap_.allocArray(found ? 1 : 0, kStringSlots, true, HeapColor::Safe, false);
            if (!arr) { outError = "OutOfMemoryError in KarFile.readText"; return false; }
            if (found) {
                std::string text(found->data.begin(), found->data.end());
                StringFrame::storeToSlots(heap_.arrayData(arr), StringFrame::makeFromView(text));
            }
            baseRegs[0] = fromObjPtr(reinterpret_cast<ObjectHeader*>(arr));
            return true;
        }
        case HostFuncId::KarRemoveEntry: {
            const int64_t h = asI64(baseRegs[0]);
            StringFrame entrySf = StringFrame::loadFromSlots(baseRegs + 1);
            std::string entry(entrySf.view());
            entrySf.destroy();
            auto it = karHandles_.find(h);
            if (it == karHandles_.end()) { baseRegs[0] = 0u; return true; }
            auto& entries = it->second.entries;
            const size_t before = entries.size();
            entries.erase(std::remove_if(entries.begin(), entries.end(),
                [&](const core::KarEntry& e) { return e.path == entry; }), entries.end());
            baseRegs[0] = (entries.size() != before) ? 1u : 0u;
            return true;
        }
        case HostFuncId::KarEntries: {
            using ir::kStringSlots;
            const int64_t h = asI64(baseRegs[0]);
            auto it = karHandles_.find(h);
            const size_t n = (it != karHandles_.end()) ? it->second.entries.size() : 0;
            ArrayHeader* arr = heap_.allocArray(n, kStringSlots, true, HeapColor::Safe, false);
            if (!arr) { outError = "OutOfMemoryError in KarFile.entries"; return false; }
            if (it != karHandles_.end()) {
                uint64_t* data = heap_.arrayData(arr);
                for (size_t i = 0; i < n; ++i) {
                    StringFrame::storeToSlots(data + i * kStringSlots, StringFrame::makeFromView(it->second.entries[i].path));
                }
            }
            baseRegs[0] = fromObjPtr(reinterpret_cast<ObjectHeader*>(arr));
            return true;
        }
        case HostFuncId::KarSave: {
            const int64_t h = asI64(baseRegs[0]);
            StringFrame pathSf = StringFrame::loadFromSlots(baseRegs + 1);
            std::string path(pathSf.view());
            pathSf.destroy();
            auto it = karHandles_.find(h);
            if (it == karHandles_.end()) { baseRegs[0] = 0u; return true; }
            baseRegs[0] = it->second.writeToFile(path, nullptr) ? 1u : 0u;
            return true;
        }
        case HostFuncId::KarExtract: {
            const int64_t h = asI64(baseRegs[0]);
            StringFrame destSf = StringFrame::loadFromSlots(baseRegs + 1);
            std::string dest(destSf.view());
            destSf.destroy();
            auto it = karHandles_.find(h);
            if (it == karHandles_.end()) { baseRegs[0] = 0u; return true; }
            std::error_code ec;
            const std::filesystem::path base = std::filesystem::weakly_canonical(dest, ec);
            if (ec) { std::filesystem::create_directories(dest, ec); }
            const std::filesystem::path root = std::filesystem::path(dest);
            std::filesystem::create_directories(root, ec);
            bool ok = true;
            for (const auto& e : it->second.entries) {
                const std::filesystem::path rel(e.path);
                if (rel.is_absolute()) { ok = false; break; }
                bool bad = false;
                for (const auto& part : rel) {
                    if (part == "..") { bad = true; break; }
                }
                if (bad) { ok = false; break; }
                const std::filesystem::path full = root / rel;
                if (full.has_parent_path()) std::filesystem::create_directories(full.parent_path(), ec);
                std::ofstream out(full, std::ios::binary);
                if (!out) { ok = false; break; }
                if (!e.data.empty()) {
                    out.write(reinterpret_cast<const char*>(e.data.data()), static_cast<std::streamsize>(e.data.size()));
                }
            }
            baseRegs[0] = ok ? 1u : 0u;
            return true;
        }
        case HostFuncId::KarClose: {
            karHandles_.erase(asI64(baseRegs[0]));
            return true;
        }
        case HostFuncId::PluginLoadKar: {
            using ir::kStringSlots;
            StringFrame pathSf = StringFrame::loadFromSlots(baseRegs);
            std::string path(pathSf.view());
            pathSf.destroy();
            auto makeEmpty = [&]() {
                ArrayHeader* arr = heap_.allocArray(0, kStringSlots, true, HeapColor::Safe, false);
                baseRegs[0] = arr ? fromObjPtr(reinterpret_cast<ObjectHeader*>(arr)) : 0u;
                return true;
            };
            std::string kerr;
            auto archOpt = core::KarArchive::readFromFile(path, &kerr);
            if (!archOpt) return makeEmpty();
            const core::KarEntry* kbcEntry = archOpt->findEntry("classes.kbc");
            if (!kbcEntry) return makeEmpty();
            std::string derr;
            auto modOpt = ir::KbcSerializer::deserialize(kbcEntry->data, &derr);
            if (!modOpt) return makeEmpty();
            std::vector<std::string> loadedClasses;
            std::string linkErr;
            if (!linkDynamicModule(module, *modOpt, loadedClasses, linkErr)) {
                outError = linkErr;
                return false;
            }
            std::string name, version, entry;
            if (const core::KarEntry* mf = archOpt->findEntry("manifest.json")) {
                std::string mfStr(mf->data.begin(), mf->data.end());
                name = core::KarArchive::extractManifestString(mfStr, "name");
                version = core::KarArchive::extractManifestString(mfStr, "version");
                entry = core::KarArchive::extractManifestString(mfStr, "entry");
            }
            std::vector<std::string> outVals;
            outVals.reserve(3 + loadedClasses.size());
            outVals.push_back(std::move(name));
            outVals.push_back(std::move(version));
            outVals.push_back(std::move(entry));
            for (auto& cn : loadedClasses) outVals.push_back(std::move(cn));
            ArrayHeader* arr = heap_.allocArray(outVals.size(), kStringSlots, true, HeapColor::Safe, false);
            if (!arr) { outError = "OutOfMemoryError in PluginLoader.loadKar"; return false; }
            uint64_t* data = heap_.arrayData(arr);
            for (size_t i = 0; i < outVals.size(); ++i) {
                StringFrame::storeToSlots(data + i * kStringSlots, StringFrame::makeFromView(outVals[i]));
            }
            baseRegs[0] = fromObjPtr(reinterpret_cast<ObjectHeader*>(arr));
            return true;
        }
        case HostFuncId::PluginListKars: {
            using ir::kStringSlots;
            StringFrame dirSf = StringFrame::loadFromSlots(baseRegs);
            std::string dir(dirSf.view());
            dirSf.destroy();
            std::vector<std::string> files;
            std::error_code ec;
            if (std::filesystem::exists(dir, ec) && std::filesystem::is_directory(dir, ec)) {
                for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                    if (entry.is_regular_file(ec) && entry.path().extension() == ".kar") {
                        files.push_back(entry.path().string());
                    }
                }
            }
            std::sort(files.begin(), files.end());
            ArrayHeader* arr = heap_.allocArray(files.size(), kStringSlots, true, HeapColor::Safe, false);
            if (!arr) { outError = "OutOfMemoryError in PluginLoader.loadDirectory"; return false; }
            uint64_t* data = heap_.arrayData(arr);
            for (size_t i = 0; i < files.size(); ++i) {
                StringFrame::storeToSlots(data + i * kStringSlots, StringFrame::makeFromView(files[i]));
            }
            baseRegs[0] = fromObjPtr(reinterpret_cast<ObjectHeader*>(arr));
            return true;
        }
        case HostFuncId::ArrayCopy: {
            auto* src = reinterpret_cast<ArrayHeader*>(asObjPtr(baseRegs[0]));
            const int64_t srcPos = asI64(baseRegs[1]);
            auto* dst = reinterpret_cast<ArrayHeader*>(asObjPtr(baseRegs[2]));
            const int64_t dstPos = asI64(baseRegs[3]);
            const int64_t len = asI64(baseRegs[4]);
            if (!src || !dst) {
                outError = "NullPointerException in Arrays.copy";
                return false;
            }
            if (srcPos < 0 || dstPos < 0 || len < 0 ||
                static_cast<uint64_t>(srcPos) + static_cast<uint64_t>(len) > src->length ||
                static_cast<uint64_t>(dstPos) + static_cast<uint64_t>(len) > dst->length) {
                outError = "IndexOutOfBoundsException in Arrays.copy";
                return false;
            }
            if (len == 0) return true;
            if (src->elemSlots != dst->elemSlots) {
                outError = "IllegalStateException: incompatible array element sizes in Arrays.copy";
                return false;
            }
            uint64_t* srcData = heap_.arrayData(src) + static_cast<uint64_t>(srcPos) * src->elemSlots;
            uint64_t* dstData = heap_.arrayData(dst) + static_cast<uint64_t>(dstPos) * dst->elemSlots;
            if ((dst->header.flags & kHdrFlagStringElem) != 0) {
                if (src == dst && dstPos > srcPos) {
                    for (int64_t i = len - 1; i >= 0; --i) {
                        const uint64_t off = static_cast<uint64_t>(i) * dst->elemSlots;
                        StringFrame oldVal = StringFrame::loadFromSlots(dstData + off);
                        StringFrame newVal = StringFrame::loadFromSlots(srcData + off).clone();
                        oldVal.destroy();
                        StringFrame::storeToSlots(dstData + off, newVal);
                    }
                } else {
                    for (int64_t i = 0; i < len; ++i) {
                        const uint64_t off = static_cast<uint64_t>(i) * dst->elemSlots;
                        StringFrame oldVal = StringFrame::loadFromSlots(dstData + off);
                        StringFrame newVal = StringFrame::loadFromSlots(srcData + off).clone();
                        oldVal.destroy();
                        StringFrame::storeToSlots(dstData + off, newVal);
                    }
                }
            } else {
                if ((dst->header.flags & kHdrFlagRefElem) != 0 &&
                    dst->header.color == static_cast<uint8_t>(HeapColor::Safe) &&
                    dst->elemSlots == 1) {
                    for (int64_t i = 0; i < len; ++i) {
                        heap_.writeBarrier(&dst->header,
                                           asObjPtr(srcData[i]),
                                           asObjPtr(dstData[i]));
                    }
                }
                std::memmove(dstData, srcData,
                             static_cast<size_t>(static_cast<uint64_t>(len) * dst->elemSlots) * sizeof(uint64_t));
            }
            return true;
        }
        default:
            outError = "Unsupported runtime host function ID: " + std::to_string(hostId);
            return false;
    }
}

}
