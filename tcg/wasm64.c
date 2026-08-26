/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * WebAssembly backend with forked TCI, based on tci.c
 *
 * Copyright (c) 2009, 2011, 2016 Stefan Weil
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "tcg/tcg.h"
#include "tcg/tcg-ldst.h"
#include "tcg/helper-info.h"
#include <ffi.h>
#include <emscripten.h>
#include "wasm64.h"

/* TBs executed more than this value will be compiled to wasm */
/*
 * Use the aggressive threshold from startup. Compilation is separately
 * rate-limited so hot-block promotion cannot monopolize a vCPU worker.
 */
#define INSTANTIATE_NUM_BOOT 512
#define INSTANTIATE_NUM_HOT 512
#define INSTANTIATE_CACHE_REHEAT 4096
#define INSTANTIATE_COMPILE_RETRY 64
#define INSTANTIATE_COMPILE_INTERVAL_MS 2.0
#define INSTANTIATE_HOT_DELAY_MS 30000.0
#define EVICTION_SCAN_BUDGET 512
#define EVICTION_BATCH 64
#define EVICTION_INTERVAL_MS 100.0
#define EXECUTION_METRICS_PUBLISH_QUANTUM 50000
#define EXECUTION_METRICS_SAMPLE_PERIOD 256

enum RkWebWasmTcgMetric {
    RK_WEB_WASM_TCG_PUBLISHED_EXECUTIONS,
    RK_WEB_WASM_TCG_TCI_EXECUTION_SAMPLES,
    RK_WEB_WASM_TCG_COMPILE_ATTEMPTS,
    RK_WEB_WASM_TCG_COMPILE_SUCCESSES,
    RK_WEB_WASM_TCG_COMPILE_RETRIES,
    RK_WEB_WASM_TCG_COMPILE_FAILURES,
    RK_WEB_WASM_TCG_COMPILE_TIME_US,
    RK_WEB_WASM_TCG_COMPILE_THROTTLE_DEFERRALS,
    RK_WEB_WASM_TCG_CACHE_RESERVATION_MISSES,
    RK_WEB_WASM_TCG_EVICTION_SCANS,
    RK_WEB_WASM_TCG_EVICTIONS,
    RK_WEB_WASM_TCG_REHEATS,
    RK_WEB_WASM_TCG_MAINTENANCE_CHECKS,
    RK_WEB_WASM_TCG_VCPU_YIELDS,
    RK_WEB_WASM_TCG_GC_COMPLETIONS,
    RK_WEB_WASM_TCG_CIRCUIT_BREAKER_TRIPS,
    RK_WEB_WASM_TCG_CIRCUIT_BREAKER_REJECTS,
    RK_WEB_WASM_TCG_METRIC_COUNT,
};

struct RkWebWasmTcgMetricsV1 {
    uint32_t abi_version;
    uint32_t bytes;
    uint64_t execution_publish_quantum;
    uint64_t execution_sample_period;
    uint64_t counters[RK_WEB_WASM_TCG_METRIC_COUNT];
};

_Static_assert(sizeof(struct RkWebWasmTcgMetricsV1) == 160,
               "browser metrics ABI layout changed");

static struct RkWebWasmTcgMetricsV1 wasm_tcg_metrics = {
    .abi_version = 1,
    .bytes = sizeof(struct RkWebWasmTcgMetricsV1),
    .execution_publish_quantum = EXECUTION_METRICS_PUBLISH_QUANTUM,
    .execution_sample_period = EXECUTION_METRICS_SAMPLE_PERIOD,
};

EMSCRIPTEN_KEEPALIVE uintptr_t rk_web_wasm_tcg_metrics_address(void)
{
    return (uintptr_t)&wasm_tcg_metrics;
}

static inline void wasm_tcg_metric_inc(enum RkWebWasmTcgMetric metric)
{
    qatomic_inc(&wasm_tcg_metrics.counters[metric]);
}

static inline void wasm_tcg_metric_add(enum RkWebWasmTcgMetric metric,
                                       uint64_t value)
{
    if (value != 0) {
        qatomic_add(&wasm_tcg_metrics.counters[metric], value);
    }
}

static __thread int instantiate_num = INSTANTIATE_NUM_BOOT;
static int compilations_pending_global;
static double compilation_after_ms_global;
static __thread double instantiate_start_ms;

#define EM_JS_PRE(ret, name, args, body...) EM_JS(ret, name, args, body)

#define DEC_PTR(p) bigintToI53Checked(p)
#define ENC_PTR(p) BigInt(p)
#if defined(WASM64_MEMORY64_2)
#define ENC_WASM_TABLE_IDX(i) Number(i)
#else
#define ENC_WASM_TABLE_IDX(i) i
#endif

