/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef DIVO_GPU_TERMINAL_H
#define DIVO_GPU_TERMINAL_H
/* The USB command path only touches this static mailbox, never an IOService
 * pointer or an MMIO mapping. Repeated pending requests coalesce. Closing
 * excludes new requests until the old owner has joined its retained worker. */
enum { GGT_STATUS=1, GGT_OBSERVE=2, GGT_ACTIVE=4, GGT_CLOSING=8 };
enum { GGT_HFI_PIN=16, GGT_HFI_STATUS=32, GGT_HFI_QUERY=64,
    GGT_HFI_POLL=128, GGT_HFI_LOG=256,
    GGT_GMU_LOAD=512, GGT_GMU_START=1024, GGT_GMU_STATUS=2048,
    GGT_STACK=4096, GGT_SHARE=8192, GGT_SMMU=16384, GGT_HFI_DOOR=32768,
    GGT_CLK=65536, GGT_HFI_TABLES=131072, GGT_HFI_CORE=262144, GGT_HFI_START=524288, GGT_HFI_GX=1048576, GGT_HFI_CP=2097152,
    GGT_HFI_GXEND=4194304, GGT_HFI_ZAP=8388608, GGT_HFI_TTBR0=16777216, GGT_HFI_COH=33554432, GGT_HFI_IRQ=67108864, GGT_HFI_CLIENTVM=134217728, GGT_HFI_SPIIRQ=268435456, GGT_HFI_PUBLISH=536870912, GGT_KMD_SELFTEST=1073741824,
    GGT_GMU_COMMANDS=GGT_GMU_LOAD|GGT_GMU_START|GGT_GMU_STATUS|GGT_HFI_DOOR|GGT_CLK,
    GGT_COMMANDS=GGT_STATUS|GGT_OBSERVE|GGT_HFI_PIN|GGT_HFI_STATUS|GGT_HFI_QUERY|GGT_HFI_POLL|GGT_HFI_LOG|GGT_GMU_COMMANDS|GGT_STACK|GGT_SHARE|GGT_SMMU|GGT_HFI_DOOR|GGT_CLK|GGT_HFI_TABLES|GGT_HFI_CORE|GGT_HFI_START|GGT_HFI_GX|GGT_HFI_CP|GGT_HFI_GXEND|GGT_HFI_ZAP|GGT_HFI_TTBR0|GGT_HFI_COH|GGT_HFI_IRQ|GGT_HFI_CLIENTVM|GGT_HFI_SPIIRQ|GGT_HFI_PUBLISH|GGT_KMD_SELFTEST };
enum { GGT_UNAVAILABLE, GGT_PREPARING, GGT_READY, GGT_STOPPING, GGT_STOPPED, GGT_FAILED };
struct gg_terminal_mailbox { unsigned requests, stage, mode; };
static inline int gg_terminal_equal(const char *a,const char *b)
{
    if(!a)return 0;
    while(*a && *a==*b){++a;++b;}
    return *a==*b;
}
static inline unsigned gg_terminal_command(const char *command)
{
    return gg_terminal_equal(command,"gpu.status")?GGT_STATUS:
        gg_terminal_equal(command,"gpu.observe")?GGT_OBSERVE:
        gg_terminal_equal(command,"gpu.hfi.pin")?GGT_HFI_PIN:
        gg_terminal_equal(command,"gpu.hfi.status")?GGT_HFI_STATUS:
        gg_terminal_equal(command,"gpu.hfi.query")?GGT_HFI_QUERY:
        gg_terminal_equal(command,"gpu.hfi.poll")?GGT_HFI_POLL:
        gg_terminal_equal(command,"gpu.hfi.log")?GGT_HFI_LOG:
        gg_terminal_equal(command,"gpu.gmu.load")?GGT_GMU_LOAD:
        gg_terminal_equal(command,"gpu.gmu.start")?GGT_GMU_START:
        gg_terminal_equal(command,"gpu.gmu.status")?GGT_GMU_STATUS:
        gg_terminal_equal(command,"gpu.hfi.door")?GGT_HFI_DOOR:
        gg_terminal_equal(command,"gpu.hfi.tables")?GGT_HFI_TABLES:
        gg_terminal_equal(command,"gpu.hfi.core")?GGT_HFI_CORE:
        gg_terminal_equal(command,"gpu.hfi.startcmd")?GGT_HFI_START:
        gg_terminal_equal(command,"gpu.hfi.gx")?GGT_HFI_GX:
        gg_terminal_equal(command,"gpu.hfi.cp")?GGT_HFI_CP:
        gg_terminal_equal(command,"gpu.hfi.gxend")?GGT_HFI_GXEND:
        gg_terminal_equal(command,"gpu.hfi.zap")?GGT_HFI_ZAP:
        gg_terminal_equal(command,"gpu.hfi.ttbr0")?GGT_HFI_TTBR0:
        gg_terminal_equal(command,"gpu.hfi.coh")?GGT_HFI_COH:
        gg_terminal_equal(command,"gpu.hfi.irq")?GGT_HFI_IRQ:
        gg_terminal_equal(command,"gpu.hfi.clientvm")?GGT_HFI_CLIENTVM:
        gg_terminal_equal(command,"gpu.hfi.spiirq")?GGT_HFI_SPIIRQ:
        gg_terminal_equal(command,"gpu.hfi.publish")?GGT_HFI_PUBLISH:
        gg_terminal_equal(command,"gpu.kmd.selftest")?GGT_KMD_SELFTEST:
        gg_terminal_equal(command,"gpu.clk")?GGT_CLK:
        gg_terminal_equal(command,"gpu.stack")?GGT_STACK:
        gg_terminal_equal(command,"gpu.share")?GGT_SHARE:
        gg_terminal_equal(command,"gpu.smmu")?GGT_SMMU:0;
}
static inline int gg_terminal_open(struct gg_terminal_mailbox *m)
{
    unsigned expected=0;
    return __atomic_compare_exchange_n(&m->requests,&expected,GGT_ACTIVE,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
static inline int gg_terminal_request(struct gg_terminal_mailbox *m,unsigned request)
{
    unsigned expected=__atomic_load_n(&m->requests,__ATOMIC_ACQUIRE);
    if(!request || (request&(request-1)) || (request&~GGT_COMMANDS))return 0;
    do {
        if(!(expected&GGT_ACTIVE))return 0;
    } while(!__atomic_compare_exchange_n(&m->requests,&expected,expected|request,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE));
    return 1;
}
static inline unsigned gg_terminal_take(struct gg_terminal_mailbox *m)
{
    return __atomic_fetch_and(&m->requests,~GGT_COMMANDS,__ATOMIC_ACQ_REL)&GGT_COMMANDS;
}
static inline unsigned gg_terminal_close(struct gg_terminal_mailbox *m)
{
    return __atomic_exchange_n(&m->requests,GGT_CLOSING,__ATOMIC_ACQ_REL)&GGT_COMMANDS;
}
static inline void gg_terminal_finish(struct gg_terminal_mailbox *m)
{
    __atomic_store_n(&m->requests,0u,__ATOMIC_RELEASE);
}
static inline const char *gg_terminal_stage_name(unsigned stage)
{
    const char *const names[]={"unavailable","preparing","host-memory-prepared","stopping","stopped","failed"};
    return stage<sizeof(names)/sizeof(names[0])?names[stage]:"invalid";
}
#endif
