/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Freestanding C11 FastRPC wire protocol helpers shared by QcomFastrpcListener.h. */
#ifndef QCOM_FASTRPC_PROTO_H
#define QCOM_FASTRPC_PROTO_H

#include <stdint.h>
#include <stddef.h>

#define QCOM_FASTRPC_INIT_HANDLE              1u
#define QCOM_FASTRPC_RMID_INIT_ATTACH         0u
#define QCOM_FASTRPC_RMID_INIT_CREATE_STATIC  8u
#define QCOM_FASTRPC_PD_ROOT                  0u
#define QCOM_FASTRPC_PD_USER                  1u
#define QCOM_FASTRPC_PD_SENSORS               2u
#define QCOM_FASTRPC_ALIGN                    128u
#define QCOM_FASTRPC_MAX_FDLIST               16u
#define QCOM_FASTRPC_MAX_CRCLIST              64u
#define QCOM_FASTRPC_PAGE_SIZE                4096u
#define QCOM_FASTRPC_SID_INDEX                3ull

#define QCOM_FASTRPC_SCALARS(method, inbufs, outbufs) \
    ((((uint32_t)(method) & 0x1fu) << 24) | (((uint32_t)(inbufs) & 0xffu) << 16) | (((uint32_t)(outbufs) & 0xffu) << 8))

#pragma pack(push, 1)

typedef struct {
    uint64_t pv;
    uint64_t len;
} QcomFastrpcRemoteBuf;

typedef struct {
    uint32_t num;
    uint32_t pgidx;
} QcomFastrpcInvokeBuf;

typedef struct {
    uint64_t addr;
    uint64_t size;
} QcomFastrpcPhyPage;

typedef struct {
    int32_t  client_id;
    int32_t  tid;
    uint64_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint64_t addr;
    uint64_t size;
} QcomFastrpcMsg;

typedef struct {
    uint64_t ctx;
    int32_t  retval;
} QcomFastrpcInvokeRsp;

#pragma pack(pop)

static inline uint32_t qcom_fastrpc_align_up(uint32_t v, uint32_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static inline uint32_t qcom_fastrpc_meta_size(uint32_t nscalars)
{
    return (uint32_t)(
        (sizeof(QcomFastrpcRemoteBuf) + sizeof(QcomFastrpcInvokeBuf) + sizeof(QcomFastrpcPhyPage)) * nscalars +
        sizeof(uint64_t) * QCOM_FASTRPC_MAX_FDLIST +
        sizeof(uint32_t) * QCOM_FASTRPC_MAX_CRCLIST +
        sizeof(uint32_t));
}

static inline uint64_t qcom_fastrpc_iova(uint64_t pa)
{
    return (QCOM_FASTRPC_SID_INDEX << 32) | (pa & 0xffffffffull);
}

#endif /* QCOM_FASTRPC_PROTO_H */