EM_JS_PRE(void*, instantiate_wasm, (void *wasm_begin,
                                    int wasm_size,
                                    void *import_vec_begin,
                                    int import_vec_size,
                                    void *compilations_pending,
                                    void *compilation_after_ms,
                                    double compilation_interval_ms),
{
    const memory_v = new DataView(HEAP8.buffer);
    const pending_index = Math.trunc(DEC_PTR(compilations_pending) / 4);
    const compilation_after_address = DEC_PTR(compilation_after_ms);
    const compilationState = Atomics.compareExchange(HEAP32, pending_index, 0, 1);
    if (compilationState !== 0) {
        return ENC_PTR(compilationState === 2 ? 0 : -1);
    }

    try {
        const now = performance.now();
        if (now < memory_v.getFloat64(compilation_after_address, true)) {
            return ENC_PTR(-1);
        }
        memory_v.setFloat64(compilation_after_address,
                            now + compilation_interval_ms, true);

        /*
         * Do this work only after acquiring the global compiler slot.  A hot
         * vCPU can otherwise rebuild the helper object (including a JS-to-Wasm
         * table lookup for every helper) on every rejected promotion attempt.
         */
        const helper = {
            u: () => (Asyncify.state != Asyncify.State.Unwinding) ? 1 : 0,
        };
        for (let i = 0; i < import_vec_size / 8; i++) {
            const idx = memory_v.getBigInt64(
                DEC_PTR(import_vec_begin) + i * 8, true);
            helper[i] = wasmTable.get(ENC_WASM_TABLE_IDX(idx));
        }

        /*
         * WebAssembly.Module consumes a BufferSource synchronously.  Passing
         * the heap view directly avoids copying every TB into a second
         * Uint8Array before the engine copies/decodes it itself.
         */
        const wasm = HEAP8.subarray(DEC_PTR(wasm_begin),
                                    DEC_PTR(wasm_begin) + wasm_size);
        const mod = new WebAssembly.Module(wasm);
        const inst = new WebAssembly.Instance(mod, {
                "env" : {
                    "memory" : wasmMemory,
                },
                "helper" : helper,
        });
        const func = addFunction(inst.exports.start, 'ii');

        Module.__wasm_tb.inst_gc_registry.register(inst, "tbinstance");
        return ENC_PTR(func);
    } catch (error) {
        const message = String(error);
        if (!/out of memory|allocation failed|wasm table/i.test(message)) {
            throw error;
        }
        if (!Module.__wasm_tb.oom_reported) {
            Module.__wasm_tb.oom_reported = true;
            err(`[wasm-tcg] browser code-memory pressure: ${message}; ` +
                `continuing on TCI`);
        }
        Atomics.store(HEAP32, pending_index, 2);
        return ENC_PTR(-2);
    } finally {
        if (Atomics.load(HEAP32, pending_index) !== 2) {
            Atomics.store(HEAP32, pending_index, 0);
        }
    }
});

__thread uintptr_t tci_tb_ptr;

static void tci_args_l(uint32_t insn, const void *tb_ptr, void **l0)
{
    int diff = sextract32(insn, 12, 20);
    *l0 = diff ? (void *)tb_ptr + diff : NULL;
}

static void tci_args_r(uint32_t insn, TCGReg *r0)
{
    *r0 = extract32(insn, 8, 4);
}

static void tci_args_nl(uint32_t insn, const void *tb_ptr,
                        uint8_t *n0, void **l1)
{
    *n0 = extract32(insn, 8, 4);
    *l1 = sextract32(insn, 12, 20) + (void *)tb_ptr;
}

static void tci_args_rl(uint32_t insn, const void *tb_ptr,
                        TCGReg *r0, void **l1)
{
    *r0 = extract32(insn, 8, 4);
    *l1 = sextract32(insn, 12, 20) + (void *)tb_ptr;
}

static void tci_args_rr(uint32_t insn, TCGReg *r0, TCGReg *r1)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
}

static void tci_args_ri(uint32_t insn, TCGReg *r0, tcg_target_ulong *i1)
{
    *r0 = extract32(insn, 8, 4);
    *i1 = sextract32(insn, 12, 20);
}

static void tci_args_rrm(uint32_t insn, TCGReg *r0,
                         TCGReg *r1, MemOpIdx *m2)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *m2 = extract32(insn, 16, 16);
}

static void tci_args_rrr(uint32_t insn, TCGReg *r0, TCGReg *r1, TCGReg *r2)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *r2 = extract32(insn, 16, 4);
}

static void tci_args_rrs(uint32_t insn, TCGReg *r0, TCGReg *r1, int32_t *i2)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *i2 = sextract32(insn, 16, 16);
}

static void tci_args_rrbb(uint32_t insn, TCGReg *r0, TCGReg *r1,
                          uint8_t *i2, uint8_t *i3)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *i2 = extract32(insn, 16, 6);
    *i3 = extract32(insn, 22, 6);
}

