#pragma once

#include "kinet/ir/Bytecode.hpp"

#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kinet::ir {

inline constexpr uint32_t kKbcMagic   = 0x0043424Bu;
inline constexpr uint32_t kKbcVersion = 8u;

class KbcSerializer {
public:
    static std::vector<uint8_t> serialize(const BytecodeModule& mod) {
        std::vector<uint8_t> out;
        out.reserve(4096);

        writeU32(out, kKbcMagic);
        writeU32(out, kKbcVersion);

        writeU32(out, static_cast<uint32_t>(mod.constants.ints.size()));
        for (const int64_t v : mod.constants.ints) writeU64(out, static_cast<uint64_t>(v));

        writeU32(out, static_cast<uint32_t>(mod.constants.floats.size()));
        for (const double v : mod.constants.floats) {
            uint64_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            writeU64(out, bits);
        }

        writeU32(out, static_cast<uint32_t>(mod.constants.strings.size()));
        for (const auto& s : mod.constants.strings) writeStr(out, s);

        writeU32(out, static_cast<uint32_t>(mod.classes.size()));
        for (const auto& cls : mod.classes) {
            writeStr(out, cls.name);
            writeU32(out, cls.typeId);
            writeU16(out, cls.totalSlots);
            const uint8_t clsFlags = static_cast<uint8_t>(
                (cls.isPacked ? 1u : 0u) |
                (cls.isContract ? 2u : 0u) |
                (cls.isAbstract ? 4u : 0u));
            writeU8(out, clsFlags);
            writeU32(out, cls.packedByteSize);
            writeU64(out, cls.refFieldMask);

            writeU32(out, static_cast<uint32_t>(cls.bitFields.size()));
            for (const auto& bf : cls.bitFields) {
                writeU16(out, bf.bitOffset);
                writeU8(out, bf.bitWidth);
                writeU8(out, bf.isSigned ? 1u : 0u);
            }

            writeU32(out, static_cast<uint32_t>(cls.unionFieldSlots.size()));
            for (const auto& uf : cls.unionFieldSlots) {
                writeU16(out, uf.tagOffset);
                writeU8(out, uf.hasString ? 1u : 0u);
                writeU32(out, static_cast<uint32_t>(uf.refTags.size()));
                for (const uint32_t t : uf.refTags) writeU32(out, t);
            }

            writeVecU16(out, cls.stringFieldOffsets);
            writeVecU16(out, cls.refFieldOffsets);
            writeVecU16(out, cls.baseClassIndices);
            writeVecU16(out, cls.vtable);
            writeU16(out, cls.zeroArgCtorFuncIdx);
            writeVecU16(out, cls.ctorFuncIndices);
        }

        writeU32(out, static_cast<uint32_t>(mod.phaseSpecs.size()));
        for (const auto& ps : mod.phaseSpecs) {
            writeU32(out, ps.expectedMask);
            writeU16(out, ps.targetPhase);
        }

        writeU32(out, static_cast<uint32_t>(mod.functions.size()));
        for (const auto& fn : mod.functions) {
            writeStr(out, fn.name);
            writeU8(out, fn.paramSlots);
            writeU8(out, fn.returnSlots);
            writeU8(out, fn.maxRegs);
            {
                uint8_t flags = fn.isNoGc ? 1u : 0u;
                if (fn.entryArgSlot >= 0) {
                    flags |= static_cast<uint8_t>(2u | ((static_cast<uint8_t>(fn.entryArgSlot) & 0x3Fu) << 2));
                }
                writeU8(out, flags);
            }

            writeU32(out, static_cast<uint32_t>(fn.code.size()));
            for (const uint32_t inst : fn.code) writeU32(out, inst);

            writeU32(out, static_cast<uint32_t>(fn.lines.size()));
            for (const uint32_t ln : fn.lines) writeU32(out, ln);

            writeU32(out, static_cast<uint32_t>(fn.refRegSlots.size()));
            for (const uint8_t r : fn.refRegSlots) writeU8(out, r);

            writeU32(out, static_cast<uint32_t>(fn.unionRegSlots.size()));
            for (const auto& ur : fn.unionRegSlots) {
                writeU8(out, ur.tagReg);
                writeU32(out, static_cast<uint32_t>(ur.refTags.size()));
                for (const uint32_t t : ur.refTags) writeU32(out, t);
            }

            writeU32(out, static_cast<uint32_t>(fn.exceptionHandlers.size()));
            for (const auto& eh : fn.exceptionHandlers) {
                writeU32(out, eh.tryStart);
                writeU32(out, eh.tryEnd);
                writeU32(out, eh.handlerIp);
                writeU8(out, eh.errReg);
                writeU8(out, eh.isUnwind ? 1u : 0u);
                writeU16(out, eh.arenaDepth);
            }
        }

        writeU16(out, mod.nextVtableSlot);
        writeU16(out, mod.phaseConflictClassIdx);
        writeU16(out, mod.globalSlots);
        writeVecU16(out, mod.globalRefSlots);
        writeU8(out, mod.initFuncIdx.has_value() ? 1u : 0u);
        writeU16(out, mod.initFuncIdx.value_or(0u));

        auto writeVecU32 = [&](const std::vector<uint32_t>& v) {
            writeU32(out, static_cast<uint32_t>(v.size()));
            for (const uint32_t x : v) writeU32(out, x);
        };
        auto writeMarks = [&](const std::vector<ReflectMarkEntry>& marks) {
            writeU32(out, static_cast<uint32_t>(marks.size()));
            for (const auto& m : marks) {
                writeStr(out, m.kebabName);
                writeU16(out, m.markClassIdx);
                writeU32(out, m.markTypeIdx);
                writeU8(out, m.isRuntime ? 1u : 0u);
                writeU32(out, static_cast<uint32_t>(m.fields.size()));
                for (const auto& fv : m.fields) {
                    writeU16(out, fv.slotOffset);
                    writeU8(out, fv.kind);
                    writeU64(out, fv.rawVal);
                    writeStr(out, fv.strVal);
                }
            }
        };

        writeU32(out, static_cast<uint32_t>(mod.reflectParams.size()));
        for (const auto& rp : mod.reflectParams) {
            writeStr(out, rp.name);
            writeU32(out, rp.typeIdx);
            writeStr(out, rp.typeName);
            writeU8(out, rp.memoryColor);
            writeU8(out, static_cast<uint8_t>((rp.isLock ? 1u : 0u) | (rp.isLink ? 2u : 0u) | (rp.isProvided ? 4u : 0u) | (rp.hasDefault ? 8u : 0u)));
            writeMarks(rp.marks);
        }

        writeU32(out, static_cast<uint32_t>(mod.reflectFields.size()));
        for (const auto& rf : mod.reflectFields) {
            writeStr(out, rf.name);
            writeU32(out, rf.ownerTypeIdx);
            writeU32(out, rf.typeIdx);
            writeStr(out, rf.typeName);
            writeU8(out, rf.access);
            writeU8(out, rf.memoryColor);
            writeU8(out, static_cast<uint8_t>((rf.isLock ? 1u : 0u) | (rf.isEmbody ? 2u : 0u) | (rf.isClassManage ? 4u : 0u) | (rf.isChain ? 8u : 0u) | (rf.hasInitializer ? 16u : 0u)));
            writeU16(out, rf.slotOffset);
            writeU8(out, rf.slotWidth);
            writeMarks(rf.marks);
        }

        writeU32(out, static_cast<uint32_t>(mod.reflectMethods.size()));
        for (const auto& rm : mod.reflectMethods) {
            writeStr(out, rm.name);
            writeU32(out, rm.ownerTypeIdx);
            writeU32(out, rm.returnTypeIdx);
            writeStr(out, rm.returnTypeName);
            writeU8(out, rm.access);
            writeStr(out, rm.unifier);
            writeVecU32(rm.paramIndices);
            writeU8(out, static_cast<uint8_t>((rm.isLock ? 1u : 0u) | (rm.isEmbody ? 2u : 0u) | (rm.isClassManage ? 4u : 0u) | (rm.isNoGc ? 8u : 0u) | (rm.isAsync ? 16u : 0u) | (rm.isLazy ? 32u : 0u) | (rm.isConstructor ? 64u : 0u) | (rm.isDestructor ? 128u : 0u)));
            writeU16(out, rm.funcIdx);
            writeU16(out, rm.vtableSlot);
            writeMarks(rm.marks);
        }

        writeU32(out, static_cast<uint32_t>(mod.reflectTypes.size()));
        for (const auto& rt : mod.reflectTypes) {
            writeStr(out, rt.name);
            writeStr(out, rt.fqn);
            writeStr(out, rt.namespaceName);
            writeU8(out, rt.access);
            writeU8(out, rt.kind);
            writeU32(out, rt.innerTypeIdx);
            writeVecU32(rt.elementTypeIndices);
            writeU8(out, rt.bitWidth);
            writeU8(out, rt.isSigned ? 1u : 0u);
            writeU32(out, static_cast<uint32_t>(rt.phaseNames.size()));
            for (const auto& ph : rt.phaseNames) writeStr(out, ph);
            writeU16(out, rt.classIdx);
            const uint16_t flags = static_cast<uint16_t>(
                (rt.isFrame ? 1u : 0u) | (rt.isContract ? 2u : 0u) | (rt.isEnum ? 4u : 0u) |
                (rt.isSealed ? 8u : 0u) | (rt.isAbstract ? 16u : 0u) | (rt.isPacked ? 32u : 0u) |
                (rt.isLock ? 64u : 0u) | (rt.isNoGc ? 128u : 0u) | (rt.isPrimitive ? 256u : 0u));
            writeU16(out, flags);
            writeU32(out, static_cast<uint32_t>(rt.sizeOfBytes));
            writeVecU32(rt.fieldIndices);
            writeVecU32(rt.methodIndices);
            writeVecU32(rt.constructorIndices);
            writeVecU32(rt.parentTypeIndices);
            writeVecU32(rt.contractTypeIndices);
            writeMarks(rt.marks);
        }

        writeU16(out, mod.accessEnumGlobalBase);
        writeU16(out, mod.memoryColorEnumGlobalBase);
        writeU16(out, mod.deferKindEnumGlobalBase);

        writeU32(out, static_cast<uint32_t>(mod.runtimeBootstrap.size()));
        for (const auto& rb : mod.runtimeBootstrap) {
            writeU16(out, rb.funcIdx);
            writeU64(out, rb.targetHandle);
            writeU32(out, rb.markIndex);
        }

        writeU32(out, static_cast<uint32_t>(mod.externFuncs.size()));
        for (const auto& ef : mod.externFuncs) {
            writeStr(out, ef.symbolName);
            writeStr(out, ef.libPath);
            writeU8(out, ef.retType);
            writeU32(out, static_cast<uint32_t>(ef.paramTypes.size()));
            for (const uint8_t pt : ef.paramTypes) writeU8(out, pt);
        }

        writeU32(out, static_cast<uint32_t>(mod.vtableKeyToSlot.size()));
        for (const auto& [vkey, vslot] : mod.vtableKeyToSlot) {
            writeStr(out, vkey);
            writeU16(out, vslot);
        }

        return out;
    }

