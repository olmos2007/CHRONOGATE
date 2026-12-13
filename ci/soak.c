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
static double now(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)) exit(4);
    return t.tv_sec+t.tv_nsec*1e-9;
}
int main(int argc,char **argv){
    int seconds=argc==2?atoi(argv[1]):0;
    cg_config_t cfg;
    if(seconds<1 || load_config_or_die(k_three_sensor_config,&cfg) ||
       cg_core_init(&core,&cfg,NULL,NULL)) return 2;
    cg_core_set_window_sink(&core,record,NULL);
    cg_core_begin_session(&core,1,T0);
    double start=now(),last=start,log=start,max_gap=0;
    uint64_t n=0;
    for(;;){
        uint64_t stamp=T0+n*100*MS;
        cg_frame_wire_t frames[3];
        for(unsigned j=0;j<3;j++) frames[j]=mkframe(j+1,1,1,n&65535u,stamp);
        cg_ingest_result_t r;
        cg_core_ingest(&core,frames,3,stamp+MS,n+1,&r);
        if(r.status!=CG_STATUS_OK || r.accepted!=3 || r.rejected){
            fprintf(stderr,"batch %" PRIu64 " status %u accepted %u rejected %u\n",n,r.status,r.accepted,r.rejected);
            return 5;
        }
        cg_core_tick(&core,stamp+2*MS);
        if(++n%4096) continue;
        double t=now();
        if(t-last>max_gap) max_gap=t-last;
        if(t-last>10){fprintf(stderr,"continuity gap %.3f s\n",t-last);return 6;}
        last=t;
        if(t-log>=60 || t-start>=seconds || n==4096){
            printf("elapsed=%.3f frames=%" PRIu64 " windows=%" PRIu64 " max_checkpoint_gap=%.4f\n",t-start,3*n,windows,max_gap);
            fflush(stdout); log=t;
        }
        if(t-start>=seconds) break;
    }
    cg_flush_result_t fr;
    cg_core_flush(&core,T0+n*100*MS,&fr);
    if(windows!=n || core.stats.windows_closed!=n || core.stats.frames_accepted!=3*n ||
       core.stats.frames_rejected || core.stats.busy_batches || cg_core_pending_windows(&core)) return 7;
    printf("PASS frames=%" PRIu64 " windows=%" PRIu64 "\n",3*n,n);
    return 0;
}