static void tci_args_rrrc(uint32_t insn,
                          TCGReg *r0, TCGReg *r1, TCGReg *r2, TCGCond *c3)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *r2 = extract32(insn, 16, 4);
    *c3 = extract32(insn, 20, 4);
}

static void tci_args_rrrrrc(uint32_t insn, TCGReg *r0, TCGReg *r1,
                            TCGReg *r2, TCGReg *r3, TCGReg *r4, TCGCond *c5)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *r2 = extract32(insn, 16, 4);
    *r3 = extract32(insn, 20, 4);
    *r4 = extract32(insn, 24, 4);
    *c5 = extract32(insn, 28, 4);
}

static bool tci_compare32(uint32_t u0, uint32_t u1, TCGCond condition)
{
    bool result = false;
    int32_t i0 = u0;
    int32_t i1 = u1;
    switch (condition) {
    case TCG_COND_EQ:
        result = (u0 == u1);
        break;
    case TCG_COND_NE:
        result = (u0 != u1);
        break;
    case TCG_COND_LT:
        result = (i0 < i1);
        break;
    case TCG_COND_GE:
        result = (i0 >= i1);
        break;
    case TCG_COND_LE:
        result = (i0 <= i1);
        break;
    case TCG_COND_GT:
        result = (i0 > i1);
        break;
    case TCG_COND_LTU:
        result = (u0 < u1);
        break;
    case TCG_COND_GEU:
        result = (u0 >= u1);
        break;
    case TCG_COND_LEU:
        result = (u0 <= u1);
        break;
    case TCG_COND_GTU:
        result = (u0 > u1);
        break;
    default:
        g_assert_not_reached();
    }
    return result;
}

static bool tci_compare64(uint64_t u0, uint64_t u1, TCGCond condition)
{
    bool result = false;
    int64_t i0 = u0;
    int64_t i1 = u1;
    switch (condition) {
    case TCG_COND_EQ:
        result = (u0 == u1);
        break;
    case TCG_COND_NE:
        result = (u0 != u1);
        break;
    case TCG_COND_LT:
        result = (i0 < i1);
        break;
    case TCG_COND_GE:
        result = (i0 >= i1);
        break;
    case TCG_COND_LE:
        result = (i0 <= i1);
        break;
    case TCG_COND_GT:
        result = (i0 > i1);
        break;
    case TCG_COND_LTU:
        result = (u0 < u1);
        break;
    case TCG_COND_GEU:
        result = (u0 >= u1);
        break;
    case TCG_COND_LEU:
        result = (u0 <= u1);
        break;
    case TCG_COND_GTU:
        result = (u0 > u1);
        break;
    default:
        g_assert_not_reached();
    }
    return result;
}

static uint64_t tci_qemu_ld(CPUArchState *env, uint64_t taddr,
                            MemOpIdx oi, const void *tb_ptr)
{
    MemOp mop = get_memop(oi);
    uintptr_t ra = (uintptr_t)tb_ptr;

    switch (mop & MO_SSIZE) {
    case MO_UB:
        return helper_ldub_mmu(env, taddr, oi, ra);
    case MO_SB:
        return helper_ldsb_mmu(env, taddr, oi, ra);
    case MO_UW:
        return helper_lduw_mmu(env, taddr, oi, ra);
    case MO_SW:
        return helper_ldsw_mmu(env, taddr, oi, ra);
    case MO_UL:
        return helper_ldul_mmu(env, taddr, oi, ra);
    case MO_SL:
        return helper_ldsl_mmu(env, taddr, oi, ra);
    case MO_UQ:
        return helper_ldq_mmu(env, taddr, oi, ra);
    default:
        g_assert_not_reached();
    }
}

static void tci_qemu_st(CPUArchState *env, uint64_t taddr, uint64_t val,
                        MemOpIdx oi, const void *tb_ptr)
{
    MemOp mop = get_memop(oi);
    uintptr_t ra = (uintptr_t)tb_ptr;

    switch (mop & MO_SIZE) {
    case MO_UB:
        helper_stb_mmu(env, taddr, val, oi, ra);
        break;
    case MO_UW:
        helper_stw_mmu(env, taddr, val, oi, ra);
        break;
    case MO_UL:
        helper_stl_mmu(env, taddr, val, oi, ra);
        break;
    case MO_UQ:
        helper_stq_mmu(env, taddr, val, oi, ra);
        break;
    default:
        g_assert_not_reached();
    }
}

static __thread int thread_idx;

static inline int32_t get_counter_local(void *tb_ptr)
{
    return get_counter(tb_ptr, thread_idx);
}

static inline void set_counter_local(void *tb_ptr, int v)
{
    set_counter(tb_ptr, thread_idx, v);
}

static inline struct WasmInstanceInfo *get_info_local(void *tb_ptr)
{
    return get_info(tb_ptr, thread_idx);
}

static inline void set_info_local(void *tb_ptr, struct WasmInstanceInfo *info)
{
    set_info(tb_ptr, thread_idx, info);
}

