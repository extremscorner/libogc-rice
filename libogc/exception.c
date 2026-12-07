/*-------------------------------------------------------------

exception.c -- PPC exception handling support

Copyright (C) 2004 - 2026
Michael Wiedenbauer (shagkur)
Dave Murphy (WinterMute)
Extrems' Corner.org

This software is provided 'as-is', without any express or implied
warranty.  In no event will the authors be held liable for any
damages arising from the use of this software.

Permission is granted to anyone to use this software for any
purpose, including commercial applications, and to alter it and
redistribute it freely, subject to the following restrictions:

1.	The origin of this software must not be misrepresented; you
must not claim that you wrote the original software. If you use
this software in a product, an acknowledgment in the product
documentation would be appreciated but is not required.

2.	Altered source versions must be plainly marked as such, and
must not be misrepresented as being the original software.

3.	This notice may not be removed or altered from any source
distribution.

-------------------------------------------------------------*/

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <signal.h>
#include "asm.h"
#include "processor.h"
#include "cache.h"
#include "irq.h"
#include "context.h"

#include "system.h"

#include "gx.h"
#include "si.h"
#include "pad.h"
#include "exi.h"
#include "consol.h"
#include "lwp_threads.h"
#include "ios.h"

#include "video.h"
#include "video_types.h"

//#define _EXC_DEBUG

#define CPU_STACK_TRACE_DEPTH		10

typedef struct _framerec {
	struct _framerec *up;
	void *lr;
} frame_rec, *frame_rec_t;

static int reload_timer = -1;
static u32 rumble_cmds[PAD_CHANMAX] = {
	PAD_MOTOR_STOP, PAD_MOTOR_STOP, PAD_MOTOR_STOP, PAD_MOTOR_STOP
};

void __exception_sethandler(u32 nExcept, void (*pHndl)(frame_context*));

extern void irq_exceptionhandler();
extern void dec_exceptionhandler();
extern void default_exceptionhandler();
extern void __dsp_shutdown();
extern void __reload();

extern const u8 exceptionhandler_start[],exceptionhandler_patch[],exceptionhandler_end[];

void (*exceptionhandler_table[NUM_EXCEPTIONS])(frame_context*);

static const u32 exception_location[NUM_EXCEPTIONS] = {
		0x00000100, 0x00000200, 0x00000300, 0x00000400,
		0x00000500, 0x00000600, 0x00000700, 0x00000800,
		0x00000900, 0x00000C00, 0x00000D00, 0x00000F00,
		0x00001300, 0x00001400, 0x00001700 };

static const char *exception_name[NUM_EXCEPTIONS] = {
		"System Reset", "Machine Check", "DSI", "ISI",
		"Interrupt", "Alignment", "Program", "Floating Point",
		"Decrementer", "System Call", "Trace", "Performance",
		"IABR", "Reserved", "Thermal"};

static const u8 exception_signal[NUM_EXCEPTIONS] = {
		SIGHUP, SIGSEGV, SIGSEGV, SIGBUS,
		SIGINT, SIGBUS, SIGTRAP, SIGFPE,
		SIGALRM, SIGSYS, SIGTRAP, SIGILL,
		SIGTRAP, SIGFPE, SIGHUP };

void __exception_load(u32 nExcept,const void *data,u32 len,const void *patch)
{
	void *pAddr = (void*)(0x80000000|exception_location[nExcept]);
	memcpy(pAddr,data,len);
	if(patch)
		*(u32*)((u32)pAddr+(patch-data)) |= nExcept;

	DCFlushRange(pAddr,len);
	ICInvalidateRange(pAddr,len);
}

void __exception_init()
{
	s32 i;
#ifdef _EXC_DEBUG
	kprintf("__exception_init()\n\n");
#endif
	// init all exceptions with the default handler & vector code
	for(i=0;i<NUM_EXCEPTIONS;i++) {
		// load default exception vector handler code
		__exception_load(i,exceptionhandler_start,(exceptionhandler_end-exceptionhandler_start),exceptionhandler_patch);
		//set default exception handler into table
		__exception_sethandler(i,default_exceptionhandler);
	}
	__exception_sethandler(EX_INT,irq_exceptionhandler);
	__exception_sethandler(EX_DEC,dec_exceptionhandler);

	mtmsr(mfmsr()|(MSR_ME|MSR_RI));
}

void __exception_close(u32 nExcept)
{
	u32 level;
	void *pAddr = (void*)(0x80000000|exception_location[nExcept]);

	_CPU_ISR_Disable(level);
	__exception_sethandler(nExcept,NULL);

	*(u32*)pAddr = 0x4C000064;
	DCFlushRange(pAddr,0x100);
	ICInvalidateRange(pAddr,0x100);
	_CPU_ISR_Restore(level);
}

void __exception_closeall()
{
	s32 i;
	mtmsr((mfmsr()&~MSR_EE)|(MSR_FP|MSR_RI));

	for(i=0;i<NUM_EXCEPTIONS;i++) {
		__exception_close(i);
	}
}

void __exception_sethandler(u32 nExcept, void (*pHndl)(frame_context*))
{
	exceptionhandler_table[nExcept] = pHndl;
}

