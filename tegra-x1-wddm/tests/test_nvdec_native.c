/* SPDX-License-Identifier: MIT */
/* Private transport controls with public KMT layouts and CPU substitutes.
 * No real KMT allocation, native device or decode completion is proved. */
#define WIN32_NO_STATUS
#include "nvdec_native.h"
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <d3dkmthk.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
static LONG create_status, destroy_status, close_status, delivery_status, operation_status;
static unsigned destroys, closes, escapes;
static int corrupt;
static const void *packet; /* that of the caller, if the call has one */
static uint8_t seen[64];   /* what followed the header */
NTSTATUS APIENTRY D3DKMTOpenAdapterFromLuid(const D3DKMT_OPENADAPTERFROMLUID *q)
{
   assert(q->AdapterLuid.LowPart==0x1234 && q->AdapterLuid.HighPart==0);
   ((D3DKMT_OPENADAPTERFROMLUID *)q)->hAdapter=10;return 0;
}
NTSTATUS APIENTRY D3DKMTCreateDevice(D3DKMT_CREATEDEVICE *q)
{ assert(q->hAdapter==10);if(!create_status)q->hDevice=20;return create_status; }
NTSTATUS APIENTRY D3DKMTDestroyDevice(const D3DKMT_DESTROYDEVICE *q)
{ assert(q->hDevice==20);++destroys;return destroy_status; }
NTSTATUS APIENTRY D3DKMTCloseAdapter(const D3DKMT_CLOSEADAPTER *q)
{ assert(q->hAdapter==10);++closes;return close_status; }
NTSTATUS APIENTRY D3DKMTEscape(const D3DKMT_ESCAPE *q)
{
   assert(q->hAdapter==10 && q->hDevice==20 && !q->hContext && q->Flags.Value==1 && q->Type==D3DKMT_ESCAPE_DRIVERPRIVATE);
   struct tg_nvdec_escape *h=q->pPrivateDriverData;
   assert(h->size==q->PrivateDriverDataSize && !h->result && !h->reserved);++escapes;
   assert(h->magic==TG_NVDEC_ESCAPE_MAGIC && h->version==TG_NVDEC_ESCAPE_VERSION);
   assert(h->size==sizeof(*h)+(h->input_bytes>h->output_bytes?h->input_bytes:h->output_bytes));
   assert(!packet || h==packet);
   assert(h->size-sizeof(*h)<=sizeof(seen));memcpy(seen,h+1,h->size-sizeof(*h));
   if(delivery_status)return delivery_status;
   h->result=operation_status;
   if(h->command==TG_NVDEC_ESCAPE_LOAD)h->session=31; /* retained even after failed boot */
   if(h->command==TG_NVDEC_ESCAPE_CLOSE && !operation_status)h->session=0;
   if(h->output_bytes)memset(h+1,0,h->output_bytes);
   if(corrupt==1)++h->session;
   if(corrupt==2)h->result=STATUS_PENDING;
   if(corrupt==3)++h->input_bytes;
   if(corrupt==4)h->version++;
   return 0;
}
/* Frames go in and out of one packet of the caller, without a copy. */
static void exchange(struct tg_nvdec_native *c)
{
   struct { struct tg_nvdec_escape h; uint8_t data[64]; } p, before;
   BOOL answered;
   const uint64_t session=c->session;
   for(unsigned i=0;i<sizeof(p.data);++i)p.data[i]=(uint8_t)(i*7+1);
   memset(&p.h,0xee,sizeof(p.h));before=p;packet=&p;
   /* Refused before anything is sent or changed. */
   unsigned calls=escapes;
   answered=TRUE;assert(tg_nvdec_native_exchange(c,TG_NVDEC_ESCAPE_DECODE,NULL,24,48,&answered)==STATUS_INVALID_PARAMETER && !answered);
   answered=TRUE;assert(tg_nvdec_native_exchange(NULL,TG_NVDEC_ESCAPE_DECODE,&p.h,24,48,&answered)==STATUS_INVALID_PARAMETER && !answered);
   answered=TRUE;assert(tg_nvdec_native_exchange(c,0,&p.h,24,48,&answered)==STATUS_INVALID_PARAMETER && !answered);
   answered=TRUE;assert(tg_nvdec_native_exchange(c,TG_NVDEC_ESCAPE_CLOSE+1,&p.h,24,48,&answered)==STATUS_INVALID_PARAMETER && !answered);
   answered=TRUE;assert(tg_nvdec_native_exchange(c,TG_NVDEC_ESCAPE_DECODE,&p.h,TG_NVDEC_ESCAPE_MAX_INPUT+1,48,&answered)==STATUS_INVALID_PARAMETER && !answered);
   answered=TRUE;assert(tg_nvdec_native_exchange(c,TG_NVDEC_ESCAPE_DECODE,&p.h,24,TG_NVDEC_ESCAPE_MAX_OUTPUT+1,&answered)==STATUS_INVALID_PARAMETER && !answered);
   answered=TRUE;assert(tg_nvdec_native_exchange(c,TG_NVDEC_ESCAPE_CLOSE,&p.h,0,4097,&answered)==STATUS_INVALID_PARAMETER && !answered);
   assert(tg_nvdec_native_exchange(c,TG_NVDEC_ESCAPE_DECODE,&p.h,24,48,NULL)==STATUS_INVALID_PARAMETER);
   assert(tg_nvdec_native_call(c,TG_NVDEC_ESCAPE_DECODE,p.data,TG_NVDEC_ESCAPE_MAX_INPUT+1,NULL,0)==STATUS_INVALID_PARAMETER);
   assert(tg_nvdec_native_call(c,TG_NVDEC_ESCAPE_DECODE,NULL,0,p.data,TG_NVDEC_ESCAPE_MAX_OUTPUT+1)==STATUS_INVALID_PARAMETER);
   assert(tg_nvdec_native_call(c,TG_NVDEC_ESCAPE_CLOSE,NULL,0,p.data,4097)==STATUS_INVALID_PARAMETER);
   answered=TRUE;assert(tg_nvdec_native_exchange(c,TG_NVDEC_ESCAPE_LOAD,&p.h,24,48,&answered)==STATUS_INVALID_HANDLE && !answered);
   assert(escapes==calls && !memcmp(&p,&before,sizeof(p)) && c->session==session);
   /* The input is what lies behind the header, and the answer replaces it: a
    * short input with a long answer, and the other way round. */
   for(unsigned i=0;i<2;++i) {
      const uint32_t in=i?56:24, out=i?16:48;
      for(LONG result=0;;result=STATUS_IO_TIMEOUT) {
         p=before;operation_status=result;answered=FALSE;
         assert(tg_nvdec_native_exchange(c,TG_NVDEC_ESCAPE_DECODE,&p.h,in,out,&answered)==result && answered);
         assert(!memcmp(seen,before.data,in) && c->session==session && escapes==++calls);
         for(unsigned k=0;k<sizeof(p.data);++k)assert(p.data[k]==(k<out?0:before.data[k]));
         if(result)break;
      }
   }
   operation_status=0;
   /* Without a believable answer there is none. */
   for(corrupt=1;corrupt<=4;++corrupt) {
      p=before;answered=TRUE;
      assert(tg_nvdec_native_exchange(c,TG_NVDEC_ESCAPE_DECODE,&p.h,24,48,&answered)==STATUS_DEVICE_PROTOCOL_ERROR);
      assert(!answered && c->session==session);
   }
   corrupt=0;delivery_status=STATUS_PENDING;p=before;answered=TRUE;
   assert(tg_nvdec_native_exchange(c,TG_NVDEC_ESCAPE_DECODE,&p.h,24,48,&answered)==STATUS_PENDING);
   assert(!answered && c->session==session && !memcmp(p.data,before.data,sizeof(p.data)));
   delivery_status=0;packet=NULL;
}
int main(void)
{
   struct tg_nvdec_native c={0};
   struct tg_gpu_adapter_info i={.version=TG_GPU_ADAPTER_ABI,.size=sizeof(i),
      .flags=TG_GPU_ADAPTER_LUID_VALID|TG_GPU_ADAPTER_NATIVE_SUBMIT,.luid_low=0x1234};
   create_status=STATUS_NO_MEMORY;close_status=STATUS_DEVICE_BUSY;
   assert(tg_nvdec_native_open(&c,&i)==STATUS_DEVICE_BUSY && c.adapter==10 && !c.device);
   close_status=0;assert(tg_nvdec_native_close(&c)==0 && !c.adapter);
   create_status=0;assert(tg_nvdec_native_open(&c,&i)==0 && c.device==20);
   operation_status=STATUS_IO_TIMEOUT;
   assert(tg_nvdec_native_call(&c,TG_NVDEC_ESCAPE_LOAD,NULL,0,NULL,0)==STATUS_IO_TIMEOUT && c.session==31);
   unsigned before=escapes;assert(tg_nvdec_native_call(&c,TG_NVDEC_ESCAPE_LOAD,NULL,0,NULL,0)==STATUS_INVALID_HANDLE && escapes==before);
   operation_status=0;
   for(corrupt=1;corrupt<=4;++corrupt) {
      ULONG output=99;
      assert(tg_nvdec_native_call(&c,TG_NVDEC_ESCAPE_STATUS,NULL,0,&output,sizeof(output))==STATUS_DEVICE_PROTOCOL_ERROR);
      assert(output==99 && c.session==31);
   }
   corrupt=0;delivery_status=STATUS_PENDING;
   assert(tg_nvdec_native_call(&c,TG_NVDEC_ESCAPE_STATUS,NULL,0,NULL,0)==STATUS_PENDING && c.session==31);
   delivery_status=0;exchange(&c);
   /* The other form copies both ways, and nothing where there is no answer. */
   uint32_t words[4]={1,2,3,4}, results[2]={5,6};
   assert(tg_nvdec_native_call(&c,TG_NVDEC_ESCAPE_CONFIGURE,words,sizeof(words),results,sizeof(results))==0);
   assert(!results[0] && !results[1] && words[0]==1 && words[3]==4 && !memcmp(seen,words,sizeof(words)));
   results[0]=5;results[1]=6;operation_status=STATUS_IO_TIMEOUT;
   assert(tg_nvdec_native_call(&c,TG_NVDEC_ESCAPE_CONFIGURE,words,sizeof(words),results,sizeof(results))==STATUS_IO_TIMEOUT);
   assert(!results[0] && !results[1]);
   assert(tg_nvdec_native_call(&c,TG_NVDEC_ESCAPE_CONFIGURE,NULL,4,results,sizeof(results))==STATUS_INVALID_PARAMETER);
   assert(tg_nvdec_native_call(&c,TG_NVDEC_ESCAPE_CONFIGURE,words,sizeof(words),NULL,4)==STATUS_INVALID_PARAMETER);
   operation_status=STATUS_DEVICE_BUSY;destroy_status=STATUS_DEVICE_BUSY;
   before=closes;assert(tg_nvdec_native_close(&c)==STATUS_DEVICE_BUSY && c.device==20 && c.adapter==10 && c.session==31 && closes==before);
   operation_status=destroy_status=0;
   assert(tg_nvdec_native_close(&c)==0 && !c.device && !c.adapter && !c.session && destroys==2);
   puts("PASS: real-layout KMT packet validation and retained cleanup failures (CPU only)");return 0;
}