/*
 * inc_counter increments the execution counter in the specified TB.
 * If the counter reaches the limit, it returns true otherwise returns false.
 */
static inline bool inc_counter(void *tb_ptr)
{
    int32_t counter = get_counter_local(tb_ptr);
    if (counter < 0) {
        set_counter_local(tb_ptr, counter + 1);
    } else if (counter < instantiate_num) {
        set_counter_local(tb_ptr, counter + 1);
    } else {
        return true; /* enter to wasm TB */
    }
    return false;
}

static __thread struct WasmContext ctx = {
    .tb_ptr = 0,
    .stack = NULL,
    .do_init = 1,
    .buf128 = NULL,
};

static uintptr_t tcg_qemu_tb_exec_tci(CPUArchState *env)
{
    uint32_t *tb_ptr = get_tci_ptr(ctx.tb_ptr);
    tcg_target_ulong regs[TCG_TARGET_NB_REGS];
    uint64_t stack[(TCG_STATIC_CALL_ARGS_SIZE + TCG_STATIC_FRAME_SIZE)
                   / sizeof(uint64_t)];

    regs[TCG_AREG0] = (tcg_target_ulong)env;
    regs[TCG_REG_CALL_STACK] = (uintptr_t)stack;

    for (;;) {
        uint32_t insn;
        TCGOpcode opc;
        TCGReg r0, r1, r2, r3, r4;
        tcg_target_ulong t1;
        uint8_t pos, len;
        TCGCond condition;
        uint32_t tmp32;
        uint64_t taddr;
        MemOpIdx oi;
        int32_t ofs;
        void *ptr;

        insn = *tb_ptr++;
        opc = extract32(insn, 0, 8);

        switch (opc) {
        case INDEX_op_call:
            {
                void *call_slots[MAX_CALL_IARGS];
                ffi_cif *cif;
                void *func;
                unsigned i, s, n;

                tci_args_nl(insn, tb_ptr, &len, &ptr);
                func = ((void **)ptr)[0];
                cif = ((void **)ptr)[1];

                n = cif->nargs;
                for (i = s = 0; i < n; ++i) {
                    ffi_type *t = cif->arg_types[i];
                    call_slots[i] = &stack[s];
                    s += DIV_ROUND_UP(t->size, 8);
                }

                /* Helper functions may need to access the "return address" */
                tci_tb_ptr = (uintptr_t)tb_ptr;
                ffi_call(cif, func, stack, call_slots);
            }

            switch (len) {
            case 0: /* void */
                break;
            case 1: /* uint32_t */
                /*
                 * The result winds up "left-aligned" in the stack[0] slot.
                 * Note that libffi has an odd special case in that it will
                 * always widen an integral result to ffi_arg.
                 */
                if (sizeof(ffi_arg) == 8) {
                    regs[TCG_REG_R0] = (uint32_t)stack[0];
                } else {
                    regs[TCG_REG_R0] = *(uint32_t *)stack;
                }
                break;
            case 2: /* uint64_t */
                memcpy(&regs[TCG_REG_R0], stack, 8);
                break;
            case 3: /* Int128 */
                memcpy(&regs[TCG_REG_R0], stack, 16);
                break;
            default:
                g_assert_not_reached();
            }
            break;
        case INDEX_op_and:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] & regs[r2];
            break;
        case INDEX_op_or:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] | regs[r2];
            break;
        case INDEX_op_xor:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] ^ regs[r2];
            break;
        case INDEX_op_add:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] + regs[r2];
            break;
        case INDEX_op_sub:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] - regs[r2];
            break;
        case INDEX_op_mul:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] * regs[r2];
            break;
        case INDEX_op_extract:
            tci_args_rrbb(insn, &r0, &r1, &pos, &len);
            regs[r0] = extract64(regs[r1], pos, len);
            break;
        case INDEX_op_sextract:
            tci_args_rrbb(insn, &r0, &r1, &pos, &len);
            regs[r0] = sextract64(regs[r1], pos, len);
            break;
        case INDEX_op_shl:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] << (regs[r2] % TCG_TARGET_REG_BITS);
            break;
        case INDEX_op_shr:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] >> (regs[r2] % TCG_TARGET_REG_BITS);
            break;
        case INDEX_op_sar:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = ((tcg_target_long)regs[r1]
                        >> (regs[r2] % TCG_TARGET_REG_BITS));
            break;
        case INDEX_op_neg:
            tci_args_rr(insn, &r0, &r1);
            regs[r0] = -regs[r1];
            break;
        case INDEX_op_setcond:
            tci_args_rrrc(insn, &r0, &r1, &r2, &condition);
            regs[r0] = tci_compare64(regs[r1], regs[r2], condition);
            break;
        case INDEX_op_movcond:
            tci_args_rrrrrc(insn, &r0, &r1, &r2, &r3, &r4, &condition);
            tmp32 = tci_compare64(regs[r1], regs[r2], condition);
            regs[r0] = regs[tmp32 ? r3 : r4];
            break;
        case INDEX_op_tci_setcond32:
            tci_args_rrrc(insn, &r0, &r1, &r2, &condition);
            regs[r0] = tci_compare32(regs[r1], regs[r2], condition);
            break;
        case INDEX_op_tci_movcond32:
            tci_args_rrrrrc(insn, &r0, &r1, &r2, &r3, &r4, &condition);
            tmp32 = tci_compare32(regs[r1], regs[r2], condition);
            regs[r0] = regs[tmp32 ? r3 : r4];
            break;
        case INDEX_op_mov:
            tci_args_rr(insn, &r0, &r1);
            regs[r0] = regs[r1];
            break;
        case INDEX_op_tci_movi:
            tci_args_ri(insn, &r0, &t1);
            regs[r0] = t1;
            break;
        case INDEX_op_tci_movl:
            tci_args_rl(insn, tb_ptr, &r0, &ptr);
            regs[r0] = *(tcg_target_ulong *)ptr;
            break;
        case INDEX_op_ld:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(tcg_target_ulong *)ptr;
            break;
        case INDEX_op_ld8u:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(uint8_t *)ptr;
            break;
        case INDEX_op_ld8s:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(int8_t *)ptr;
            break;
        case INDEX_op_ld16u:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(uint16_t *)ptr;
            break;
        case INDEX_op_ld16s:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(int16_t *)ptr;
            break;
        case INDEX_op_st:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            *(tcg_target_ulong *)ptr = regs[r0];
            break;
        case INDEX_op_st8:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            *(uint8_t *)ptr = regs[r0];
            break;
        case INDEX_op_st16:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            *(uint16_t *)ptr = regs[r0];
            break;
        case INDEX_op_ld32u:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(uint32_t *)ptr;
            break;
        case INDEX_op_ld32s:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(int32_t *)ptr;
            break;
        case INDEX_op_st32:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            *(uint32_t *)ptr = regs[r0];
            break;
        case INDEX_op_divs:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (int64_t)regs[r1] / (int64_t)regs[r2];
            break;
        case INDEX_op_divu:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (uint64_t)regs[r1] / (uint64_t)regs[r2];
            break;
        case INDEX_op_rems:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (int64_t)regs[r1] % (int64_t)regs[r2];
            break;
        case INDEX_op_remu:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (uint64_t)regs[r1] % (uint64_t)regs[r2];
            break;
        case INDEX_op_tci_divs32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (int32_t)regs[r1] / (int32_t)regs[r2];
            break;
        case INDEX_op_tci_divu32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (uint32_t)regs[r1] / (uint32_t)regs[r2];
            break;
        case INDEX_op_tci_rems32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (int32_t)regs[r1] % (int32_t)regs[r2];
            break;
        case INDEX_op_tci_remu32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (uint32_t)regs[r1] % (uint32_t)regs[r2];
            break;
        case INDEX_op_ctpop:
            tci_args_rr(insn, &r0, &r1);
            regs[r0] = ctpop64(regs[r1]);
            break;
        case INDEX_op_clz:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] ? clz64(regs[r1]) : regs[r2];
            break;
        case INDEX_op_ctz:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] ? ctz64(regs[r1]) : regs[r2];
            break;
        case INDEX_op_tci_clz32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            tmp32 = regs[r1];
            regs[r0] = tmp32 ? clz32(tmp32) : regs[r2];
            break;
        case INDEX_op_tci_ctz32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            tmp32 = regs[r1];
            regs[r0] = tmp32 ? ctz32(tmp32) : regs[r2];
            break;
        case INDEX_op_rotl:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = rol64(regs[r1], regs[r2] & 63);
            break;
        case INDEX_op_rotr:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = ror64(regs[r1], regs[r2] & 63);
            break;
        case INDEX_op_tci_rotl32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = rol32(regs[r1], regs[r2] & 31);
            break;
        case INDEX_op_tci_rotr32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = ror32(regs[r1], regs[r2] & 31);
            break;
        case INDEX_op_br:
            tci_args_l(insn, tb_ptr, &ptr);
            tb_ptr = ptr;
            continue;
        case INDEX_op_brcond:
            tci_args_rl(insn, tb_ptr, &r0, &ptr);
            if (regs[r0]) {
                tb_ptr = ptr;
            }
            break;
        case INDEX_op_exit_tb:
            tci_args_l(insn, tb_ptr, &ptr);
            ctx.tb_ptr = 0;
            return (uintptr_t)ptr;
        case INDEX_op_goto_tb:
            tci_args_l(insn, tb_ptr, &ptr);
            if (tb_ptr != *(void **)ptr) {
                tb_ptr = *(void **)ptr;
                ctx.tb_ptr = tb_ptr;
                if (inc_counter(tb_ptr)) {
                    return 0; /* enter to wasm TB */
                }
                tb_ptr = get_tci_ptr(tb_ptr);
            }
            break;
        case INDEX_op_goto_ptr:
            tci_args_r(insn, &r0);
            ptr = (void *)regs[r0];
            if (!ptr) {
                ctx.tb_ptr = 0;
                return 0;
            }
            tb_ptr = ptr;
            ctx.tb_ptr = tb_ptr;
            if (inc_counter(tb_ptr)) {
                return 0; /* enter to wasm TB */
            }
            tb_ptr = get_tci_ptr(tb_ptr);
            break;
        case INDEX_op_qemu_ld:
            tci_args_rrm(insn, &r0, &r1, &oi);
            taddr = regs[r1];
            regs[r0] = tci_qemu_ld(env, taddr, oi, tb_ptr);
            break;
        case INDEX_op_tci_qemu_ld_rrr:
            tci_args_rrr(insn, &r0, &r1, &r2);
            taddr = regs[r1];
            oi = regs[r2];
            regs[r0] = tci_qemu_ld(env, taddr, oi, tb_ptr);
            break;
        case INDEX_op_qemu_st:
            tci_args_rrm(insn, &r0, &r1, &oi);
            taddr = regs[r1];
            tci_qemu_st(env, taddr, regs[r0], oi, tb_ptr);
            break;
        case INDEX_op_tci_qemu_st_rrr:
            tci_args_rrr(insn, &r0, &r1, &r2);
            taddr = regs[r1];
            oi = regs[r2];
            tci_qemu_st(env, taddr, regs[r0], oi, tb_ptr);
        case INDEX_op_mb:
            /* Ensure ordering for all kinds */
            smp_mb();
            break;
        default:
            g_assert_not_reached();
        }
    }
}

