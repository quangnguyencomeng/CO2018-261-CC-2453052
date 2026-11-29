# Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
#
# demacOprx release
# Source Code License Grant: The authors hereby grant to Licensee
# personal permission to use and modify the Licensed Source Code
# for the sole purpose of studying while attending the course CO2018.
#
INC = -Iinclude
LIB = -lpthread

SRC = src
OBJ = obj
INCLUDE = include

CC = gcc
CXX = g++
DEBUG = -g
CFLAGS = -Wall -c $(DEBUG)
LFLAGS = -Wall $(DEBUG)

vpath %.c $(SRC)
vpath %.cpp $(SRC)
vpath %.h $(INCLUDE)

CFLAGS =   -std=gnu11 -c $(DEBUG)
CXXFLAGS = -std=gnu++14 -c $(DEBUG)

# Verilator configuration
VERILATOR_ROOT ?= /usr/share/verilator
ifeq ($(shell uname -s),Darwin)
    ifeq ($(shell uname -m),arm64)
        CFLAGS = -Wall -c $(DEBUG)
        CXXFLAGS = -Wall -std=c++14 -c $(DEBUG)
	ifneq ($(wildcard /usr/local/share/verilator/include/verilated.h),)
            VERILATOR_ROOT := /usr/local/share/verilator
	else
            VERILATOR_ROOT := /opt/homebrew/share/verilator
        endif
    else
        VERILATOR_ROOT ?= /usr/local/share/verilator
    endif
endif
export VERILATOR_ROOT

MAKE = $(CC) $(INC)
CXX_MAKE = $(CXX) -iquote include -I$(VERILATOR_ROOT)/include -I$(VERILATOR_ROOT)/include/vltstd

# Object files needed by modules
MEM_OBJ = $(addprefix $(OBJ)/, paging.o mem.o cpu.o loader.o)
SYSCALL_OBJ = $(addprefix $(OBJ)/, syscall.o sys_mem.o sys_listsyscall.o sys_killall.o sys_xxxhandler.o)
OS_OBJ = $(addprefix $(OBJ)/, cpu.o mem.o loader.o queue.o os.o sched.o timer.o mm-vm.o mm64.o mm.o mm-memphy.o libstd.o libmem.o)
OS_OBJ += $(SYSCALL_OBJ)

# VDMA objects (from Verilator)
VDMA_CLASSES_FAST = Vdma_top Vdma_top___024root__DepSet_had36784a__0 Vdma_top___024root__DepSet_hbdce0907__0
VDMA_CLASSES_SLOW = Vdma_top___024root__Slow Vdma_top___024root__DepSet_had36784a__0__Slow Vdma_top___024root__DepSet_hbdce0907__0__Slow Vdma_top___024unit__Slow Vdma_top___024unit__DepSet_hf68f5ab9__0__Slow
VDMA_SUPPORT_FAST = Vdma_top__Dpi Vdma_top__Trace__0
VDMA_SUPPORT_SLOW = Vdma_top__Syms Vdma_top__Trace__0__Slow Vdma_top__TraceDecls__0__Slow
VDMA_GLOBAL_FAST = verilated verilated_dpi verilated_vcd_c verilated_threads

VDMA_OBJ_FAST = $(addprefix $(OBJ)/, $(addsuffix .o, $(VDMA_CLASSES_FAST) $(VDMA_SUPPORT_FAST) $(VDMA_GLOBAL_FAST)))
VDMA_OBJ_SLOW = $(addprefix $(OBJ)/, $(addsuffix .o, $(VDMA_CLASSES_SLOW) $(VDMA_SUPPORT_SLOW)))

# User C++ classes
VDMA_USER_CLASSES = dpi_rtl sysbus dma_c_testbench
VDMA_USER_OBJ = $(addprefix $(OBJ)/, $(addsuffix .o, $(VDMA_USER_CLASSES)))

# For OS target: dma_c_testbench compiled with DMA_MAIN=0 (default)
VDMA_USER_OBJ_OS = $(OBJ)/dpi_rtl.o $(OBJ)/sysbus.o $(OBJ)/dma_c_testbench.o
# For DMA target: dma_c_testbench compiled with DMA_MAIN=1
VDMA_USER_OBJ_DMA = $(OBJ)/dpi_rtl.o $(OBJ)/sysbus.o $(OBJ)/dma_c_testbench_dma.o

VDMA_OBJ_OS = $(VDMA_OBJ_FAST) $(VDMA_OBJ_SLOW) $(VDMA_USER_OBJ_OS)
VDMA_OBJ_DMA = $(VDMA_OBJ_FAST) $(VDMA_OBJ_SLOW) $(VDMA_USER_OBJ_DMA)

OS_OBJ += $(VDMA_OBJ_OS)

