// Syntax-only Win32 declarations for a Linux C++ parser. Not an SDK or runtime.
#pragma once
#include <cstddef>
#include <cstdint>
#define WINAPI
using BOOL=int;
using DWORD=std::uint32_t;
using HANDLE=void*;
using LONGLONG=std::int64_t;
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(std::intptr_t)-1)
constexpr DWORD GENERIC_READ=0x80000000u,GENERIC_WRITE=0x40000000u;
constexpr DWORD FILE_SHARE_READ=1,FILE_SHARE_WRITE=2,FILE_SHARE_DELETE=4;
constexpr DWORD CREATE_NEW=1,OPEN_EXISTING=3,FILE_ATTRIBUTE_NORMAL=128;
constexpr DWORD FILE_BEGIN=0,FILE_CURRENT=1,DUPLICATE_SAME_ACCESS=2;
constexpr DWORD FILE_MAP_WRITE=2,FILE_MAP_READ=4,PAGE_READONLY=2,PAGE_READWRITE=4;
constexpr DWORD ERROR_WRITE_FAULT=29,ERROR_SHARING_VIOLATION=32,ERROR_USER_MAPPED_FILE=1224;
constexpr DWORD MAX_PATH=260;
struct LARGE_INTEGER { LONGLONG QuadPart; };
struct OVERLAPPED { std::uintptr_t Internal,InternalHigh; DWORD Offset,OffsetHigh; HANDLE hEvent; };
struct FILE_END_OF_FILE_INFO { LARGE_INTEGER EndOfFile; };
enum FILE_INFO_BY_HANDLE_CLASS {FileEndOfFileInfo};
DWORD GetLastError();
void SetLastError(DWORD);
DWORD GetCurrentProcessId();
std::uint64_t GetTickCount64();
HANDLE GetCurrentProcess();
BOOL CloseHandle(HANDLE);
BOOL UnmapViewOfFile(const void *);
BOOL FlushFileBuffers(HANDLE);
BOOL GetFileSizeEx(HANDLE,LARGE_INTEGER*);
BOOL ReadFile(HANDLE,void*,DWORD,DWORD*,OVERLAPPED*);
BOOL WriteFile(HANDLE,const void*,DWORD,DWORD*,OVERLAPPED*);
BOOL SetFilePointerEx(HANDLE,LARGE_INTEGER,LARGE_INTEGER*,DWORD);
BOOL SetEndOfFile(HANDLE);
BOOL SetFileInformationByHandle(HANDLE,FILE_INFO_BY_HANDLE_CLASS,void*,DWORD);
BOOL DuplicateHandle(HANDLE,HANDLE,HANDLE,HANDLE*,DWORD,BOOL,DWORD);
HANDLE CreateFileA(const char*,DWORD,DWORD,void*,DWORD,DWORD,HANDLE);
HANDLE CreateFileW(const wchar_t*,DWORD,DWORD,void*,DWORD,DWORD,HANDLE);
BOOL CreateHardLinkW(const wchar_t*,const wchar_t*,void*);
HANDLE CreateFileMappingW(HANDLE,void*,DWORD,DWORD,DWORD,const wchar_t*);
void* MapViewOfFile(HANDLE,DWORD,DWORD,DWORD,std::size_t);
BOOL GetVolumePathNameW(const wchar_t*,wchar_t*,DWORD);
BOOL GetVolumeInformationW(const wchar_t*,wchar_t*,DWORD,DWORD*,DWORD*,DWORD*,wchar_t*,DWORD);
constexpr DWORD WAIT_OBJECT_0=0;
struct STARTUPINFOW {DWORD cb;};
struct PROCESS_INFORMATION {HANDLE hProcess,hThread;};
DWORD GetModuleFileNameW(HANDLE,wchar_t*,DWORD);
BOOL CreateProcessW(const wchar_t*,wchar_t*,void*,void*,BOOL,DWORD,void*,const wchar_t*,STARTUPINFOW*,PROCESS_INFORMATION*);
DWORD WaitForSingleObject(HANDLE,DWORD);
BOOL TerminateProcess(HANDLE,unsigned int);
BOOL GetExitCodeProcess(HANDLE,DWORD*);
