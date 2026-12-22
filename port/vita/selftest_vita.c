/* The Vita's run of the wasm2c self-test (port/host64/selftest_host.c's checks, adapted): the
   synthetic module selftest_core_vita.c, built into a core module (app0:core.suprx) by
   build_vita_core.py exactly as the game's core is, loaded by vita_core.c, over
   guest_memory_vita.c and the ARMv7 fibers. No game
   code or data. Writes ux0:data/downhill/selftest.log and leaves; a FAIL line names each failed
   check, and the last line says PASS or how many failed.

   Left out from the 64-bit test: page-protection checks (a Vita app can't query or set them), the
   guard faults and out-of-bounds traps (no bounds checks here: an access to an unbacked page
   faults instead), and accesses across a RAM view's edge (selftest_core_vita.c). */
#include <psp2/kernel/processmgr.h>
#include <psp2/io/stat.h>
#include <psp2/rtc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wasm-rt.h"
#include "core_host.h"
#include "vita_core.h"
#include "memory_access.h"
#include "memory_layout.h"
#include "../include/guest.h"

int _newlib_heap_size_user = 48 * 1024 * 1024;  /* the fibers and guest blocks are memory blocks of their own */
static FILE *out;
static unsigned failed, checks;
#define CHECK(x) do { checks++; if (!(x)) { failed++; fprintf(out,"FAIL line %d: %s\n",__LINE__,#x); fflush(out); } } while (0)
typedef uint32_t u32;
struct w2c_env { void *core; };
/* The module's exports (vita_core.c binds them by name from core.suprx in the app's folder). */
static void *core;
static void (*core_instantiate)(void *, struct w2c_env *), (*core_free)(void *), (*rt_init)(void), (*rt_free)(void);
static wasm_rt_memory_t *(*core_memory)(void *);
static u32 *(*core_sp)(void *);
static u32 (*table_call)(void *, u32, u32), (*memory_test)(void *), (*result)(void *, u32);
static u32 (*float_test)(void *, u32, u32, u32, u32);
static void (*thread)(void *, u32);
static HostFiber root, threads[3];
static unsigned probes[3], switches;
static uint32_t minimum[3];

static uint32_t fpscr(void) { uint32_t f; __asm__ volatile("vmrs %0, fpscr" : "=r"(f)); return f; }
static unsigned fp_bits(void) { return (fpscr() >> 22) & 15u; }   /* RMode, FZ, DN, AHP */
#define FP_EE_EXPECTED 7u    /* RZ and FZ (fp_mode.c) */
#define FP_IEEE_EXPECTED 0u

static void w2c_env_host_fp_mode(struct w2c_env *env,u32 mode) { (void)env; host_fp_mode(mode); }
static void w2c_env_yield(struct w2c_env *env,u32 id) {
    (void)env; CHECK(id<=3);
    uint32_t sp=*core_sp(core), depth=wasm_rt_call_stack_depth;
    unsigned mode=fp_bits();
    ++switches; host_fiber_switch(id==3?root:threads[id]);
    CHECK(*core_sp(core)==sp);
    CHECK(wasm_rt_call_stack_depth==depth);
    CHECK(fp_bits()==mode);
}
static void w2c_env_probe(struct w2c_env *env,u32 id,u32 address,u32 depth) {
    (void)env; CHECK(id<3 && depth<=180);
    uint32_t top=host64_fiber_stack_top(threads[id]);
    CHECK(host_fiber_current()==threads[id]);
    CHECK(address>=top-0x40000+HOST64_PAGE && address+128<=top);
    CHECK(wasm_rt_call_stack_depth==182-depth);
    CHECK(fp_bits()==(id==1?FP_IEEE_EXPECTED:FP_EE_EXPECTED));
    if (address<minimum[id]) minimum[id]=address;
    probes[id]++;
}
static void entry(void *arg) { thread(core,(u32)(uintptr_t)arg); }
static void noop(void *arg) { (void)arg; }
__attribute__((noinline)) static uint32_t native_float(unsigned mode,unsigned op,uint32_t a,uint32_t b) {
    union { uint32_t u; float f; } x={a},y={b},z;
    host_fp_mode(mode);
    volatile float vx=x.f, vy=y.f;
    z.f=op?vx*vy:vx/vy; return z.u;
}
static const uint64_t windows[][2]={{0x0a000000,0x1000},{0x2a000000,0x1000},{0x3a000000,0x1000},{0x37fff000,0x1000},
        {0x70000000,0x4000},{0x10000000,0x10000},{0x11000000,0x10000},{0x12000000,0x2000}};
