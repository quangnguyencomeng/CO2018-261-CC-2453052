/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * System OS module
 */
#include "cpu.h"
#include "timer.h"
#include "sched.h"
#include "loader.h"
#include "libmem.h"
#include "mm.h"
#ifdef MM64
#include "mm64.h"
#endif

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>

#include "sysbus.h"
#include "dpi_rtl.h"
#include "dma.h"

static int time_slot;
static int num_cpus;
static atomic_int done = 0;
static struct krnl_t os;

#ifdef MM_PAGING
static arg_t memramsz;
static arg_t memswpsz[PAGING_MAX_MMSWP];

struct mmpaging_ld_args {
	/* A dispatched argument struct to compact many-fields passing to loader */
	int vmemsz;
	struct memphy_struct *mram;
	struct memphy_struct **mswp;
	struct memphy_struct *active_mswp;
	int active_mswp_id;
	struct timer_id_t  *timer_id;
};
#endif

static struct ld_args{
	char ** path;
	unsigned long * start_time;
#ifdef MLQ_SCHED
	unsigned long * prio;
#endif
} ld_processes;
int num_processes;

static struct pcb_t **loaded_procs;
static pthread_mutex_t pcb_cleanup_lock = PTHREAD_MUTEX_INITIALIZER;

static void destroy_pcb(struct pcb_t *proc) {
	if (proc == NULL)
		return;

	pthread_mutex_lock(&pcb_cleanup_lock);
	if (loaded_procs != NULL) {
		for (int i = 0; i < num_processes; i++) {
			if (loaded_procs[i] == proc) {
				loaded_procs[i] = NULL;
				break;
			}
		}
	}
	pthread_mutex_unlock(&pcb_cleanup_lock);

#ifdef MM_PAGING
	if (proc->mm != NULL) {
		free_pcb_memph(proc);
		free(proc->mm);
		proc->mm = NULL;
	}
#endif
	if (proc->code != NULL) {
		free(proc->code->text);
		free(proc->code);
		proc->code = NULL;
	}
	free(proc->page_table);
	proc->page_table = NULL;
	free(proc);
}

struct cpu_args {
	struct timer_id_t * timer_id;
	int id;
};

static void * cpu_routine(void * args) {
	struct timer_id_t * timer_id = ((struct cpu_args*)args)->timer_id;
	int id = ((struct cpu_args*)args)->id;
	/* Check for new process in ready queue */
	int time_left = 0;
	struct pcb_t * proc = NULL;
	while (1) {
		/* Check the status of current process */
		if (proc == NULL) {
			/* No process is running, the we load new process from
		 	* ready queue */
			proc = get_proc();
			if (proc == NULL) {
				if (done && queue_empty()) {
					printf("\tCPU %d stopped\n", id);
					break;
				}
				next_slot(timer_id);
				continue;
			}
		}else if (proc->pc == proc->code->size) {
			/* The porcess has finish it job */
			printf("\tCPU %d: Processed %2d has finished\n",
				id ,proc->pid);
			remove_proc_from_running_list(proc);
			destroy_pcb(proc);
			proc = get_proc();
			time_left = 0;
		}else if (time_left == 0) {
			/* The process has done its job in current time slot */
			printf("\tCPU %d: Put process %2d to run queue\n",
				id, proc->pid);
			if (put_proc(proc)) {
				proc = get_proc();
			} else {
				/* Keep ownership of proc and retry after another time slice. */
				time_left = time_slot;
			}
		}
		
		/* Recheck process status after loading new process */
		if (proc == NULL && done && queue_empty()) {
			/* No process to run, exit */
			printf("\tCPU %d stopped\n", id);
			break;
		}else if (proc == NULL) {
			/* There may be new processes to run in
			 * next time slots, just skip current slot */
			next_slot(timer_id);
			continue;
		}else if (time_left == 0) {
			printf("\tCPU %d: Dispatched process %2d\n",
				id, proc->pid);
			time_left = time_slot;
		}
		
		/* Run current process */
		run(proc);
		time_left--;
		next_slot(timer_id);
	}
	detach_event(timer_id);
	pthread_exit(NULL);
	return NULL;
}


