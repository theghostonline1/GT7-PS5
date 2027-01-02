// tests/stub/game_start.c: the SDK's kernel calls, answered by the simulated console.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
intptr_t kernel_dynlib_mapbase_addr(pid_t pid, uint32_t handle);
int      kernel_dynlib_handle(pid_t pid, const char *name, uint32_t *handle);
intptr_t kernel_dynlib_dlsym(pid_t pid, uint32_t handle, const char *sym);
int      kernel_get_vmem_protection(pid_t pid, intptr_t addr, size_t len);
int      kernel_mprotect(pid_t pid, intptr_t addr, size_t len, int prot);
int      kernel_proc_copyin(pid_t pid, const void *buf, intptr_t addr, size_t len);
int      kernel_proc_copyout(pid_t pid, intptr_t addr, void *buf, size_t len);
