// The process list as the console has it, the fields the patcher reads.
#pragma once
#include <stddef.h>
#include <sys/time.h>
#include <sys/types.h>
#define CTL_KERN       1
#define KERN_PROC      14
#define KERN_PROC_PROC 8
#undef SSTOP
#define SSTOP 4
struct kinfo_proc {
  int            ki_structsize;
  pid_t          ki_pid;
  struct timeval ki_start;
  char           ki_stat;
  char           ki_comm[20];
};
int sysctl(const int *mib, unsigned n, void *out, size_t *len, const void *in, size_t inlen);