static void _cpu_print_stack(void *pc,void *lr,void *r1)
{
	register u32 i = 0;
	register frame_rec_t l,p = (frame_rec_t)lr;

	l = p;
	p = r1;
	if(!p) __asm__ __volatile__("mr %0,%%r1" : "=r"(p));

	kprintf("\n\tSTACK DUMP:");

	for(i=0;i<CPU_STACK_TRACE_DEPTH-1 && p->up;p=p->up,i++) {
		if(i%4) kprintf(" --> ");
		else {
			if(i>0) kprintf(" -->\n\t");
			else kprintf("\n\t");
		}

		switch(i) {
			case 0:
				if(pc) kprintf("%p",pc);
				break;
			case 1:
				if(!l) l = (frame_rec_t)mfspr(8);
				kprintf("%p",(void*)l);
				break;
			default:
				kprintf("%p",(void*)(p->up->lr));
				break;
		}
	}
}

void __exception_setrumble(s32 chan,u32 cmd)
{
	rumble_cmds[chan] = cmd;
}

void __exception_setreload(int t)
{
	reload_timer = t*50;
}

static void waitForReload()
{
	PAD_Init();

	while(!PAD_Sync())
		SI_Sync();

	PAD_ControlAllMotors(rumble_cmds);

	if(reload_timer > 0)
		kprintf("\n\tReloading in %d seconds\n", reload_timer/50);

	while ( 1 )
	{
		PAD_ScanPads();

		u16 buttonsDown = PAD_ButtonsDown(0) | PAD_ButtonsDown(1) | PAD_ButtonsDown(2) | PAD_ButtonsDown(3);

		if( buttonsDown || SYS_ButtonsDown() || reload_timer == 0 )
		{
			kprintf("\n\tReload\n\n\n");
			__reload ();
		}

		while(!PAD_Sync())
			SI_Sync();

		udelay(20000);
		if(reload_timer > 0)
			reload_timer--;
	}
}

//just implement core for unrecoverable exceptions.
void __attribute__((weak)) c_default_exceptionhandler(frame_context *pCtx,u32 dsisr,u32 dar)
{
	void *framebuffer;
	u16 xstart,ystart;
	u16 xres,yres,stride;

	__dsp_shutdown();
	GX_AbortFrame();
	VIDEO_GetFrameBufferPan(&xstart,&ystart,&xres,&yres,&stride);
	framebuffer = VIDEO_GetCurrentFramebuffer();
	CON_Init(framebuffer,xstart,ystart,xres,yres,stride*VI_DISPLAY_PIX_SZ);
	CON_EnableGecko(EXI_CHANNEL_1, true);
	raise(exception_signal[pCtx->nExcept]);

	kprintf("\n\n\n\tException (%s) occurred!\n",
		(pCtx->nExcept==EX_DSI && (dsisr&DSISR_DABR)) ? "DABR" :
		(pCtx->nExcept==EX_PRG && (pCtx->srr1&SRR1_PRG_TRAP)) ? "Trap" :
		exception_name[pCtx->nExcept]);

	kprintf("\tGPR00 %08X GPR08 %08X GPR16 %08X GPR24 %08X\n", pCtx->gpr[0], pCtx->gpr[8], pCtx->gpr[16], pCtx->gpr[24]);
	kprintf("\tGPR01 %08X GPR09 %08X GPR17 %08X GPR25 %08X\n", pCtx->gpr[1], pCtx->gpr[9], pCtx->gpr[17], pCtx->gpr[25]);
	kprintf("\tGPR02 %08X GPR10 %08X GPR18 %08X GPR26 %08X\n", pCtx->gpr[2], pCtx->gpr[10], pCtx->gpr[18], pCtx->gpr[26]);
	kprintf("\tGPR03 %08X GPR11 %08X GPR19 %08X GPR27 %08X\n", pCtx->gpr[3], pCtx->gpr[11], pCtx->gpr[19], pCtx->gpr[27]);
	kprintf("\tGPR04 %08X GPR12 %08X GPR20 %08X GPR28 %08X\n", pCtx->gpr[4], pCtx->gpr[12], pCtx->gpr[20], pCtx->gpr[28]);
	kprintf("\tGPR05 %08X GPR13 %08X GPR21 %08X GPR29 %08X\n", pCtx->gpr[5], pCtx->gpr[13], pCtx->gpr[21], pCtx->gpr[29]);
	kprintf("\tGPR06 %08X GPR14 %08X GPR22 %08X GPR30 %08X\n", pCtx->gpr[6], pCtx->gpr[14], pCtx->gpr[22], pCtx->gpr[30]);
	kprintf("\tGPR07 %08X GPR15 %08X GPR23 %08X GPR31 %08X\n", pCtx->gpr[7], pCtx->gpr[15], pCtx->gpr[23], pCtx->gpr[31]);
	kprintf("\tLR %08X SRR0 %08X SRR1 %08X MSR %08X\n", pCtx->lr, pCtx->srr0, pCtx->srr1, mfmsr());
	kprintf("\tDAR %08X DSISR %08X\n", dar, dsisr);

	_cpu_print_stack((void*)pCtx->srr0,(void*)pCtx->lr,(void*)pCtx->gpr[1]);

	if((pCtx->nExcept==EX_DSI) || (pCtx->nExcept==EX_FP)) {
		u32 i;
		u32 *pAddr = (u32*)pCtx->srr0;
		kprintf("\n\n\tCODE DUMP:\n");
		for (i=0; i<12; i+=4)
			kprintf("\t%p:  %08X %08X %08X %08X\n",
			&(pAddr[i]),pAddr[i], pAddr[i+1], pAddr[i+2], pAddr[i+3]);
	}

	waitForReload();
}