/*
 * The maximum number of instances that can exist simultaneously
 *
 * If this limit is reached and a new instance is required, older instances are
 * removed to allow creation of new ones without exceeding the browser's limit.
 */
/*
 * WebAssembly.Module code lives in the browser engine's executable-code
 * budget, not QEMU's linear memory. Chromium can exhaust that budget before
 * a 16K module cache is full, so reclaim with ample headroom and retain a
 * separate hard reservation ceiling for GC latency and vCPU races.
 */
#define MAX_INSTANCES 8192
#define EVICTION_HIGH_WATER 7168

EMSCRIPTEN_KEEPALIVE uintptr_t rk_web_wasm_tcg_active_address(void);
EMSCRIPTEN_KEEPALIVE uintptr_t rk_web_wasm_tcg_compiled_address(void);

static int instances_global;
static int instances_compiled_total;

EMSCRIPTEN_KEEPALIVE uintptr_t rk_web_wasm_tcg_active_address(void)
{
    return (uintptr_t)&instances_global;
}

EMSCRIPTEN_KEEPALIVE uintptr_t rk_web_wasm_tcg_compiled_address(void)
{
    return (uintptr_t)&instances_compiled_total;
}

static __thread struct WasmInstanceInfo instances[MAX_INSTANCES];
static __thread uint8_t instance_recent[MAX_INSTANCES];
static __thread int instance_add_hint;
static __thread int instance_eviction_hand;
static __thread int instances_live_local;