    static std::optional<BytecodeModule> deserialize(const std::vector<uint8_t>& data, std::string* outError = nullptr) {
        size_t pos = 0;
        auto fail = [&](std::string msg) -> std::optional<BytecodeModule> {
            if (outError) *outError = std::move(msg);
            return std::nullopt;
        };

        uint32_t magic = 0, ver = 0;
        if (!readU32(data, pos, magic) || magic != kKbcMagic) return fail("Invalid .kbc magic header");
        if (!readU32(data, pos, ver) || ver != kKbcVersion) return fail("Unsupported .kbc version");

        BytecodeModule mod;

        auto checkCount = [&](uint32_t count, size_t minElemBytes) -> bool {
            return static_cast<size_t>(count) <= (data.size() - pos) / minElemBytes;
        };

        uint32_t nInts = 0;
        if (!readU32(data, pos, nInts) || !checkCount(nInts, 8)) return fail("Truncated int constant pool");
        mod.constants.ints.reserve(nInts);
        for (uint32_t i = 0; i < nInts; ++i) {
            uint64_t raw = 0;
            if (!readU64(data, pos, raw)) return fail("Truncated int constant");
            const int64_t val = static_cast<int64_t>(raw);
            mod.constants.intDedup.try_emplace(val, static_cast<uint16_t>(mod.constants.ints.size()));
            mod.constants.ints.push_back(val);
        }

        uint32_t nFloats = 0;
        if (!readU32(data, pos, nFloats) || !checkCount(nFloats, 8)) return fail("Truncated float constant pool");
        mod.constants.floats.reserve(nFloats);
        for (uint32_t i = 0; i < nFloats; ++i) {
            uint64_t raw = 0;
            if (!readU64(data, pos, raw)) return fail("Truncated float constant");
            double d = 0.0;
            std::memcpy(&d, &raw, sizeof(d));
            mod.constants.floatDedup.try_emplace(raw, static_cast<uint16_t>(mod.constants.floats.size()));
            mod.constants.floats.push_back(d);
        }

        uint32_t nStrs = 0;
        if (!readU32(data, pos, nStrs) || !checkCount(nStrs, 4)) return fail("Truncated string constant pool");
        mod.constants.strings.reserve(nStrs);
        for (uint32_t i = 0; i < nStrs; ++i) {
            std::string s;
            if (!readStr(data, pos, s)) return fail("Truncated string constant");
            mod.constants.stringDedup.try_emplace(s, static_cast<uint16_t>(mod.constants.strings.size()));
            mod.constants.strings.push_back(std::move(s));
        }

        uint32_t nClasses = 0;
        if (!readU32(data, pos, nClasses) || !checkCount(nClasses, 35)) return fail("Truncated class table");
        mod.classes.resize(nClasses);
        for (uint32_t i = 0; i < nClasses; ++i) {
            auto& cls = mod.classes[i];
            uint8_t packedFlag = 0;
            if (!readStr(data, pos, cls.name) ||
                !readU32(data, pos, cls.typeId) ||
                !readU16(data, pos, cls.totalSlots) ||
                !readU8(data, pos, packedFlag) ||
                !readU32(data, pos, cls.packedByteSize) ||
                !readU64(data, pos, cls.refFieldMask)) {
                return fail("Truncated class metadata");
            }
            cls.isPacked = (packedFlag & 1u) != 0;
            cls.isContract = (packedFlag & 2u) != 0;
            cls.isAbstract = (packedFlag & 4u) != 0;

            uint32_t nBf = 0;
            if (!readU32(data, pos, nBf) || !checkCount(nBf, 4)) return fail("Truncated bitfields");
            cls.bitFields.resize(nBf);
            for (uint32_t b = 0; b < nBf; ++b) {
                uint8_t sgn = 0;
                if (!readU16(data, pos, cls.bitFields[b].bitOffset) ||
                    !readU8(data, pos, cls.bitFields[b].bitWidth) ||
                    !readU8(data, pos, sgn)) {
                    return fail("Truncated bitfield entry");
                }
                cls.bitFields[b].isSigned = (sgn != 0);
            }

            uint32_t nUf = 0;
            if (!readU32(data, pos, nUf) || !checkCount(nUf, 7)) return fail("Truncated unionFieldSlots");
            cls.unionFieldSlots.resize(nUf);
            for (uint32_t u = 0; u < nUf; ++u) {
                uint8_t hasStr = 0;
                uint32_t nTags = 0;
                if (!readU16(data, pos, cls.unionFieldSlots[u].tagOffset) ||
                    !readU8(data, pos, hasStr) ||
                    !readU32(data, pos, nTags) ||
                    !checkCount(nTags, 4)) {
                    return fail("Truncated unionFieldSlot");
                }
                cls.unionFieldSlots[u].hasString = (hasStr != 0);
                cls.unionFieldSlots[u].refTags.resize(nTags);
                for (uint32_t t = 0; t < nTags; ++t) {
                    if (!readU32(data, pos, cls.unionFieldSlots[u].refTags[t])) return fail("Truncated unionFieldSlot tag");
                }
            }

            if (!readVecU16(data, pos, cls.stringFieldOffsets) ||
                !readVecU16(data, pos, cls.refFieldOffsets) ||
                !readVecU16(data, pos, cls.baseClassIndices) ||
                !readVecU16(data, pos, cls.vtable) ||
                !readU16(data, pos, cls.zeroArgCtorFuncIdx) ||
                !readVecU16(data, pos, cls.ctorFuncIndices)) {
                return fail("Truncated class offset/vtable arrays");
            }
        }

        uint32_t nPs = 0;
        if (!readU32(data, pos, nPs) || !checkCount(nPs, 6)) return fail("Truncated phase specs");
        mod.phaseSpecs.resize(nPs);
        for (uint32_t i = 0; i < nPs; ++i) {
            if (!readU32(data, pos, mod.phaseSpecs[i].expectedMask) ||
                !readU16(data, pos, mod.phaseSpecs[i].targetPhase)) {
                return fail("Truncated phase spec entry");
            }
        }

        uint32_t nFuncs = 0;
        if (!readU32(data, pos, nFuncs) || !checkCount(nFuncs, 27)) return fail("Truncated function table");
        mod.functions.resize(nFuncs);
        for (uint32_t i = 0; i < nFuncs; ++i) {
            auto& fn = mod.functions[i];
            if (!readStr(data, pos, fn.name) ||
                !readU8(data, pos, fn.paramSlots) ||
                !readU8(data, pos, fn.returnSlots) ||
                !readU8(data, pos, fn.maxRegs)) {
                return fail("Truncated function header");
            }
            {
                uint8_t ng = 0;
                if (!readU8(data, pos, ng)) return fail("Truncated function header");
                fn.isNoGc = (ng & 1u) != 0;
                fn.entryArgSlot = ((ng & 2u) != 0) ? static_cast<int8_t>((ng >> 2) & 0x3Fu) : -1;
            }
            mod.funcIndex.emplace(fn.name, static_cast<uint16_t>(i));

            uint32_t nCode = 0;
            if (!readU32(data, pos, nCode) || !checkCount(nCode, 4)) return fail("Truncated code length");
            fn.code.resize(nCode);
            for (uint32_t c = 0; c < nCode; ++c) {
                if (!readU32(data, pos, fn.code[c])) return fail("Truncated instruction");
            }

            uint32_t nLines = 0;
            if (!readU32(data, pos, nLines) || !checkCount(nLines, 4)) return fail("Truncated lines length");
            fn.lines.resize(nLines);
            for (uint32_t c = 0; c < nLines; ++c) {
                if (!readU32(data, pos, fn.lines[c])) return fail("Truncated line entry");
            }

            uint32_t nRefs = 0;
            if (!readU32(data, pos, nRefs) || !checkCount(nRefs, 1)) return fail("Truncated refRegSlots");
            fn.refRegSlots.resize(nRefs);
            for (uint32_t r = 0; r < nRefs; ++r) {
                if (!readU8(data, pos, fn.refRegSlots[r])) return fail("Truncated refRegSlot");
            }

            uint32_t nUrefs = 0;
            if (!readU32(data, pos, nUrefs) || !checkCount(nUrefs, 5)) return fail("Truncated unionRegSlots");
            fn.unionRegSlots.resize(nUrefs);
            for (uint32_t u = 0; u < nUrefs; ++u) {
                uint32_t nTags = 0;
                if (!readU8(data, pos, fn.unionRegSlots[u].tagReg) ||
                    !readU32(data, pos, nTags) ||
                    !checkCount(nTags, 4)) {
                    return fail("Truncated unionRegSlot");
                }
                fn.unionRegSlots[u].refTags.resize(nTags);
                for (uint32_t t = 0; t < nTags; ++t) {
                    if (!readU32(data, pos, fn.unionRegSlots[u].refTags[t])) return fail("Truncated union tag");
                }
            }

            uint32_t nEh = 0;
            if (!readU32(data, pos, nEh) || !checkCount(nEh, 16)) return fail("Truncated exceptionHandlers");
            fn.exceptionHandlers.resize(nEh);
            for (uint32_t e = 0; e < nEh; ++e) {
                uint8_t unw = 0;
                if (!readU32(data, pos, fn.exceptionHandlers[e].tryStart) ||
                    !readU32(data, pos, fn.exceptionHandlers[e].tryEnd) ||
                    !readU32(data, pos, fn.exceptionHandlers[e].handlerIp) ||
                    !readU8(data, pos, fn.exceptionHandlers[e].errReg) ||
                    !readU8(data, pos, unw) ||
                    !readU16(data, pos, fn.exceptionHandlers[e].arenaDepth)) {
                    return fail("Truncated exceptionHandler entry");
                }
                fn.exceptionHandlers[e].isUnwind = (unw != 0);
            }
        }

        uint8_t hasInit = 0;
        uint16_t initIdx = 0;
        if (!readU16(data, pos, mod.nextVtableSlot) ||
            !readU16(data, pos, mod.phaseConflictClassIdx) ||
            !readU16(data, pos, mod.globalSlots) ||
            !readVecU16(data, pos, mod.globalRefSlots) ||
            !readU8(data, pos, hasInit) ||
            !readU16(data, pos, initIdx)) {
            return fail("Truncated module footer");
        }
        if (hasInit != 0) {
            if (initIdx >= mod.functions.size()) return fail("Invalid initFuncIdx in .kbc");
            mod.initFuncIdx = initIdx;
        }

        if (pos < data.size()) {
            auto readVecU32 = [&](std::vector<uint32_t>& outVec) -> bool {
                uint32_t len = 0;
                if (!readU32(data, pos, len) || !checkCount(len, 4)) return false;
                outVec.resize(len);
                for (uint32_t i = 0; i < len; ++i) {
                    if (!readU32(data, pos, outVec[i])) return false;
                }
                return true;
            };
            auto readMarks = [&](std::vector<ReflectMarkEntry>& marks) -> bool {
                uint32_t len = 0;
                if (!readU32(data, pos, len) || !checkCount(len, 14)) return false;
                marks.resize(len);
                for (uint32_t i = 0; i < len; ++i) {
                    uint32_t nf = 0;
                    uint8_t isRt = 0;
                    if (!readStr(data, pos, marks[i].kebabName) ||
                        !readU16(data, pos, marks[i].markClassIdx) ||
                        !readU32(data, pos, marks[i].markTypeIdx) ||
                        !readU8(data, pos, isRt) ||
                        !readU32(data, pos, nf) || !checkCount(nf, 15)) {
                        return false;
                    }
                    marks[i].isRuntime = (isRt != 0);
                    marks[i].fields.resize(nf);
                    for (uint32_t f = 0; f < nf; ++f) {
                        if (!readU16(data, pos, marks[i].fields[f].slotOffset) ||
                            !readU8(data, pos, marks[i].fields[f].kind) ||
                            !readU64(data, pos, marks[i].fields[f].rawVal) ||
                            !readStr(data, pos, marks[i].fields[f].strVal)) {
                            return false;
                        }
                    }
                }
                return true;
            };

            uint32_t nRp = 0;
            if (!readU32(data, pos, nRp) || !checkCount(nRp, 18)) return fail("Truncated reflectParams");
            mod.reflectParams.resize(nRp);
            for (uint32_t i = 0; i < nRp; ++i) {
                auto& rp = mod.reflectParams[i];
                uint8_t flags = 0;
                if (!readStr(data, pos, rp.name) || !readU32(data, pos, rp.typeIdx) ||
                    !readStr(data, pos, rp.typeName) || !readU8(data, pos, rp.memoryColor) ||
                    !readU8(data, pos, flags) || !readMarks(rp.marks)) {
                    return fail("Truncated reflectParam entry");
                }
                rp.isLock = (flags & 1u) != 0;
                rp.isLink = (flags & 2u) != 0;
                rp.isProvided = (flags & 4u) != 0;
                rp.hasDefault = (flags & 8u) != 0;
            }

            uint32_t nRf = 0;
            if (!readU32(data, pos, nRf) || !checkCount(nRf, 23)) return fail("Truncated reflectFields");
            mod.reflectFields.resize(nRf);
            for (uint32_t i = 0; i < nRf; ++i) {
                auto& rf = mod.reflectFields[i];
                uint8_t flags = 0;
                if (!readStr(data, pos, rf.name) || !readU32(data, pos, rf.ownerTypeIdx) ||
                    !readU32(data, pos, rf.typeIdx) || !readStr(data, pos, rf.typeName) ||
                    !readU8(data, pos, rf.access) || !readU8(data, pos, rf.memoryColor) ||
                    !readU8(data, pos, flags) || !readU16(data, pos, rf.slotOffset) ||
                    !readU8(data, pos, rf.slotWidth) || !readMarks(rf.marks)) {
                    return fail("Truncated reflectField entry");
                }
                rf.isLock = (flags & 1u) != 0;
                rf.isEmbody = (flags & 2u) != 0;
                rf.isClassManage = (flags & 4u) != 0;
                rf.isChain = (flags & 8u) != 0;
                rf.hasInitializer = (flags & 16u) != 0;
            }

            uint32_t nRm = 0;
            if (!readU32(data, pos, nRm) || !checkCount(nRm, 27)) return fail("Truncated reflectMethods");
            mod.reflectMethods.resize(nRm);
            for (uint32_t i = 0; i < nRm; ++i) {
                auto& rm = mod.reflectMethods[i];
                uint8_t flags = 0;
                if (!readStr(data, pos, rm.name) || !readU32(data, pos, rm.ownerTypeIdx) ||
                    !readU32(data, pos, rm.returnTypeIdx) || !readStr(data, pos, rm.returnTypeName) ||
                    !readU8(data, pos, rm.access) || !readStr(data, pos, rm.unifier) ||
                    !readVecU32(rm.paramIndices) || !readU8(data, pos, flags) ||
                    !readU16(data, pos, rm.funcIdx) || !readU16(data, pos, rm.vtableSlot) || !readMarks(rm.marks)) {
                    return fail("Truncated reflectMethod entry");
                }
                rm.isLock = (flags & 1u) != 0;
                rm.isEmbody = (flags & 2u) != 0;
                rm.isClassManage = (flags & 4u) != 0;
                rm.isNoGc = (flags & 8u) != 0;
                rm.isAsync = (flags & 16u) != 0;
                rm.isLazy = (flags & 32u) != 0;
                rm.isConstructor = (flags & 64u) != 0;
                rm.isDestructor = (flags & 128u) != 0;
            }

            uint32_t nRt = 0;
            if (!readU32(data, pos, nRt) || !checkCount(nRt, 50)) return fail("Truncated reflectTypes");
            mod.reflectTypes.resize(nRt);
            for (uint32_t i = 0; i < nRt; ++i) {
                auto& rt = mod.reflectTypes[i];
                uint8_t sgn = 0;
                uint32_t nPh = 0, szBytes = 0;
                uint16_t flags = 0;
                if (!readStr(data, pos, rt.name) || !readStr(data, pos, rt.fqn) ||
                    !readStr(data, pos, rt.namespaceName) || !readU8(data, pos, rt.access) ||
                    !readU8(data, pos, rt.kind) || !readU32(data, pos, rt.innerTypeIdx) ||
                    !readVecU32(rt.elementTypeIndices) || !readU8(data, pos, rt.bitWidth) ||
                    !readU8(data, pos, sgn) || !readU32(data, pos, nPh) || !checkCount(nPh, 4)) {
                    return fail("Truncated reflectType entry");
                }
                rt.isSigned = (sgn != 0);
                rt.phaseNames.resize(nPh);
                for (uint32_t p = 0; p < nPh; ++p) {
                    if (!readStr(data, pos, rt.phaseNames[p])) return fail("Truncated reflectType phase");
                }
                if (!readU16(data, pos, rt.classIdx) || !readU16(data, pos, flags) ||
                    !readU32(data, pos, szBytes) || !readVecU32(rt.fieldIndices) ||
                    !readVecU32(rt.methodIndices) || !readVecU32(rt.constructorIndices) ||
                    !readVecU32(rt.parentTypeIndices) || !readVecU32(rt.contractTypeIndices) ||
                    !readMarks(rt.marks)) {
                    return fail("Truncated reflectType metadata");
                }
                rt.isFrame = (flags & 1u) != 0;
                rt.isContract = (flags & 2u) != 0;
                rt.isEnum = (flags & 4u) != 0;
                rt.isSealed = (flags & 8u) != 0;
                rt.isAbstract = (flags & 16u) != 0;
                rt.isPacked = (flags & 32u) != 0;
                rt.isLock = (flags & 64u) != 0;
                rt.isNoGc = (flags & 128u) != 0;
                rt.isPrimitive = (flags & 256u) != 0;
                rt.sizeOfBytes = static_cast<int32_t>(szBytes);
            }
            if (!readU16(data, pos, mod.accessEnumGlobalBase) ||
                !readU16(data, pos, mod.memoryColorEnumGlobalBase) ||
                !readU16(data, pos, mod.deferKindEnumGlobalBase)) {
                return fail("Truncated enum global bases");
            }
            uint32_t nBoot = 0;
            if (!readU32(data, pos, nBoot) || !checkCount(nBoot, 14)) {
                return fail("Truncated runtimeBootstrap count");
            }
            mod.runtimeBootstrap.resize(nBoot);
            for (uint32_t i = 0; i < nBoot; ++i) {
                if (!readU16(data, pos, mod.runtimeBootstrap[i].funcIdx) ||
                    !readU64(data, pos, mod.runtimeBootstrap[i].targetHandle) ||
                    !readU32(data, pos, mod.runtimeBootstrap[i].markIndex)) {
                    return fail("Truncated runtimeBootstrap entry");
                }
                if (mod.runtimeBootstrap[i].funcIdx >= mod.functions.size()) {
                    return fail("Invalid runtimeBootstrap funcIdx in .kbc");
                }
            }

            uint32_t nExt = 0;
            if (!readU32(data, pos, nExt) || !checkCount(nExt, 13)) {
                return fail("Truncated externFuncs count");
            }
            mod.externFuncs.resize(nExt);
            for (uint32_t i = 0; i < nExt; ++i) {
                auto& ef = mod.externFuncs[i];
                uint32_t np = 0;
                if (!readStr(data, pos, ef.symbolName) ||
                    !readStr(data, pos, ef.libPath) ||
                    !readU8(data, pos, ef.retType) ||
                    !readU32(data, pos, np) || !checkCount(np, 1)) {
                    return fail("Truncated externFunc entry");
                }
                ef.paramTypes.resize(np);
                for (uint32_t p = 0; p < np; ++p) {
                    if (!readU8(data, pos, ef.paramTypes[p])) {
                        return fail("Truncated externFunc param");
                    }
                }
            }
        }

        if (pos < data.size()) {
            uint32_t nVtKeys = 0;
            if (readU32(data, pos, nVtKeys) && checkCount(nVtKeys, 6)) {
                for (uint32_t i = 0; i < nVtKeys; ++i) {
                    std::string vkey;
                    uint16_t vslot = 0;
                    if (!readStr(data, pos, vkey) || !readU16(data, pos, vslot)) {
                        return fail("Truncated vtableKeyToSlot entry");
                    }
                    mod.vtableKeyToSlot.emplace(std::move(vkey), vslot);
                }
            }
        }

        return mod;
    }