#ifdef MM_PAGING
static int os_bus_read_byte(void *ctx, uint64_t addr, uint8_t *val) {
	BYTE raw = 0;
	if (ctx == NULL || val == NULL)
		return -1;
	if (MEMPHY_read((struct memphy_struct *)ctx, (addr_t)addr, &raw) != 0)
		return -1;
	*val = (uint8_t)raw;
	return 0;
}

static int os_bus_write_byte(void *ctx, uint64_t addr, uint8_t val) {
	if (ctx == NULL)
		return -1;
	return MEMPHY_write((struct memphy_struct *)ctx, (addr_t)addr, (BYTE)val);
}
#endif

static void * co_processor(void *arg) {
	(void)arg;
	if (rtl_dma_init_simulation() != 0) {
		printf("Cannot initialize RTL simulation\n");
		dma_abort_and_shutdown();
		return (void*)1;
	}

	dma_co_processor_loop();
	rtl_dma_cleanup_simulation();
	return NULL;
}

static void * ld_routine(void * args) {
#ifdef MM_PAGING
	struct memphy_struct* mram = ((struct mmpaging_ld_args *)args)->mram;
	struct memphy_struct** mswp = ((struct mmpaging_ld_args *)args)->mswp;
	struct memphy_struct* active_mswp = ((struct mmpaging_ld_args *)args)->active_mswp;
	int active_mswp_id = ((struct mmpaging_ld_args *)args)->active_mswp_id;
	struct timer_id_t * timer_id = ((struct mmpaging_ld_args *)args)->timer_id;
#else
	struct timer_id_t * timer_id = (struct timer_id_t*)args;
#endif
	int i = 0;
	printf("ld_routine\n");
#ifdef MM_PAGING
	os.mram = mram;
	os.mswp = mswp;
	os.active_mswp = active_mswp;
	os.active_mswp_id = (uint32_t)active_mswp_id;
	os.mm = (struct mm_struct*)malloc(sizeof(struct mm_struct));
	init_mm(os.mm, NULL);
#endif
	while (i < num_processes) {
		struct pcb_t * proc = load(ld_processes.path[i]);
		proc->krnl = &os;
		pthread_mutex_lock(&pcb_cleanup_lock);
		if (loaded_procs != NULL)
			loaded_procs[i] = proc;
		pthread_mutex_unlock(&pcb_cleanup_lock);

#ifdef MLQ_SCHED
		proc->prio = ld_processes.prio[i];
#endif
		while (current_time() < ld_processes.start_time[i]) {
			next_slot(timer_id);
		}
#ifdef MM_PAGING
		proc->mm = (struct mm_struct*)malloc(sizeof(struct mm_struct));
		init_mm(proc->mm, proc);
#endif
#ifdef MLQ_SCHED
		printf("\tLoaded a process at %s, PID: %d PRIO: %lu\n",
			ld_processes.path[i], proc->pid, ld_processes.prio[i]);
#else
		printf("\tLoaded a process at %s, PID: %d\n",
			ld_processes.path[i], proc->pid);
#endif
		enum sched_add_result add_result;
		do {
			add_result = add_proc(proc);
			if (add_result == SCHED_ADD_FULL)
				next_slot(timer_id);
		} while (add_result == SCHED_ADD_FULL);

		if (add_result == SCHED_ADD_INVALID) {
			fprintf(stderr, "Cannot enqueue loaded process PID %u\n", proc->pid);
			exit(EXIT_FAILURE);
		}
		free(ld_processes.path[i]);
		i++;
		next_slot(timer_id);
	}
	free(ld_processes.path);
	free(ld_processes.start_time);
#ifdef MLQ_SCHED
	free(ld_processes.prio);
#endif
	done = 1;
	detach_event(timer_id);
	pthread_exit(NULL);
	return NULL;
}

#ifdef MM_PAGING
static void cleanup_memphy_device(struct memphy_struct *mp) {
	if (mp == NULL)
		return;
	while (mp->free_fp_list != NULL) {
		struct framephy_struct *fp = mp->free_fp_list;
		mp->free_fp_list = fp->fp_next;
		free(fp);
	}
	free(mp->storage);
	mp->storage = NULL;
	mp->maxsz = 0;
}
#endif