static void add_instance(wasm_tb_func tb_func, void *tb_ptr)
{
    int slot = instance_add_hint;

    while (instances[slot].tb_ptr != NULL) {
        slot = (slot + 1) % MAX_INSTANCES;
        g_assert(slot != instance_add_hint);
    }
    instances[slot].tb_func = tb_func;
    instances[slot].tb_ptr = tb_ptr;
    instance_recent[slot] = 1;
    set_info_local(tb_ptr, &instances[slot]);
    instance_add_hint = (slot + 1) % MAX_INSTANCES;
    instances_live_local++;

    qatomic_inc(&instances_compiled_total);
    wasm_tcg_metric_inc(RK_WEB_WASM_TCG_COMPILE_SUCCESSES);
}

static __thread int instance_pending_gc;
static __thread int instance_done_gc;

static int remove_cold_instances(void)
{
    int removed = 0;
    int scanned = 0;
    int first_removed = -1;

    if (instance_pending_gc > 0) {
        return 0;
    }
    while (scanned < EVICTION_SCAN_BUDGET && removed < EVICTION_BATCH) {
        int slot = instance_eviction_hand;

        instance_eviction_hand = (slot + 1) % MAX_INSTANCES;
        scanned++;
        if (instances[slot].tb_ptr == NULL) {
            continue;
        }
        if (instance_recent[slot]) {
            instance_recent[slot] = 0;
            continue;
        }
        EM_ASM({ removeFunction($0); }, instances[slot].tb_func);
        instances[slot].tb_ptr = NULL;
        instances[slot].tb_func = 0;
        if (first_removed < 0) {
            first_removed = slot;
        }
        removed++;
    }
    if (first_removed >= 0) {
        instance_add_hint = first_removed;
    }
    instances_live_local -= removed;
    instance_pending_gc += removed;
    wasm_tcg_metric_add(RK_WEB_WASM_TCG_EVICTION_SCANS, scanned);
    wasm_tcg_metric_add(RK_WEB_WASM_TCG_EVICTIONS, removed);
    return removed;
}

