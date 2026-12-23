// SPDX-License-Identifier: BSD-2-Clause-Patent
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "WsaStagingMerge.h"

typedef void (*Merge)(uint8_t*, uint8_t*, uint8_t*, size_t, int);
static uint32_t rng = 0x21a05671;
static uint32_t next_random(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

// Reference implementation from the Windows gfxstream staging path.
static void reference(uint8_t* guest, uint8_t* host, uint8_t* snapshot, size_t size, int upload) {
    if (memcmp(upload ? guest : host, snapshot, size) == 0) return;
    for (size_t i = 0; i < size; ++i) {
        const uint8_t current = guest[i];
        if (upload ? current != snapshot[i] : current == snapshot[i]) {
            const uint8_t value = upload ? current : host[i];
            if (upload) host[i] = value;
            else if (current != value) guest[i] = value;
            snapshot[i] = value;
        }
    }
}

enum { CAP = 8448, SAMPLES = 65 };
static int check(void) {
    static const size_t boundaries[] = {0,1,2,15,16,17,31,32,63,64,65,127,128,129,
                                         255,256,257,511,512,513,4095,4096,4097,8192};
    static uint8_t a[3][CAP], b[3][CAP];
    for (unsigned k = 0; k < 12288; ++k) {
        const size_t n = (k & 2) ? next_random() % 8193 :
            boundaries[(k >> 2) % (sizeof(boundaries) / sizeof(*boundaries))];
        const size_t offset = 1 + next_random() % 127;
        memset(a, 0xce, sizeof(a));
        for (size_t i = offset; i < n + offset; ++i) {
            const uint32_t r = next_random();
            a[2][i] = (uint8_t)r;
            a[0][i] = (r & 0x100) ? (uint8_t)(r >> 16) : a[2][i];
            a[1][i] = (r & 0x200) ? (uint8_t)(r >> 24) : a[2][i];
        }
        if (k % 5 == 0) memcpy(a[0],a[2],CAP);
        if (k % 7 == 0) memcpy(a[1],a[2],CAP);
        memcpy(b,a,sizeof(a));
        for (int j = 0; j < 3; ++j) {
            const int upload = (k+j) & 1;
            reference(a[0]+offset,a[1]+offset,a[2]+offset,n,upload);
            wsaMergeCoherentStaging(b[0]+offset,b[1]+offset,b[2]+offset,n,upload);
            if (memcmp(a,b,sizeof(a))) {
                printf("FAIL case=%u step=%d size=%zu offset=%zu\n",k,j,n,offset);
                return 1;
            }
        }
    }
    puts("PASS cases=12288 exchanges=36864 guards=verified");
    return 0;
}

static int compare_ticks(const void* a, const void* b) {
    const int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return (x>y) - (x<y);
}
static int bench(size_t n, int upload, size_t step) {
    uint8_t* g = (uint8_t*)calloc(n,3);
    if (!g) return 1;
    uint8_t* h = g+n;
    uint8_t* s = h+n;
    LARGE_INTEGER freq,a,b;
    QueryPerformanceFrequency(&freq);
    int64_t ticks[2][SAMPLES];
    Merge ops[] = {reference, wsaMergeCoherentStaging};
    for (int i=-4; i<SAMPLES; ++i) {
        for (int j=0; j<2; ++j) {
            const int op=(i+j)&1;
            uint8_t* from = upload ? g : h;
            if (step) {
                for (size_t k=0; k<n; k+=step) from[k] ^= 0x5a;
            }
            QueryPerformanceCounter(&a);
            ops[op](g,h,s,n,upload);
            QueryPerformanceCounter(&b);
            if (i>=0) ticks[op][i] = b.QuadPart-a.QuadPart;
            if (memcmp(g,h,n) || memcmp(h,s,n)) { free(g); return 1; }
        }
    }
    for (int i=0; i<2; ++i) qsort(ticks[i],SAMPLES,sizeof(int64_t),compare_ticks);
    const double us = 1e6/freq.QuadPart;
    printf("bytes=%zu upload=%d step=%zu old50=%.2f new50=%.2f old95=%.2f new95=%.2f us\n",
           n,upload,step,ticks[0][32]*us,ticks[1][32]*us,ticks[0][61]*us,ticks[1][61]*us);
    free(g);
    return 0;
}
int main(void) {
    if (check()) return 1;
    const size_t steps[]={0,4096,256,1};
    for (int dir=0; dir<2; ++dir)
        for (int j=0; j<4; ++j)
            if (bench(524288,dir,steps[j]) || bench(2752512,dir,steps[j])) return 2;
    return 0;
}