static void commit_windows(void) {
    for (unsigned i=0;i<sizeof windows/sizeof windows[0];i++)
        CHECK(host64_memory_commit(windows[i][0],windows[i][1]));
}
static void floats(void) {
    static const struct {unsigned op,a,b,rn,rz;} cases[]={
        {0,0x3f800000,0x40400000,0x3eaaaaab,0x3eaaaaaa},
        {0,0xbf800000,0x40400000,0xbeaaaaab,0xbeaaaaaa},
        {1,0x00800000,0x3f000000,0x00400000,0}, /* FTZ output */
        {1,0x00000001,0x4b000000,0x00800000,0}, /* DAZ input */
        {1,0x80800000,0x3f000000,0x80400000,0x80000000},
    };
    for (unsigned i=0;i<sizeof cases/sizeof cases[0];i++) for (unsigned mode=0;mode<2;mode++) {
        uint32_t expected=native_float(mode,cases[i].op,cases[i].a,cases[i].b);
        CHECK(expected==(mode?cases[i].rz:cases[i].rn));
        uint32_t got=float_test(core,mode,cases[i].op,cases[i].a,cases[i].b);
        CHECK(got==expected);
        fprintf(out,"float case %u mode %u: native %08x, module %08x (want %08x)\n",i,mode,expected,got,
                mode?cases[i].rz:cases[i].rn);
    }
    host_fp_mode(0); CHECK(fp_bits()==FP_IEEE_EXPECTED);
    host_fp_mode(1); CHECK(fp_bits()==FP_EE_EXPECTED);
    host_fp_mode(0);
}
static uint64_t now_us(void) { SceRtcTick t; sceRtcGetCurrentTick(&t); return t.tick; }
/* A rough speed figure: the module's deep recursion (the fiber test's work) timed on the root. */
static void timing(void) {
    uint64_t t0=now_us();
    for (unsigned r=0;r<20;r++) (void)table_call(core,r&1,r);
    uint64_t t1=now_us();
    unsigned n=0; volatile uint32_t sink=0;
    uint64_t t2=now_us();
    for (unsigned r=0;r<200000;r++) { sink+=table_call(core,r&1,r); n++; }
    uint64_t t3=now_us();
    fprintf(out,"speed: %u indirect calls into the module in %llu us (%.1f ns each)\n",n,
            (unsigned long long)(t3-t2),(double)(t3-t2)*1000.0/n);
    (void)t0; (void)t1; (void)sink;
}
int main(void) {
    sceIoMkdir("ux0:data/downhill",0777);
    out=fopen("ux0:data/downhill/selftest.log","w");
    if (!out) sceKernelExitProcess(1);
    setvbuf(out,NULL,_IOLBF,0);
    freopen("ux0:data/downhill/selftest.log","a",stderr);
    fprintf(out,"Downhill Domination Vita port: wasm2c self-test (no game code or data)\n");
    static const VitaSymbol imports[]={{"host_fp_mode",(void *)w2c_env_host_fp_mode},
        {"probe",(void *)w2c_env_probe},{"yield",(void *)w2c_env_yield}};
    char error[300];
    if (!vita_core_load("app0:core.suprx",imports,3,VITA_API_HASH,error,sizeof error)) {
        fprintf(out,"FAILED: %s\n",error); fclose(out); sceKernelExitProcess(0); return 0;
    }
    fprintf(out,"core module: %s\n",vita_core_built());
    core=vita_core_instance();
#define BIND(var,name) do { *(void **)&var=vita_core_export(name); CHECK(var!=NULL); if (!var) { fclose(out); sceKernelExitProcess(0); } } while (0)
    BIND(core_instantiate,"wasm2c_core_instantiate"); BIND(core_free,"wasm2c_core_free");
    BIND(rt_init,"wasm_rt_init"); BIND(rt_free,"wasm_rt_free"); BIND(core_memory,"memory");
    BIND(core_sp,"__stack_pointer"); BIND(table_call,"table_call"); BIND(memory_test,"memory_test");
    BIND(result,"result"); BIND(float_test,"float_test"); BIND(thread,"thread");
    struct w2c_env env={core};
    rt_init(); core_instantiate(core,&env);
    wasm_rt_memory_t *m=core_memory(core);
    fprintf(out,"instantiated: %u pages\n",(unsigned)m->pages);
    /* every view's page reaches canonical RAM; the same bytes through each */
    uint8_t *ram=host64_memory_address(m->data,0x08000000,1);
    for (unsigned off=0;off<0x2000000;off+=4096) {
        CHECK(host64_memory_address(m->data,0x28000000u+off,4)==ram+off);
        CHECK(host64_memory_address(m->data,0x38000000u+off,4)==ram+off);
        if (off>=0x400000) {
            CHECK(host64_memory_address(m->data,0x00000000u+off,4)==ram+off);
            CHECK(host64_memory_address(m->data,0x20000000u+off,4)==ram+off);
            CHECK(host64_memory_address(m->data,0x30000000u+off,4)==ram+off);
        }
    }
    CHECK(GADDR(ram+0x100)==0x08000100);
    CHECK((uint8_t *)GUEST(0x38000100)==ram+0x100);
    CHECK(*core_sp(core)==0x100000);
    CHECK(host64_memory_commit_stack(*core_sp(core)));
    commit_windows();
    CHECK(!host64_memory_commit(0x7ffff000,0x2000)); /* beyond the memory's size */
    CHECK(memory_test(core)==0);
    fprintf(out,"memory_test: %u\n",memory_test(core));
    CHECK(*(uint32_t *)GUEST(0x08000100)==33);
    CHECK(table_call(core,0,9)==26);
    CHECK(table_call(core,1,9)==27);
    uint32_t pages=(uint32_t)m->pages;
    CHECK(wasm_rt_grow_memory(m,0)==pages);
    CHECK(wasm_rt_grow_memory(m,1)==pages);
    CHECK(*(uint32_t *)GUEST(pages*65536u)==0);
    *(uint32_t *)GUEST(pages*65536u)=123;
    CHECK(wasm_rt_grow_memory(m,4096)==UINT32_MAX && m->pages==pages+1);
    floats();
    timing();
    host64_fiber_bind(core_sp(core)); root=host_fiber_main();
    uint32_t root_sp=*core_sp(core);
    for (unsigned i=0;i<3;i++) {
        threads[i]=host_fiber_create(entry,(void *)(uintptr_t)i); CHECK(threads[i]==i+1);
        CHECK(host64_fiber_stack_top(threads[i])==0x06040000+i*0x40000);
        minimum[i]=UINT32_MAX;
    }
    uint64_t f0=now_us();
    host_fiber_switch(threads[0]);
    uint64_t f1=now_us();
    CHECK(wasm_rt_call_stack_depth==0 && *core_sp(core)==root_sp);
    CHECK(fp_bits()==FP_IEEE_EXPECTED);
    for (unsigned id=0;id<3;id++) {
        uint32_t expected=0;
        for (unsigned d=0;d<=180;d++) for (unsigned i=0;i<32;i++) expected+=id*100000+d*32+i;
        expected*=20;
        CHECK(result(core,id)==expected && probes[id]==20*181);
        fprintf(out,"fiber %u: checksum %08x (module %08x), probes %u, lowest local %08x\n",id,expected,
                result(core,id),probes[id],minimum[id]);
    }
    fprintf(out,"fibers: %u switches, the three fibers' work took %llu us\n",switches,(unsigned long long)(f1-f0));
    CHECK(switches==63);
    uintptr_t (*ranges)[2]; CHECK(host_stack_ranges(&ranges)==3);
    CHECK(ranges[0][0]==0x06000000 && ranges[2][1]==0x060c0000);
    host_fiber_delete(threads[1]);
    CHECK(host_fiber_create(noop,NULL)==threads[1]);
    for (unsigned i=0;i<3;i++) host_fiber_delete(threads[i]);
    HostFiber slots[64];
    for (unsigned i=0;i<64;i++) {
        slots[i]=host_fiber_create(noop,NULL); CHECK(slots[i]==i+1);
        CHECK(host64_fiber_stack_top(slots[i])==0x06040000+i*0x40000);
    }
    CHECK(host_fiber_create(noop,NULL)==HOST_FIBER_NONE);
    CHECK(host_stack_ranges(&ranges)==64 && ranges[63][1]==0x07000000);
    host_fiber_delete(slots[0]); CHECK(host_fiber_create(noop,NULL)==slots[0]);
    host64_fiber_shutdown();
    core_free(core);
    /* a second instantiation after a full release */
    core_instantiate(core,&env);
    CHECK(host64_memory_commit_stack(*core_sp(core)));
    commit_windows(); CHECK(memory_test(core)==0);
    core_free(core); rt_free();
    if (failed) fprintf(out,"FAILED: %u of %u checks\n",failed,checks);
    else fprintf(out,"PASS: %u checks: views, hardware windows, growth, table, float bits, 3 fibers, 64 slots, cleanup\n",checks);
    fclose(out);
    sceKernelExitProcess(0);
    return 0;
}
