#ifndef GREENFIELD_WINDOWS_H
#define GREENFIELD_WINDOWS_H

#include "base.h"

#if !defined(_WIN32) || !defined(__aarch64__)
#error This backend requires Windows ARM64
#endif

#define NT __declspec(dllimport)
#define NT_SELF ((void *)(usize)-1)
#define NT_EOF ((i32)0xc0000011u)
#define NT_PENDING 0x103
#define NT_TIMEOUT 0x102

typedef struct NtString { u16 length, capacity; u16 *text; } NtString;
typedef struct NtAnsiString { u16 length, capacity; const char *text; } NtAnsiString;
typedef struct NtObject {
    u32 length;
    void *root;
    NtString *name;
    u32 attributes;
    void *security, *quality;
} NtObject;
typedef struct NtIoStatus { union { i32 status; void *pointer; }; usize information; } NtIoStatus;
typedef struct NtCompletion { void *key, *context; NtIoStatus io; } NtCompletion;

NT i32 NtAllocateVirtualMemory(void *, void **, usize, usize *, u32, u32);
NT i32 NtFreeVirtualMemory(void *, void **, usize *, u32);
NT i32 NtTerminateProcess(void *, i32);
NT i32 NtQueryPerformanceCounter(i64 *, i64 *);
NT i32 NtQuerySystemTime(i64 *);
NT i32 NtDelayExecution(u8, const i64 *);
NT i32 NtClose(void *);
NT i32 NtWaitForSingleObject(void *, u8, const i64 *);
NT i32 NtReadFile(void *, void *, void *, void *, NtIoStatus *, void *, u32, const i64 *, const u32 *);
NT i32 NtWriteFile(void *, void *, void *, void *, NtIoStatus *, const void *, u32, const i64 *, const u32 *);
NT i32 NtCreateFile(void **, u32, NtObject *, NtIoStatus *, const i64 *, u32, u32, u32, u32, void *, u32);
NT i32 NtQueryInformationFile(void *, NtIoStatus *, void *, u32, u32);
NT i32 NtSetInformationFile(void *, NtIoStatus *, void *, u32, u32);
NT i32 NtCreateIoCompletion(void **, u32, NtObject *, u32);
NT i32 NtSetIoCompletion(void *, void *, void *, i32, usize);
NT i32 NtRemoveIoCompletionEx(void *, NtCompletion *, u32, u32 *, const i64 *, u8);
NT i32 RtlGetVersion(void *);
NT const void *RtlGetCurrentPeb(void);
NT const u16 *RtlGetNtSystemRoot(void);
NT i32 LdrLoadDll(const u16 *, u32 *, const NtString *, void **);
NT i32 LdrGetProcedureAddress(void *, const NtAnsiString *, u32, void **);
NT i32 LdrUnloadDll(void *);
NT i32 RtlUnicodeToUTF8N(char *, u32, u32 *, const u16 *, u32);
NT i32 RtlUTF8ToUnicodeN(u16 *, u32, u32 *, const char *, u32);
NT i32 RtlDosPathNameToNtPathName_U_WithStatus(const u16 *, NtString *, void *, void *);
NT void RtlFreeUnicodeString(NtString *);

#endif