SCHED_OBJ = $(addprefix $(OBJ)/, cpu.o loader.o)
HEADER = $(wildcard $(INCLUDE)/*.h)
  
all: os
#mem sched os

# Just compile memory management modules
mem: $(MEM_OBJ)
	$(MAKE) $(LFLAGS) $(MEM_OBJ) -o mem $(LIB)

# Just compile scheduler
sched: $(SCHED_OBJ)
	$(MAKE) $(LFLAGS) $(MEM_OBJ) -o sched $(LIB)

test-sched: $(OBJ) $(OBJ)/sched_test
	$(OBJ)/sched_test

$(OBJ)/sched_test: tests/sched_test.c src/queue.c src/sched.c ${HEADER} $(OBJ)
	$(CC) $(INC) -std=gnu11 -g -pthread tests/sched_test.c src/queue.c src/sched.c -o $@

test-mm64: $(OBJ) $(OBJ)/mm64_test $(OBJ)/mm64_memphy_test
	$(OBJ)/mm64_test
	$(OBJ)/mm64_memphy_test

$(OBJ)/mm64_test: tests/mm64_test.c src/mm64.c ${HEADER} $(OBJ)
	$(CC) $(INC) -std=gnu11 -O1 -g -pthread tests/mm64_test.c src/mm64.c -Wl,--wrap=calloc -o $@

$(OBJ)/mm64_memphy_test: tests/mm64_memphy_test.c src/mm64.c src/mm-memphy.c ${HEADER} $(OBJ)
	$(CC) $(INC) -std=gnu11 -O1 -g -pthread tests/mm64_memphy_test.c src/mm64.c src/mm-memphy.c -Wl,--wrap=calloc -Wl,--wrap=malloc -o $@

.PHONY: test-member4-frames
test-member4-frames: $(OBJ) $(OBJ)/member4_frames_test
	$(OBJ)/member4_frames_test

$(OBJ)/member4_frames_test: tests/member4_frames_test.c src/libmem.c src/mm64.c src/mm-memphy.c src/mm-vm.c ${HEADER} | $(OBJ)
	$(CC) $(INC) -std=gnu11 -Wall -Wextra -g -pthread -ffunction-sections -fdata-sections tests/member4_frames_test.c src/libmem.c src/mm64.c src/mm-memphy.c src/mm-vm.c -Wl,--gc-sections -Wl,--wrap=pte_set_fpn -Wl,--wrap=MEMPHY_free_frame_zeroed -o $@

test-member3: $(OBJ) syscalltbl.lst $(OBJ)/member3_test
	$(OBJ)/member3_test

$(OBJ)/member3_test: tests/member3_test.c src/queue.c src/sched.c src/mm64.c src/mm-memphy.c src/mm-vm.c src/sys_mem.c src/sys_killall.c src/sys_xxxhandler.c src/sys_listsyscall.c src/syscall.c src/libstd.c ${HEADER} $(OBJ)
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -pthread tests/member3_test.c src/queue.c src/sched.c src/mm64.c src/mm-memphy.c src/mm-vm.c src/sys_mem.c src/sys_killall.c src/sys_xxxhandler.c src/sys_listsyscall.c src/syscall.c src/libstd.c -o $@

test-member4: $(OBJ) syscalltbl.lst $(OBJ)/member4_test
	$(OBJ)/member4_test

$(OBJ)/member4_test: tests/member4_test.c src/queue.c src/sched.c src/mm64.c src/mm-memphy.c src/mm-vm.c src/libmem.c src/sys_mem.c src/sys_killall.c src/sys_xxxhandler.c src/sys_listsyscall.c src/syscall.c src/libstd.c ${HEADER} $(OBJ)
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -pthread tests/member4_test.c src/queue.c src/sched.c src/mm64.c src/mm-memphy.c src/mm-vm.c src/libmem.c src/sys_mem.c src/sys_killall.c src/sys_xxxhandler.c src/sys_listsyscall.c src/syscall.c src/libstd.c -o $@

test-member5: $(OBJ) syscalltbl.lst $(OBJ)/member5_test
	$(OBJ)/member5_test

$(OBJ)/dma_c_testbench_t5.o: src/dma_c_testbench.cpp ${HEADER} $(OBJ)
	$(CXX) -iquote include $(CXXFLAGS) -Wall -Wextra -DDMA_MAIN=0 $< -o $@

$(OBJ)/member5_test: tests/member5_test.c src/queue.c src/sched.c src/mm64.c src/mm-memphy.c src/mm-vm.c src/libmem.c src/sys_mem.c src/sys_killall.c src/sys_xxxhandler.c src/sys_listsyscall.c src/syscall.c src/libstd.c src/sysbus.c $(OBJ)/dma_c_testbench_t5.o ${HEADER} $(OBJ)
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c tests/member5_test.c -o $(OBJ)/t5_main.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/queue.c -o $(OBJ)/t5_queue.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/sched.c -o $(OBJ)/t5_sched.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/mm64.c -o $(OBJ)/t5_mm64.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/mm-memphy.c -o $(OBJ)/t5_memphy.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/mm-vm.c -o $(OBJ)/t5_mmvm.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/libmem.c -o $(OBJ)/t5_libmem.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/sys_mem.c -o $(OBJ)/t5_sysmem.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/sys_killall.c -o $(OBJ)/t5_killall.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/sys_xxxhandler.c -o $(OBJ)/t5_xxx.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/sys_listsyscall.c -o $(OBJ)/t5_listsc.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/syscall.c -o $(OBJ)/t5_syscall.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/libstd.c -o $(OBJ)/t5_libstd.o
	$(CC) $(INC) -I$(SRC) -std=gnu11 -Wall -Wextra -g -c src/sysbus.c -o $(OBJ)/t5_sysbus.o
	$(CXX) -Wall -Wextra -g -pthread $(OBJ)/t5_main.o $(OBJ)/t5_queue.o $(OBJ)/t5_sched.o $(OBJ)/t5_mm64.o $(OBJ)/t5_memphy.o $(OBJ)/t5_mmvm.o $(OBJ)/t5_libmem.o $(OBJ)/t5_sysmem.o $(OBJ)/t5_killall.o $(OBJ)/t5_xxx.o $(OBJ)/t5_listsc.o $(OBJ)/t5_syscall.o $(OBJ)/t5_libstd.o $(OBJ)/t5_sysbus.o $(OBJ)/dma_c_testbench_t5.o -o $@

# Compile DMA testbench with C 
# define DMA_MAIN=1 in src/dma_c_testbench.cpp to enable main()
dma: $(OBJ) $(VDMA_OBJ_FAST) $(VDMA_OBJ_SLOW) $(OBJ)/dpi_rtl.o $(OBJ)/sysbus.o $(OBJ)/dma_c_testbench_dma.o
	$(CXX) $(LFLAGS) $(VDMA_OBJ_FAST) $(VDMA_OBJ_SLOW) $(OBJ)/dpi_rtl.o $(OBJ)/sysbus.o $(OBJ)/dma_c_testbench_dma.o -o dma_testbench $(LIB)

# Compile dma_c_testbench with DMA_MAIN=1 for standalone testbench
$(OBJ)/dma_c_testbench_dma.o: src/dma_c_testbench.cpp ${HEADER} $(OBJ)
	$(CXX_MAKE) $(CXXFLAGS) -DDEBUG_ENABLED=1 -DDMA_MAIN=1 $< -o $@

# Compile syscall
syscalltbl.lst: $(SRC)/syscall.tbl
	@echo $(OS_OBJ)
	chmod +x $(SRC)/syscalltbl.sh
	$(SRC)/syscalltbl.sh $< $(SRC)/$@
#	mv $(OBJ)/syscalltbl.lst $(INCLUDE)/

# Compile the whole OS simulation
os: $(OBJ) syscalltbl.lst $(OS_OBJ)
	$(CXX) $(LFLAGS) $(OS_OBJ) -o os $(LIB) -lpthread

$(OBJ)/%.o: %.c ${HEADER} $(OBJ)
	$(MAKE) $(CFLAGS) $< -o $@

$(OBJ)/%.o: %.cpp ${HEADER} $(OBJ)
	$(CXX_MAKE) $(CXXFLAGS) -DDEBUG_ENABLED=1 $< -o $@

# Compile dma_c_testbench for OS target with DMA_MAIN=0 (library mode)
$(OBJ)/dma_c_testbench.o: src/dma_c_testbench.cpp ${HEADER} $(OBJ)
	$(CXX_MAKE) $(CXXFLAGS) -DDEBUG_ENABLED=1 -DDMA_MAIN=0 $< -o $@

# Verilated
$(OBJ)/verilated.o: $(VERILATOR_ROOT)/include/verilated.cpp
	$(CXX_MAKE) $(CXXFLAGS) -DDEBUG_ENABLED=1 -I$(VERILATOR_ROOT)/include $< -o $@

# Verilated global objects (from verilated.mk)
$(OBJ)/verilated_%.o: $(VERILATOR_ROOT)/include/verilated_%.cpp
	$(CXX_MAKE) $(CXXFLAGS) -DDEBUG_ENABLED=1 -I$(VERILATOR_ROOT)/include $< -o $@

# Prepare objectives container
$(OBJ):
	mkdir -p $(OBJ)

clean:
	rm -f $(SRC)/*.lst
	rm -f $(OBJ)/*.o os sched mem pdg dma_testbench *.vcd
	rm -rf $(OBJ)
