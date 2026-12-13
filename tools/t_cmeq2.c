#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "arm64.h"
#include "arm64_internal.h"
#define ENTRY 0x1000u
static void emit(uint8_t*b,uint32_t i){memcpy(b,&i,4);}
static void run(uint32_t code, uint8_t*p0, uint8_t*p1, int rd, const char*tag){
    emu64*e=emu64_new(1u<<20);
    memcpy(e->fregs[0],p0,16); if(p1)memcpy(e->fregs[1],p1,16);
    emit(e->mem+ENTRY,code); emit(e->mem+ENTRY+4,0xD4000001u);
    int rc=emu64_run(e,ENTRY,1);
    printf("%-14s code=%08x rc=%d err=%d v%d:",tag,code,rc,e->last_err,rd);
    for(int i=0;i<16;i++)printf(" %02x",e->fregs[rd][i]);
    printf("\n"); emu64_free(e);
}
int main(void){
    uint8_t z[16]={0}, nz[16]={0x20,0x62,0x20,0x20,0x61,0x20,0x20,0x2d,1,2,3,4,5,6,7,8};
    uint8_t mix[16]={1,0,2,0,3,4,5,6,7,8,9,10,11,12,13,14};
    run(0x0E209800u,z,NULL,0,"z->cmeq v0");
    run(0x0E209800u,nz,NULL,0,"nz->cmeq v0");
    run(0x0E209800u,mix,NULL,0,"mix->cmeq v0");
    run(0x0E209801u,nz,nz,1,"nz->cmeq v1,v0");
    return 0;
}
