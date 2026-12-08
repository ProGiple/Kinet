#include "kinet/rt/KinetRt.h"

#include "kinet/ir/Serializer.hpp"
#include "kinet/vm/Vm.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::mutex g_rtOutMutex;
kn_rt_output_fn g_outputSink = nullptr;
void* g_outputUserData = nullptr;

void emitLine(const char* line) {
    std::lock_guard<std::mutex> lk(g_rtOutMutex);
    if (g_outputSink) {
        g_outputSink(line ? line : "", g_outputUserData);
    } else {
        std::puts(line ? line : "");
        std::fflush(stdout);
    }
}

}

extern "C" {

void kn_rt_set_output_sink(kn_rt_output_fn fn, void* user_data) {
    std::lock_guard<std::mutex> lk(g_rtOutMutex);
    g_outputSink = fn;
    g_outputUserData = user_data;
}

void kn_rt_print_i64(int64_t value) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(value));
    emitLine(buf);
}

void kn_rt_print_f64(double value) {
    std::ostringstream oss;
    oss << value;
    const std::string s = oss.str();
    emitLine(s.c_str());
}

void kn_rt_print_bool(int32_t value) {
    emitLine(value != 0 ? "true" : "false");
}

void kn_rt_print_cstr(const char* value) {
    emitLine(value ? value : "");
}

int64_t kn_rt_pow_i64(int64_t base, int64_t exp) {
    if (exp < 0) return 0;
    uint64_t b = static_cast<uint64_t>(base);
    uint64_t e = static_cast<uint64_t>(exp);
    uint64_t r = 1;
    while (e > 0) {
        if (e & 1u) r *= b;
        e >>= 1u;
        if (e > 0) b *= b;
    }
    return static_cast<int64_t>(r);
}

int64_t kn_rt_now_nanos(void) {
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void kn_rt_trap_div0(void) {
    std::cerr << "Runtime error: ArithmeticException (division by zero or signed overflow)\n";
    std::exit(1);
}

void kn_rt_trap_stack_overflow(void) {
    std::cerr << "Runtime error: StackOverflowError\n";
    std::exit(1);
}

int32_t kn_rt_exec_kbc_args(const uint8_t* kbc_bytes,
                            size_t kbc_len,
                            const char* entry_name,
                            int argc,
                            char** argv) {
    if (!kbc_bytes || kbc_len == 0) {
        std::cerr << "kinet-rt: empty bytecode buffer\n";
        return 1;
    }
    std::vector<uint8_t> buf(kbc_bytes, kbc_bytes + kbc_len);
    std::string err;
    const auto modOpt = kinet::ir::KbcSerializer::deserialize(buf, &err);
    if (!modOpt) {
        std::cerr << "kinet-rt: failed to deserialize bytecode: " << err << '\n';
        return 1;
    }
    std::vector<std::string> programArgs;
    if (argc > 1 && argv) {
        programArgs.reserve(static_cast<size_t>(argc - 1));
        for (int i = 1; i < argc; ++i) {
            if (argv[i]) programArgs.emplace_back(argv[i]);
        }
    }
    const std::string entry = kinet::ir::resolveEntryPoint(
        *modOpt, entry_name ? std::string_view(entry_name) : std::string_view{}, !programArgs.empty());
    kinet::vm::VirtualMachine vm;
    kinet::vm::VmConfig vmCfg;
    vmCfg.programArgs = std::move(programArgs);
    bool streamedLive = false;
    {
        std::lock_guard<std::mutex> lk(g_rtOutMutex);
        if (!g_outputSink) {
            vmCfg.stdoutStream = &std::cout;
            streamedLive = true;
        }
    }
    const kinet::vm::VmResult res = vm.execute(*modOpt, entry, vmCfg);
    if (!streamedLive) {
        for (const auto& line : res.output) {
            emitLine(line.c_str());
        }
    }
    if (!res.ok) {
        std::cerr << "kinet-rt runtime error: " << res.error << '\n';
        return 1;
    }
    return 0;
}

int32_t kn_rt_exec_kbc(const uint8_t* kbc_bytes, size_t kbc_len, const char* entry_name) {
    return kn_rt_exec_kbc_args(kbc_bytes, kbc_len, entry_name, 0, nullptr);
}

}