static bool can_add_instance(void)
{
    return qatomic_read(&instances_global) < MAX_INSTANCES;
}

static bool reserve_instance(void)
{
    int previous = qatomic_fetch_inc(&instances_global);

    if (previous < MAX_INSTANCES) {
        return true;
    }
    qatomic_dec(&instances_global);
    wasm_tcg_metric_inc(RK_WEB_WASM_TCG_CACHE_RESERVATION_MISSES);
    return false;
}

static bool should_evict_instances(void)
{
    return qatomic_read(&instances_global) >= EVICTION_HIGH_WATER;
}

static wasm_tb_func get_instance_from_tb(void *tb_ptr)
{
    struct WasmInstanceInfo *elm = get_info_local(tb_ptr);
    if (elm == NULL) {
        return NULL;
    }
    if (elm->tb_ptr != tb_ptr) {
        /*
         * This TB was instantiated before, but has been removed. Require a
         * longer reheat interval before compiling it again.
         */
        set_counter_local(tb_ptr, -INSTANTIATE_CACHE_REHEAT);
        set_info_local(tb_ptr, NULL);
        wasm_tcg_metric_inc(RK_WEB_WASM_TCG_REHEATS);
        return NULL;
    }
    instance_recent[elm - instances] = 1;
    return elm->tb_func;
}

static void check_gc_completion(void)
{
    if (instance_done_gc > 0) {
        wasm_tcg_metric_add(RK_WEB_WASM_TCG_GC_COMPLETIONS,
                            instance_done_gc);
        qatomic_sub(&instances_global, instance_done_gc);
        instance_pending_gc -= instance_done_gc;
        instance_done_gc = 0;
    }
}

EM_JS_PRE(void, init_wasm_js, (void *instance_done_gc),
{
    Module.__wasm_tb = {
        inst_gc_registry: new FinalizationRegistry((i) => {
            if (i == "tbinstance") {
                const memory_v = new DataView(HEAP8.buffer);
                let v = memory_v.getInt32(DEC_PTR(instance_done_gc), true);
                memory_v.setInt32(DEC_PTR(instance_done_gc), v + 1, true);
            }
        })
    };
});

#define MAX_EXEC_NUM EXECUTION_METRICS_PUBLISH_QUANTUM
static __thread int exec_cnt = MAX_EXEC_NUM;
static __thread uint64_t tci_execution_samples_pending;
static __thread uint64_t compile_throttle_deferrals_pending;
static __thread bool execution_metrics_first_publish = true;
static __thread double instance_maintenance_ms;
static __thread double instance_compile_after_ms;

static inline uintptr_t execute_tci(CPUArchState *env)
{
    if ((exec_cnt & (EXECUTION_METRICS_SAMPLE_PERIOD - 1)) == 0) {
        tci_execution_samples_pending++;
    }
    return tcg_qemu_tb_exec_tci(env);
}

static inline void publish_execution_metrics(void)
{
    uint64_t executions = execution_metrics_first_publish ?
                          MAX_EXEC_NUM - 1 : MAX_EXEC_NUM;

    wasm_tcg_metric_add(RK_WEB_WASM_TCG_PUBLISHED_EXECUTIONS, executions);
    wasm_tcg_metric_add(RK_WEB_WASM_TCG_TCI_EXECUTION_SAMPLES,
                        tci_execution_samples_pending);
    wasm_tcg_metric_add(RK_WEB_WASM_TCG_COMPILE_THROTTLE_DEFERRALS,
                        compile_throttle_deferrals_pending);
    tci_execution_samples_pending = 0;
    compile_throttle_deferrals_pending = 0;
    execution_metrics_first_publish = false;
}

static inline void trysleep(void)
{
    /*
     * Even during running TBs continuously, try to return the control
     * to the browser periodically and allow browsers doing tasks.
     */
    if (--exec_cnt == 0) {
        publish_execution_metrics();
        if (instantiate_num != INSTANTIATE_NUM_HOT &&
            emscripten_get_now() - instantiate_start_ms >= INSTANTIATE_HOT_DELAY_MS) {
            instantiate_num = INSTANTIATE_NUM_HOT;
        }
        double now = emscripten_get_now();
        if (now >= instance_maintenance_ms) {
            wasm_tcg_metric_inc(RK_WEB_WASM_TCG_MAINTENANCE_CHECKS);
            instance_maintenance_ms = now + EVICTION_INTERVAL_MS;
            if (instance_pending_gc > 0) {
                wasm_tcg_metric_inc(RK_WEB_WASM_TCG_VCPU_YIELDS);
                emscripten_sleep(0);
                check_gc_completion();
            } else if (should_evict_instances()) {
                int removed = remove_cold_instances();

                if (removed > 0) {
                    wasm_tcg_metric_inc(RK_WEB_WASM_TCG_VCPU_YIELDS);
                    emscripten_sleep(0);
                    check_gc_completion();
                }
            }
        }
        exec_cnt = MAX_EXEC_NUM;
    }
}

