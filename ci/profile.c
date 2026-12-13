#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include <stdlib.h>
#include <inttypes.h>
#include "cg_test_util.h"

static cg_core_t core;
static uint64_t windows;
static void record(void *ctx,const cg_window_record_t *w){
    (void)ctx;
    if(w->status!=CG_WSTATUS_OK || w->matched!=2 || !w->skew_valid ||
       w->skew_ns || w->pressure || w->skew_upper_ns || w->skew_lower_ns){
        fprintf(stderr,"unexpected window %" PRIu64 " status %u\n",windows,(unsigned)w->status);
        exit(3);
    }
    ++windows;
}
#include <sys/resource.h>
#define N 1000000u
#define WARM 20000u
static uint64_t samples[N];
static uint64_t ns(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)) exit(4);
    return (uint64_t)t.tv_sec*1000000000u+t.tv_nsec;
}
static int cmp(const void *a,const void *b){
    uint64_t x=*(const uint64_t*)a,y=*(const uint64_t*)b;
    return (x>y)-(x<y);
}
int main(void){
    cg_config_t cfg;
    if(load_config_or_die(k_three_sensor_config,&cfg)||cg_core_init(&core,&cfg,NULL,NULL))return 2;
    cg_core_set_window_sink(&core,record,NULL);
    cg_core_begin_session(&core,1,T0);
    for(uint64_t i=0;i<N+WARM;i++){
        uint64_t stamp=T0+i*100*MS;
        cg_frame_wire_t f[3];
        for(unsigned j=0;j<3;j++) f[j]=mkframe(j+1,1,1,i&65535u,stamp);
        cg_ingest_result_t r;
        uint64_t begin=ns();
        cg_core_ingest(&core,f,3,stamp+MS,i+1,&r);
        cg_core_tick(&core,stamp+2*MS);
        uint64_t elapsed=ns()-begin;
        if(r.status!=CG_STATUS_OK||r.accepted!=3||r.rejected)return 5;
        if(i>=WARM)samples[i-WARM]=elapsed;
    }
    cg_flush_result_t fr;
    cg_core_flush(&core,T0+(uint64_t)(N+WARM)*100*MS,&fr);
    if(windows!=N+WARM||cg_core_pending_windows(&core))return 6;
    struct rusage usage;
    if(getrusage(RUSAGE_SELF,&usage))return 7;
    qsort(samples,N,sizeof(*samples),cmp);
    printf("PROFILE n=%u p50_ns=%" PRIu64 " p99_ns=%" PRIu64 " p999_ns=%" PRIu64
           " max_ns=%" PRIu64 " pre_sort_peak_kib=%ld\n",N,samples[N/2-1],
           samples[N*99/100-1],samples[N*999/1000-1],samples[N-1],usage.ru_maxrss);
    return 0;
}