#ifdef MM_PAGING
#ifndef MM_FIXED_MEMSZ
static int parse_u64_line(FILE *file, uint64_t *vals, int max_vals) {
	char line[256];
	while (fgets(line, sizeof(line), file) != NULL) {
		int count = 0;
		char *p = line;
		while (count < max_vals) {
			while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
				p++;
			if (*p == '\0')
				break;
			char *endp = NULL;
			vals[count] = strtoull(p, &endp, 0);
			if (endp == p)
				break;
			count++;
			p = endp;
		}
		if (count > 0)
			return count;
	}
	return 0;
}
#endif
#endif

static void read_config(const char * path) {
	FILE * file;
	if ((file = fopen(path, "r")) == NULL) {
		printf("Cannot find configure file at %s\n", path);
		exit(1);
	}
	fscanf(file, "%d %d %d\n", &time_slot, &num_cpus, &num_processes);
	ld_processes.path = (char**)malloc(sizeof(char*) * num_processes);
	ld_processes.start_time = (unsigned long*)
		malloc(sizeof(unsigned long) * num_processes);
	loaded_procs = (struct pcb_t**)calloc(
		num_processes > 0 ? (size_t)num_processes : 1,
		sizeof(struct pcb_t*)
	);
#ifdef MM_PAGING
	int sit;
#ifdef MM_FIXED_MEMSZ
	/* We provide here a back compatible with legacy OS simulatiom config file
         * In which, it have no addition config line for Mema, keep only one line
	 * for legacy info 
         *  [time slice] [N = Number of CPU] [M = Number of Processes to be run]
         */
        os.kernel_base_addr = 0;
        memramsz  =  0x10000000;
        memswpsz[0] = 0x1000000;
	for(sit = 1; sit < PAGING_MAX_MMSWP; sit++)
		memswpsz[sit] = 0;
#else
	/* Read optional [KERNEL_BASE_ADDR] and physical memory sizes:
	 *   [KERNEL_BASE_ADDR]                      (optional, PDF Section 2.2.5)
	 *   [RAM_SZ] [SWP_SZ_0] ... [SWP_SZ_3]
	 */
	uint64_t mem_vals[1 + PAGING_MAX_MMSWP] = {0};
	int nvals = parse_u64_line(file, mem_vals, 1 + PAGING_MAX_MMSWP);
	if (nvals == 1) {
		os.kernel_base_addr = (addr_t)mem_vals[0];
		nvals = parse_u64_line(file, mem_vals, 1 + PAGING_MAX_MMSWP);
	} else {
		os.kernel_base_addr = 0;
	}
	if (nvals < 1 + PAGING_MAX_MMSWP) {
		fprintf(stderr, "Invalid memory configuration in %s\n", path);
		fclose(file);
		exit(1);
	}
	memramsz = (arg_t)mem_vals[0];
	for(sit = 0; sit < PAGING_MAX_MMSWP; sit++)
		memswpsz[sit] = (arg_t)mem_vals[sit + 1];
#endif
#endif

#ifdef MLQ_SCHED
	ld_processes.prio = (unsigned long*)
		malloc(sizeof(unsigned long) * num_processes);
#endif
	int i;
	for (i = 0; i < num_processes; i++) {
		ld_processes.path[i] = (char*)malloc(sizeof(char) * 100);
		ld_processes.path[i][0] = '\0';
		strcat(ld_processes.path[i], "input/proc/");
		char proc[100];
#ifdef MLQ_SCHED
		fscanf(file, "%lu %s %lu\n", &ld_processes.start_time[i], proc, &ld_processes.prio[i]);
#else
		fscanf(file, "%lu %s\n", &ld_processes.start_time[i], proc);
#endif
		strcat(ld_processes.path[i], proc);
	}
	fclose(file);
}