static int thread_idx_max;

static void init_wasm(void)
{
    thread_idx = qatomic_fetch_inc(&thread_idx_max);
    ctx.stack = g_malloc(TCG_STATIC_CALL_ARGS_SIZE + TCG_STATIC_FRAME_SIZE);
    ctx.buf128 = g_malloc(16);
    ctx.tci_tb_ptr = (uint32_t *)&tci_tb_ptr;
    init_wasm_js(&instance_done_gc);
    instantiate_start_ms = emscripten_get_now();
}

static __thread bool initdone;

uintptr_t tcg_qemu_tb_exec(CPUArchState *env, const void *v_tb_ptr)
{
    if (!initdone) {
        init_wasm();
        initdone = true;
    }
    ctx.env = env;
    ctx.tb_ptr = (void *)v_tb_ptr;
    while (true) {
        trysleep();
        uintptr_t res;
        wasm_tb_func tb_func = get_instance_from_tb(ctx.tb_ptr);
        if (tb_func) {
            /*
             * Call the Wasm instance
             */
            res = call_wasm_tb(tb_func, &ctx);
        } else if (!inc_counter(ctx.tb_ptr)) {
            /*
             * Run it on TCI because the counter value is small
             */
            res = execute_tci(env);
        } else if (emscripten_get_now() < instance_compile_after_ms) {
            compile_throttle_deferrals_pending++;
            set_counter_local(ctx.tb_ptr,
                              instantiate_num - INSTANTIATE_COMPILE_RETRY);
            res = execute_tci(env);
        } else if (!reserve_instance()) {
            /*
             * The cache is full. Maintenance runs at a bounded periodic
             * checkpoint; this execution stays on TCI without scanning.
             */
            set_counter_local(ctx.tb_ptr, -INSTANTIATE_CACHE_REHEAT);
            res = execute_tci(env);
        } else {
            /*
             * Instantiate and run the Wasm module
             */
            struct WasmTBHeader *header = (struct WasmTBHeader *)ctx.tb_ptr;
            double compile_started_ms = emscripten_get_now();

            wasm_tcg_metric_inc(RK_WEB_WASM_TCG_COMPILE_ATTEMPTS);
            tb_func = (wasm_tb_func)instantiate_wasm(header->wasm_ptr,
                                                     header->wasm_size,
                                                     header->import_ptr,
                                                     header->import_size,
                                                     &compilations_pending_global,
                                                     &compilation_after_ms_global,
                                                     INSTANTIATE_COMPILE_INTERVAL_MS);
            double compile_elapsed_ms = emscripten_get_now() -
                                        compile_started_ms;
            wasm_tcg_metric_add(RK_WEB_WASM_TCG_COMPILE_TIME_US,
                                (uint64_t)(compile_elapsed_ms * 1000.0));
            instance_compile_after_ms = emscripten_get_now() +
                                        INSTANTIATE_COMPILE_INTERVAL_MS;
            if (tb_func == (wasm_tb_func)(uintptr_t)-1) {
                wasm_tcg_metric_inc(RK_WEB_WASM_TCG_COMPILE_RETRIES);
                qatomic_dec(&instances_global);
                set_counter_local(ctx.tb_ptr,
                                  instantiate_num - INSTANTIATE_COMPILE_RETRY);
                res = execute_tci(env);
            } else if (tb_func == (wasm_tb_func)(uintptr_t)(-2)) {
                wasm_tcg_metric_inc(RK_WEB_WASM_TCG_COMPILE_FAILURES);
                wasm_tcg_metric_inc(RK_WEB_WASM_TCG_CIRCUIT_BREAKER_TRIPS);
                qatomic_dec(&instances_global);
                set_counter_local(ctx.tb_ptr, -INSTANTIATE_CACHE_REHEAT);
                res = execute_tci(env);
            } else if (tb_func) {
                add_instance(tb_func, ctx.tb_ptr);
                res = call_wasm_tb(tb_func, &ctx);
            } else {
                wasm_tcg_metric_inc(RK_WEB_WASM_TCG_CIRCUIT_BREAKER_REJECTS);
                qatomic_dec(&instances_global);
                set_counter_local(ctx.tb_ptr, -INSTANTIATE_CACHE_REHEAT);
                res = execute_tci(env);
            }
        }
        if (!ctx.tb_ptr) {
            return res;
        }
    }
}