    static bool saveToFile(const std::string& path, const BytecodeModule& mod) {
        const auto bytes = serialize(mod);
        std::ofstream out(path, std::ios::binary);
        if (!out) return false;
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        return out.good();
    }

    static std::optional<BytecodeModule> loadFromFile(const std::string& path, std::string* outError = nullptr) {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) {
            if (outError) *outError = "Cannot open .kbc file: " + path;
            return std::nullopt;
        }
        const auto sz = in.tellg();
        if (sz < 0) {
            if (outError) *outError = "Failed sizing .kbc file: " + path;
            return std::nullopt;
        }
        in.seekg(0, std::ios::beg);
        std::vector<uint8_t> buf(static_cast<size_t>(sz));
        if (sz > 0 && !in.read(reinterpret_cast<char*>(buf.data()), sz)) {
            if (outError) *outError = "Failed reading .kbc file: " + path;
            return std::nullopt;
        }
        return deserialize(buf, outError);
    }

private:
    static void writeU8(std::vector<uint8_t>& o, uint8_t v) { o.push_back(v); }
    static void writeU16(std::vector<uint8_t>& o, uint16_t v) {
        o.push_back(static_cast<uint8_t>(v & 0xFFu));
        o.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    }
    static void writeU32(std::vector<uint8_t>& o, uint32_t v) {
        for (int i = 0; i < 4; ++i) o.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
    static void writeU64(std::vector<uint8_t>& o, uint64_t v) {
        for (int i = 0; i < 8; ++i) o.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
    static void writeStr(std::vector<uint8_t>& o, std::string_view s) {
        writeU32(o, static_cast<uint32_t>(s.size()));
        o.insert(o.end(), s.begin(), s.end());
    }
    static void writeVecU16(std::vector<uint8_t>& o, const std::vector<uint16_t>& v) {
        writeU32(o, static_cast<uint32_t>(v.size()));
        for (const uint16_t x : v) writeU16(o, x);
    }

    static bool readU8(const std::vector<uint8_t>& d, size_t& p, uint8_t& out) noexcept {
        if (p + 1 > d.size()) return false;
        out = d[p++];
        return true;
    }
    static bool readU16(const std::vector<uint8_t>& d, size_t& p, uint16_t& out) noexcept {
        if (p + 2 > d.size()) return false;
        out = static_cast<uint16_t>(d[p] | (static_cast<uint16_t>(d[p + 1]) << 8));
        p += 2;
        return true;
    }
    static bool readU32(const std::vector<uint8_t>& d, size_t& p, uint32_t& out) noexcept {
        if (p + 4 > d.size()) return false;
        out = static_cast<uint32_t>(d[p]) |
              (static_cast<uint32_t>(d[p + 1]) << 8) |
              (static_cast<uint32_t>(d[p + 2]) << 16) |
              (static_cast<uint32_t>(d[p + 3]) << 24);
        p += 4;
        return true;
    }
    static bool readU64(const std::vector<uint8_t>& d, size_t& p, uint64_t& out) noexcept {
        if (p + 8 > d.size()) return false;
        out = 0;
        for (int i = 0; i < 8; ++i) out |= (static_cast<uint64_t>(d[p + i]) << (i * 8));
        p += 8;
        return true;
    }
    static bool readStr(const std::vector<uint8_t>& d, size_t& p, std::string& out) {
        uint32_t len = 0;
        if (!readU32(d, p, len) || p + len > d.size()) return false;
        out.assign(reinterpret_cast<const char*>(d.data() + p), len);
        p += len;
        return true;
    }
    static bool readVecU16(const std::vector<uint8_t>& d, size_t& p, std::vector<uint16_t>& out) {
        uint32_t len = 0;
        if (!readU32(d, p, len) || static_cast<size_t>(len) > (d.size() - p) / 2) return false;
        out.resize(len);
        for (uint32_t i = 0; i < len; ++i) {
            if (!readU16(d, p, out[i])) return false;
        }
        return true;
    }
};

}