int main(int argc, char * argv[]) {
	/* Read config */
	if (argc != 2) {
		printf("Usage: os [path to configure file]\n");
		return 1;
	}
	char path[100];
	path[0] = '\0';
	strcat(path, "input/");
	strcat(path, argv[1]);
	read_config(path);

	pthread_t * cpu = (pthread_t*)malloc(num_cpus * sizeof(pthread_t));
	pthread_t * dma = (pthread_t*)malloc(sizeof(pthread_t));
	struct cpu_args * args =
		(struct cpu_args*)malloc(sizeof(struct cpu_args) * num_cpus);
	pthread_t ld;
	
	/* Init timer */
	int i;
	for (i = 0; i < num_cpus; i++) {
		args[i].timer_id = attach_event();
		args[i].id = i;
	}
	struct timer_id_t * ld_event = attach_event();
	start_timer();

#ifdef MM_PAGING
	/* Init all MEMPHY include 1 MEMRAM and n of MEMSWP */
	int rdmflag = 1; /* By default memphy is RANDOM ACCESS MEMORY */

	struct memphy_struct mram;
	struct memphy_struct mswp[PAGING_MAX_MMSWP];

	/* Create MEM RAM */
	init_memphy(&mram, memramsz, rdmflag);

	/* Bind OS physical RAM to system bus and register async DMA hooks */
	dma_reset_state();
	sysbus_bind_os_ram((uint8_t *)mram.storage,
	                   mram.maxsz > 0 ? (size_t)mram.maxsz : 0,
	                   &mram, os_bus_read_byte, os_bus_write_byte);
	os.dma_wait_fn = dma_wait_proc;
	libmem_register_dma_ops(dma_async_enqueue, dma_wait_proc);

        /* Create all MEM SWAP */ 
	int sit;
	for(sit = 0; sit < PAGING_MAX_MMSWP; sit++)
	       init_memphy(&mswp[sit], memswpsz[sit], rdmflag);

	/* In Paging mode, it needs passing the system mem to each PCB through loader*/
	struct mmpaging_ld_args *mm_ld_args = (struct mmpaging_ld_args*)malloc(sizeof(struct mmpaging_ld_args));

	mm_ld_args->timer_id = ld_event;
	mm_ld_args->mram = (struct memphy_struct *) &mram;
	mm_ld_args->mswp = (struct memphy_struct**) &mswp;
	mm_ld_args->active_mswp = (struct memphy_struct *) &mswp[0];
        mm_ld_args->active_mswp_id = 0;


#endif

	/* Init scheduler */
	init_scheduler();
#ifndef MM_PAGING
	dma_reset_state();
#endif

	/* Run co-processor, loader, and CPUs */
	pthread_create(dma, NULL, co_processor, NULL);
#ifdef MM_PAGING
	pthread_create(&ld, NULL, ld_routine, (void*)mm_ld_args);
#else
	pthread_create(&ld, NULL, ld_routine, (void*)ld_event);
#endif
	for (i = 0; i < num_cpus; i++) {
		pthread_create(&cpu[i], NULL,
			cpu_routine, (void*)&args[i]);
	}

	/* Wait for CPU and loader finishing */
	for (i = 0; i < num_cpus; i++) {
		pthread_join(cpu[i], NULL);
	}
	pthread_join(ld, NULL);

	/* Drain asynchronous DMA queue and join co-processor before tearing down RAM */
	dma_request_shutdown();
	pthread_join(*dma, NULL);

	/* Stop timer */
	stop_timer();
	finish_scheduler();

	/* Clean up any remaining PCBs (e.g., processes purged by sys_killall) */
	if (loaded_procs != NULL) {
		for (i = 0; i < num_processes; i++) {
			if (loaded_procs[i] != NULL)
				destroy_pcb(loaded_procs[i]);
		}
		free(loaded_procs);
		loaded_procs = NULL;
	}

#ifdef MM_PAGING
	os.dma_wait_fn = NULL;
	libmem_register_dma_ops(NULL, NULL);
	sysbus_unbind_os_ram();
	if (os.mm != NULL) {
#ifdef MM64
		mm64_reclaim_frames(os.mm, &os);
		destroy_mm(os.mm);
#endif
		free(os.mm);
		os.mm = NULL;
	}
	cleanup_memphy_device(&mram);
	for (sit = 0; sit < PAGING_MAX_MMSWP; sit++)
		cleanup_memphy_device(&mswp[sit]);
	free(mm_ld_args);
#endif
	free(args);
	free(dma);
	free(cpu);

	return 0;

}



