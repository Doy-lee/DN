#if !defined(DN_OS_WINDOWS_H)
#define DN_OS_WINDOWS_H

#if defined(_CLANGD)
  #include "../dn.h"
#endif

#if defined(DN_COMPILER_MSVC) || defined(DN_COMPILER_CLANG_CL)
  #pragma comment(lib, "bcrypt")
  #pragma comment(lib, "winhttp")
  #pragma comment(lib, "dbghelp")
  #pragma comment(lib, "comdlg32")
  #pragma comment(lib, "pathcch")
  #pragma comment(lib, "Shell32") // ShellExecuteW
  #pragma comment(lib, "shlwapi")
  #pragma comment(lib, "user32")
  #pragma comment(lib, "pdh")      // DN_Os_SysMonitor GPU/thermal counters
  #pragma comment(lib, "iphlpapi") // DN_Os_SysMonitor network counters
  #pragma comment(lib, "gdi32")    // DN_Os_SysMonitor D3DKMT queries
  #pragma comment(lib, "powrprof") // DN_Os_SysMonitor CPU clock speed

  // TODO: Technically we only need this library for custom window titlebars to get access to DWM
  // functions. Otherwise this API surface is not used in the DN OS layer.
  #pragma comment(lib, "dwmapi")
#endif

#if defined(DN_NO_WINDOWS_H_REPLACEMENT_HEADER) || defined(_INC_WINDOWS)
  #define WIN32_LEAN_AND_MEAN
  #include <Windows.h>         // LONG
  #include <dwmapi.h>          // DwmExtendFrameIntoClientArea...
  #include <bcrypt.h>          // DN_Os_SecureRNGBytes -> BCryptOpenAlgorithmProvider ... etc
  #include <shellapi.h>        // DN_Win_MakeProcessDPIAware -> SetProcessDpiAwareProc
  #include <ShellScalingApi.h> // MONITOR_DPI_TYPE
  #include <shlwapi.h>         // PathRelativePathTO
  #include <pathcch.h>         // PathCchCanonicalizeEx
  #include <winhttp.h>         // WinHttp*
  #include <psapi.h>           // PROCESS_MEMORY_COUNTERS_EX2
  #include <commdlg.h>         // OPENFILENAMEW
  #include <DbgHelp.h>
  #include <windowsx.h>        // GET_X_PARAM
  #include <pdh.h>             // DN_Os_SysMonitor GPU and thermal counters
  #include <pdhmsg.h>          // PDH status codes
  #include <iphlpapi.h>        // DN_Os_SysMonitor network counters
  #include <d3dkmthk.h>        // DN_Os_SysMonitor GPU temperature
  #include <winioctl.h>        // DN_Os_SysMonitor drive temperatures
  #include <powrprof.h>        // DN_Os_SysMonitor CPU clock speed
#else
  DN_MSVC_WARNING_PUSH
  DN_MSVC_WARNING_DISABLE(4201) // warning C4201: nonstandard extension used: nameless struct/union

  // NOTE: basetsd.h /////////////////////////////////////////////////////////////////////////////
  typedef unsigned __int64 ULONG_PTR, *PULONG_PTR;
  typedef unsigned __int64 UINT_PTR,  *PUINT_PTR;
  typedef ULONG_PTR        SIZE_T,    *PSIZE_T;
  typedef __int64          LONG_PTR,  *PLONG_PTR;
  typedef ULONG_PTR        DWORD_PTR, *PDWORD_PTR;
  typedef unsigned __int64 ULONG64,   *PULONG64;
  typedef unsigned __int64 DWORD64,   *PDWORD64;

  // NOTE: shared/minwindef.h ////////////////////////////////////////////////////////////////////
  struct HINSTANCE__ {
    int unused;
  };
  typedef struct HINSTANCE__ *HINSTANCE;

  typedef unsigned long    DWORD;
  typedef int              BOOL;
  typedef int              INT;
  typedef unsigned long    ULONG;
  typedef unsigned int     UINT;
  typedef unsigned short   WORD;
  typedef unsigned char    BYTE;
  typedef unsigned char    UCHAR;
  typedef HINSTANCE        HMODULE; /* HMODULEs can be used in place of HINSTANCEs */
  typedef void *           HANDLE;
  typedef HANDLE           HLOCAL;

  typedef unsigned __int64      WPARAM;
  typedef LONG_PTR              LPARAM;
  typedef LONG_PTR              LRESULT;
  typedef ULONG_PTR DWORD_PTR, *PDWORD_PTR;

  #define MAX_PATH 260

  typedef struct _FILETIME {
      DWORD dwLowDateTime;
      DWORD dwHighDateTime;
  } FILETIME, *PFILETIME, *LPFILETIME;

  #define LOWORD(l) ((WORD)(((DWORD_PTR)(l)) & 0xffff))
  #define HIWORD(l) ((WORD)((((DWORD_PTR)(l)) >> 16) & 0xffff))
  #define GET_X_LPARAM(lp) ((int)(short)LOWORD(lp))
  #define GET_Y_LPARAM(lp) ((int)(short)HIWORD(lp))

  // NOTE: shared/winerror.h /////////////////////////////////////////////////////////////////////
  // NOTE: GetModuleFileNameW
  #define ERROR_INSUFFICIENT_BUFFER 122L // dderror
  #define ERROR_SUCCESS             0L
  #define NO_ERROR                  0L

  // NOTE: um/winnls.h ///////////////////////////////////////////////////////////////////////////
  // NOTE: MultiByteToWideChar
  #define CP_UTF8 65001 // UTF-8 translation

  // NOTE: um/winnt.h ////////////////////////////////////////////////////////////////////////////
  typedef void             VOID;
  typedef __int64          LONGLONG;
  typedef unsigned __int64 ULONGLONG;
  typedef void *           HANDLE;
  typedef char             CHAR;
  typedef short            SHORT;
  typedef long             LONG;
  typedef wchar_t          WCHAR; // wc, 16-bit UNICODE character
  typedef CHAR *           NPSTR, *LPSTR, *PSTR;
  typedef const CHAR *     LPCSTR, *PCSTR;
  typedef WCHAR *          NWPSTR, *LPWSTR, *PWSTR;
  typedef const WCHAR*     LPCWSTR, *PCWSTR;
  typedef long             HRESULT;
  typedef ULONGLONG        DWORDLONG;

  #define ANYSIZE_ARRAY 1

  typedef struct _LUID {
      DWORD LowPart;
      LONG  HighPart;
  } LUID, *PLUID;

  typedef UINT POWER_INFORMATION_LEVEL;
  #define ProcessorInformation 11

  // NOTE: VirtualAlloc: Allocation Type
  #define MEM_RESERVE  0x00002000
  #define MEM_COMMIT   0x00001000
  #define MEM_DECOMMIT 0x00004000
  #define MEM_RELEASE  0x00008000

  // NOTE: VirtualAlloc: Page Permissions
  #define PAGE_NOACCESS 0x01
  #define PAGE_READONLY 0x02
  #define PAGE_READWRITE 0x04
  #define PAGE_GUARD 0x100

  // NOTE: HeapAlloc
  #define HEAP_ZERO_MEMORY                0x00000008
  #define HEAP_NO_SERIALIZE               0x00000001
  #define HEAP_GROWABLE                   0x00000002
  #define HEAP_GENERATE_EXCEPTIONS        0x00000004
  #define HEAP_ZERO_MEMORY                0x00000008
  #define HEAP_REALLOC_IN_PLACE_ONLY      0x00000010
  #define HEAP_TAIL_CHECKING_ENABLED      0x00000020
  #define HEAP_FREE_CHECKING_ENABLED      0x00000040
  #define HEAP_DISABLE_COALESCE_ON_FREE   0x00000080
  #define HEAP_CREATE_ALIGN_16            0x00010000
  #define HEAP_CREATE_ENABLE_TRACING      0x00020000
  #define HEAP_CREATE_ENABLE_EXECUTE      0x00040000
  #define HEAP_MAXIMUM_TAG                0x0FFF
  #define HEAP_PSEUDO_TAG_FLAG            0x8000
  #define HEAP_TAG_SHIFT                  18
  #define HEAP_CREATE_SEGMENT_HEAP        0x00000100
  #define HEAP_CREATE_HARDENED            0x00000200

  // NOTE: FormatMessageA
  #define MAKELANGID(p, s) ((((WORD  )(s)) << 10) | (WORD  )(p))
  #define LANG_NEUTRAL    0x00
  #define SUBLANG_DEFAULT 0x01 // user default

  // NOTE: CreateFile
  #define GENERIC_READ     (0x80000000L)
  #define GENERIC_WRITE    (0x40000000L)
  #define GENERIC_EXECUTE  (0x20000000L)
  #define GENERIC_ALL      (0x10000000L)

  #define FILE_APPEND_DATA (0x0004) // file

  // NOTE: CreateFile/FindFirstFile
  #define FILE_SHARE_READ          0x00000001
  #define FILE_SHARE_WRITE         0x00000002
  #define FILE_SHARE_DELETE        0x00000004

  #define FILE_ATTRIBUTE_READONLY  0x00000001
  #define FILE_ATTRIBUTE_HIDDEN    0x00000002
  #define FILE_ATTRIBUTE_SYSTEM    0x00000004
  #define FILE_ATTRIBUTE_DIRECTORY 0x00000010
  #define FILE_ATTRIBUTE_NORMAL    0x00000080

  // NOTE: STACKFRAME64
  #define IMAGE_FILE_MACHINE_AMD64 0x8664  // AMD64 (K8)

  // NOTE: WaitForSingleObject
  #define WAIT_TIMEOUT            258L    // dderror
  #define STATUS_WAIT_0           ((DWORD   )0x00000000L)
  #define STATUS_ABANDONED_WAIT_0 ((DWORD   )0x00000080L)

  #define S_OK                    ((HRESULT)0L)
  #define S_FALSE                 ((HRESULT)1L)

  typedef union _ULARGE_INTEGER {
      struct {
          DWORD LowPart;
          DWORD HighPart;
      } DUMMYSTRUCTNAME;
      struct {
          DWORD LowPart;
          DWORD HighPart;
      } u;
      ULONGLONG QuadPart;
  } ULARGE_INTEGER;

  typedef union _LARGE_INTEGER {
      struct {
          DWORD LowPart;
          LONG HighPart;
      } DUMMYSTRUCTNAME;
      struct {
          DWORD LowPart;
          LONG HighPart;
      } u;
      LONGLONG QuadPart;
  } LARGE_INTEGER;

  typedef struct __declspec(align(16)) _M128A {
      ULONGLONG Low;
      LONGLONG High;
  } M128A, *PM128A;

  typedef struct __declspec(align(16)) _XSAVE_FORMAT {
      WORD   ControlWord;
      WORD   StatusWord;
      BYTE  TagWord;
      BYTE  Reserved1;
      WORD   ErrorOpcode;
      DWORD ErrorOffset;
      WORD   ErrorSelector;
      WORD   Reserved2;
      DWORD DataOffset;
      WORD   DataSelector;
      WORD   Reserved3;
      DWORD MxCsr;
      DWORD MxCsr_Mask;
      M128A FloatRegisters[8];
  #if defined(_WIN64)
      M128A XmmRegisters[16];
      BYTE  Reserved4[96];
  #else
      M128A XmmRegisters[8];
      BYTE  Reserved4[224];
  #endif
  } XSAVE_FORMAT, *PXSAVE_FORMAT;
  typedef XSAVE_FORMAT XMM_SAVE_AREA32, *PXMM_SAVE_AREA32;

  typedef struct __declspec(align(16)) _CONTEXT {
      DWORD64 P1Home;
      DWORD64 P2Home;
      DWORD64 P3Home;
      DWORD64 P4Home;
      DWORD64 P5Home;
      DWORD64 P6Home;
      DWORD   ContextFlags;
      DWORD   MxCsr;
      WORD    SegCs;
      WORD    SegDs;
      WORD    SegEs;
      WORD    SegFs;
      WORD    SegGs;
      WORD    SegSs;
      DWORD   EFlags;
      DWORD64 Dr0;
      DWORD64 Dr1;
      DWORD64 Dr2;
      DWORD64 Dr3;
      DWORD64 Dr6;
      DWORD64 Dr7;
      DWORD64 Rax;
      DWORD64 Rcx;
      DWORD64 Rdx;
      DWORD64 Rbx;
      DWORD64 Rsp;
      DWORD64 Rbp;
      DWORD64 Rsi;
      DWORD64 Rdi;
      DWORD64 R8;
      DWORD64 R9;
      DWORD64 R10;
      DWORD64 R11;
      DWORD64 R12;
      DWORD64 R13;
      DWORD64 R14;
      DWORD64 R15;
      DWORD64 Rip;

      union {
          XMM_SAVE_AREA32 FltSave;

          struct {
              M128A Header[2];
              M128A Legacy[8];
              M128A Xmm0;
              M128A Xmm1;
              M128A Xmm2;
              M128A Xmm3;
              M128A Xmm4;
              M128A Xmm5;
              M128A Xmm6;
              M128A Xmm7;
              M128A Xmm8;
              M128A Xmm9;
              M128A Xmm10;
              M128A Xmm11;
              M128A Xmm12;
              M128A Xmm13;
              M128A Xmm14;
              M128A Xmm15;
          } DUMMYSTRUCTNAME;
      } DUMMYUNIONNAME;

      M128A   VectorRegister[26];
      DWORD64 VectorControl;
      DWORD64 DebugControl;
      DWORD64 LastBranchToRip;
      DWORD64 LastBranchFromRip;
      DWORD64 LastExceptionToRip;
      DWORD64 LastExceptionFromRip;
  } CONTEXT;

  typedef struct _LIST_ENTRY {
     struct _LIST_ENTRY *Flink;
     struct _LIST_ENTRY *Blink;
  } LIST_ENTRY, *PLIST_ENTRY, PRLIST_ENTRY;

  typedef struct _RTL_CRITICAL_SECTION_DEBUG {
      WORD   Type;
      WORD   CreatorBackTraceIndex;
      struct _RTL_CRITICAL_SECTION *CriticalSection;
      LIST_ENTRY ProcessLocksList;
      DWORD EntryCount;
      DWORD ContentionCount;
      DWORD Flags;
      WORD   CreatorBackTraceIndexHigh;
      WORD   Identifier;
  } RTL_CRITICAL_SECTION_DEBUG, *PRTL_CRITICAL_SECTION_DEBUG, RTL_RESOURCE_DEBUG, *PRTL_RESOURCE_DEBUG;

  typedef struct _RTL_CONDITION_VARIABLE {
    VOID *Ptr;
  } RTL_CONDITION_VARIABLE, *PRTL_CONDITION_VARIABLE;

  #pragma pack(push, 8)
  typedef struct _RTL_CRITICAL_SECTION {
      PRTL_CRITICAL_SECTION_DEBUG DebugInfo;

      //
      //  The following three fields control entering and exiting the critical
      //  section for the resource
      //

      LONG LockCount;
      LONG RecursionCount;
      HANDLE OwningThread;        // from the thread's ClientId->UniqueThread
      HANDLE LockSemaphore;
      ULONG_PTR SpinCount;        // force size on 64-bit systems when packed
  } RTL_CRITICAL_SECTION, *PRTL_CRITICAL_SECTION;
  #pragma pack(pop)

  typedef struct _MODLOAD_DATA {
      DWORD   ssize;                  // size of this struct
      DWORD   ssig;                   // signature identifying the passed data
      VOID   *data;                   // pointer to passed data
      DWORD   size;                   // size of passed data
      DWORD   flags;                  // options
  } MODLOAD_DATA, *PMODLOAD_DATA;

  typedef struct _RTL_BARRIER {
              DWORD Reserved1;
              DWORD Reserved2;
              ULONG_PTR Reserved3[2];
              DWORD Reserved4;
              DWORD Reserved5;
  } RTL_BARRIER, *PRTL_BARRIER;

  #define SLMFLAG_VIRTUAL     0x1
  #define SLMFLAG_ALT_INDEX   0x2
  #define SLMFLAG_NO_SYMBOLS  0x4

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) VOID    __stdcall RtlCaptureContext(CONTEXT *ContextRecord);
  __declspec(dllimport) HANDLE  __stdcall GetCurrentProcess(void);
  __declspec(dllimport) HANDLE  __stdcall GetCurrentThread(void);
  __declspec(dllimport) DWORD   __stdcall SymSetOptions(DWORD SymOptions);
  __declspec(dllimport) BOOL    __stdcall SymInitialize(HANDLE hProcess, const CHAR* UserSearchPath, BOOL fInvadeProcess);
  __declspec(dllimport) DWORD64 __stdcall SymLoadModuleEx(HANDLE hProcess, HANDLE hFile, CHAR const *ImageName, CHAR const *ModuleName, DWORD64 BaseOfDll, DWORD DllSize, MODLOAD_DATA *Data, DWORD Flags);
  __declspec(dllimport) BOOL    __stdcall SymUnloadModule64(HANDLE hProcess, DWORD64 BaseOfDll);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/heapapi.h ////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) HANDLE __stdcall HeapCreate(DWORD flOptions, SIZE_T dwInitialSize, SIZE_T dwMaximumSize);
  __declspec(dllimport) BOOL   __stdcall HeapDestroy(HANDLE hHeap);
  __declspec(dllimport) VOID * __stdcall HeapAlloc(HANDLE hHeap, DWORD dwFlags,SIZE_T dwBytes);
  __declspec(dllimport) VOID * __stdcall HeapReAlloc(HANDLE hHeap, DWORD dwFlags, VOID *lpMem, SIZE_T dwBytes);
  __declspec(dllimport) BOOL   __stdcall HeapFree(HANDLE hHeap, DWORD dwFlags, VOID *lpMem);
  __declspec(dllimport) SIZE_T __stdcall HeapSize(HANDLE hHeap, DWORD dwFlags, VOID const *lpMem);
  __declspec(dllimport) HANDLE __stdcall GetProcessHeap(VOID);
  __declspec(dllimport) SIZE_T __stdcall HeapCompact(HANDLE hHeap, DWORD dwFlags);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: shared/windef.h ////////////////////////////////////////////////////////////////////
  typedef struct tagPOINT
  {
      LONG  x;
      LONG  y;
  } POINT, *PPOINT, *NPPOINT, *LPPOINT;

  struct HMONITOR__ {
    int unused;
  };
  typedef struct HMONITOR__ *HMONITOR;

  // NOTE: shared/guiddef.h //////////////////////////////////////////////////////////////////////
  typedef struct _GUID {
      DWORD Data1;
      WORD  Data2;
      WORD  Data3;
      BYTE  Data4[8];
  } GUID, *LPGUID;

  // NOTE: shared/ifdef.h ////////////////////////////////////////////////////////////////////////
  #define IF_MAX_STRING_SIZE          256
  #define IF_MAX_PHYS_ADDRESS_LENGTH  32

  typedef union _NET_LUID_LH {
      ULONG64 Value;
      struct {
          ULONG64 Reserved    : 24;
          ULONG64 NetLuidIndex: 24;
          ULONG64 IfType      : 16;
      } Info;
  } NET_LUID_LH, *PNET_LUID_LH;
  typedef NET_LUID_LH NET_LUID;
  typedef GUID        NET_IF_NETWORK_GUID;
  typedef ULONG       NET_IFINDEX;

  typedef ULONG IF_OPER_STATUS;
  #define IfOperStatusUp 1

  // NOTE: shared/ipifcons.h /////////////////////////////////////////////////////////////////////
  typedef ULONG IFTYPE;
  #define IF_TYPE_SOFTWARE_LOOPBACK 24

  // NOTE: shared/netioapi.h /////////////////////////////////////////////////////////////////////
  #define ANY_SIZE 1

  typedef struct _MIB_IF_ROW2 {
      NET_LUID  InterfaceLuid;
      NET_IFINDEX InterfaceIndex;
      GUID      InterfaceGuid;
      WCHAR     Alias[IF_MAX_STRING_SIZE + 1];
      WCHAR     Description[IF_MAX_STRING_SIZE + 1];
      ULONG     PhysicalAddressLength;
      UCHAR     PhysicalAddress[IF_MAX_PHYS_ADDRESS_LENGTH];
      UCHAR     PermanentPhysicalAddress[IF_MAX_PHYS_ADDRESS_LENGTH];
      ULONG     Mtu;
      IFTYPE    Type;
      ULONG     TunnelType;
      ULONG     MediaType;
      ULONG     PhysicalMediumType;
      ULONG     AccessType;
      ULONG     DirectionType;
      struct {
          UCHAR HardwareInterface : 1;
          UCHAR FilterInterface : 1;
          UCHAR ConnectorPresent : 1;
          UCHAR NotAuthenticated : 1;
          UCHAR NotMediaConnected : 1;
          UCHAR Paused : 1;
          UCHAR LowPower : 1;
          UCHAR EndPointInterface : 1;
      } InterfaceAndOperStatusFlags;
      IF_OPER_STATUS OperStatus;
      ULONG     AdminStatus;
      ULONG     MediaConnectState;
      NET_IF_NETWORK_GUID NetworkGuid;
      ULONG     ConnectionType;
      ULONG64   TransmitLinkSpeed;
      ULONG64   ReceiveLinkSpeed;
      ULONG64   InOctets;
      ULONG64   InUcastPkts;
      ULONG64   InNUcastPkts;
      ULONG64   InDiscards;
      ULONG64   InErrors;
      ULONG64   InUnknownProtos;
      ULONG64   InUcastOctets;
      ULONG64   InMulticastOctets;
      ULONG64   InBroadcastOctets;
      ULONG64   OutOctets;
      ULONG64   OutUcastPkts;
      ULONG64   OutNUcastPkts;
      ULONG64   OutDiscards;
      ULONG64   OutErrors;
      ULONG64   OutUcastOctets;
      ULONG64   OutMulticastOctets;
      ULONG64   OutBroadcastOctets;
      ULONG64   OutQLen;
  } MIB_IF_ROW2, *PMIB_IF_ROW2;

  typedef struct _MIB_IF_TABLE2 {
      ULONG       NumEntries;
      MIB_IF_ROW2 Table[ANY_SIZE];
  } MIB_IF_TABLE2, *PMIB_IF_TABLE2;

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) DWORD __stdcall GetIfTable2    (MIB_IF_TABLE2 **Table);
  __declspec(dllimport) VOID  __stdcall FreeMibTable   (VOID *Memory);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: handleapi.h ///////////////////////////////////////////////////////////////////////////
  #define INVALID_HANDLE_VALUE ((HANDLE)(LONG_PTR)-1)

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL __stdcall CloseHandle(HANDLE hObject);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: consoleapi.h ///////////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL __stdcall WriteConsoleW(HANDLE hConsoleOutput, const VOID* lpBuffer, DWORD nNumberOfCharsToWrite, DWORD *lpNumberOfCharsWritten, VOID *lpReserved);
  __declspec(dllimport) BOOL __stdcall AllocConsole(VOID);
  __declspec(dllimport) BOOL __stdcall FreeConsole(VOID);
  __declspec(dllimport) BOOL __stdcall AttachConsole(DWORD dwProcessId);
  __declspec(dllimport) BOOL __stdcall GetConsoleMode(HANDLE hConsoleHandle, DWORD *lpMode);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/minwinbase.h ///////////////////////////////////////////////////////////////////////
  // NOTE: FindFirstFile
  #define FIND_FIRST_EX_CASE_SENSITIVE 0x00000001
  #define FIND_FIRST_EX_LARGE_FETCH    0x00000002

  // NOTE: WaitFor..
  #define WAIT_FAILED      ((DWORD)0xFFFFFFFF)
  #define WAIT_OBJECT_0    ((STATUS_WAIT_0 ) + 0 )
  #define WAIT_ABANDONED   ((STATUS_ABANDONED_WAIT_0 ) + 0 )
  #define WAIT_ABANDONED_0 ((STATUS_ABANDONED_WAIT_0 ) + 0 )

  // NOTE: CreateProcessW
  #define CREATE_UNICODE_ENVIRONMENT 0x00000400
  #define CREATE_NO_WINDOW           0x08000000

  typedef enum _GET_FILEEX_INFO_LEVELS {
      GetFileExInfoStandard,
      GetFileExMaxInfoLevel
  } GET_FILEEX_INFO_LEVELS;

  typedef struct _SECURITY_ATTRIBUTES {
      DWORD nLength;
      VOID *lpSecurityDescriptor;
      BOOL  bInheritHandle;
  } SECURITY_ATTRIBUTES, *PSECURITY_ATTRIBUTES, *LPSECURITY_ATTRIBUTES;

  typedef enum _FINDEX_INFO_LEVELS {
      FindExInfoStandard,
      FindExInfoBasic,
      FindExInfoMaxInfoLevel
  } FINDEX_INFO_LEVELS;

  typedef enum _FINDEX_SEARCH_OPS {
      FindExSearchNameMatch,
      FindExSearchLimitToDirectories,
      FindExSearchLimitToDevices,
      FindExSearchMaxSearchOp
  } FINDEX_SEARCH_OPS;

  typedef struct _WIN32_FIND_DATAW {
      DWORD    dwFileAttributes;
      FILETIME ftCreationTime;
      FILETIME ftLastAccessTime;
      FILETIME ftLastWriteTime;
      DWORD    nFileSizeHigh;
      DWORD    nFileSizeLow;
      DWORD    dwReserved0;
      DWORD    dwReserved1;
      WCHAR    cFileName[ MAX_PATH ];
      WCHAR    cAlternateFileName[ 14 ];
      #ifdef _MAC
      DWORD    dwFileType;
      DWORD    dwCreatorType;
      WORD     wFinderFlags;
      #endif
  } WIN32_FIND_DATAW, *PWIN32_FIND_DATAW, *LPWIN32_FIND_DATAW;

  typedef struct _SYSTEMTIME {
      WORD wYear;
      WORD wMonth;
      WORD wDayOfWeek;
      WORD wDay;
      WORD wHour;
      WORD wMinute;
      WORD wSecond;
      WORD wMilliseconds;
  } SYSTEMTIME, *PSYSTEMTIME, *LPSYSTEMTIME;

  typedef struct _OVERLAPPED {
      ULONG_PTR Internal;
      ULONG_PTR InternalHigh;
      union {
          struct {
              DWORD Offset;
              DWORD OffsetHigh;
          } DUMMYSTRUCTNAME;
          VOID *Pointer;
      } DUMMYUNIONNAME;

      HANDLE  hEvent;
  } OVERLAPPED, *LPOVERLAPPED;

  typedef RTL_CRITICAL_SECTION CRITICAL_SECTION;

  #define WAIT_FAILED   ((DWORD)0xFFFFFFFF)
  #define WAIT_OBJECT_0 ((STATUS_WAIT_0 ) + 0 )

  #define INFINITE 0xFFFFFFFF // Wait/Synchronisation: Infinite timeout

  #define STD_INPUT_HANDLE  ((DWORD)-10)
  #define STD_OUTPUT_HANDLE ((DWORD)-11)
  #define STD_ERROR_HANDLE  ((DWORD)-12)

  #define HANDLE_FLAG_INHERIT             0x00000001
  #define HANDLE_FLAG_PROTECT_FROM_CLOSE  0x00000002

  // NOTE: MoveFile
  #define MOVEFILE_REPLACE_EXISTING 0x00000001
  #define MOVEFILE_COPY_ALLOWED     0x00000002

  // NOTE: FormatMessageA
  #define FORMAT_MESSAGE_ALLOCATE_BUFFER 0x00000100
  #define FORMAT_MESSAGE_IGNORE_INSERTS  0x00000200
  #define FORMAT_MESSAGE_FROM_HMODULE    0x00000800
  #define FORMAT_MESSAGE_FROM_SYSTEM     0x00001000

  // NOTE: CreateProcessW
  #define STARTF_USESTDHANDLES       0x00000100

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL   __stdcall MoveFileExW     (const WCHAR *lpExistingFileName, const WCHAR *lpNewFileName, DWORD dwFlags);
  __declspec(dllimport) BOOL   __stdcall CopyFileW       (const WCHAR *lpExistingFileName, const WCHAR *lpNewFileName, BOOL bFailIfExists);
  __declspec(dllimport) HANDLE __stdcall CreateSemaphoreA(SECURITY_ATTRIBUTES *lpSemaphoreAttributes, LONG lInitialCount, LONG lMaximumCount, const CHAR *lpName);
  __declspec(dllimport) DWORD  __stdcall FormatMessageW  (DWORD dwFlags, VOID const *lpSource, DWORD dwMessageId, DWORD dwLanguageId, LPWSTR lpBuffer, DWORD nSize, va_list *Arguments);
  __declspec(dllimport) HLOCAL __stdcall LocalFree       (HLOCAL hMem);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/stringapiset.h /////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) int __stdcall MultiByteToWideChar(UINT CodePage, DWORD dwFlags, const CHAR *lpMultiByteStr, int cbMultiByte, WCHAR *lpWideCharStr, int cchWideChar);
  __declspec(dllimport) int __stdcall WideCharToMultiByte(UINT CodePage, DWORD dwFlags, const WCHAR *lpWideCharStr, int cchWideChar, LPSTR lpMultiByteStr, int cbMultiByte, const CHAR *lpDefaultChar, BOOL *lpUsedDefaultChar);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/winbase.h //////////////////////////////////////////////////////////////////////////
  #define DRIVE_UNKNOWN     0
  #define DRIVE_NO_ROOT_DIR 1
  #define DRIVE_REMOVABLE   2
  #define DRIVE_FIXED       3
  #define DRIVE_REMOTE      4
  #define DRIVE_CDROM       5
  #define DRIVE_RAMDISK     6

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) int __stdcall lstrlenW(LPCWSTR lpString);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/fileapi.h //////////////////////////////////////////////////////////////////////////
  #define INVALID_FILE_SIZE ((DWORD)0xFFFFFFFF)
  #define INVALID_FILE_ATTRIBUTES ((DWORD)-1)

  // NOTE: CreateFile
  #define CREATE_NEW        1
  #define CREATE_ALWAYS     2
  #define OPEN_EXISTING     3
  #define OPEN_ALWAYS       4
  #define TRUNCATE_EXISTING 5

  typedef struct _WIN32_FILE_ATTRIBUTE_DATA {
      DWORD dwFileAttributes;
      FILETIME ftCreationTime;
      FILETIME ftLastAccessTime;
      FILETIME ftLastWriteTime;
      DWORD nFileSizeHigh;
      DWORD nFileSizeLow;
  } WIN32_FILE_ATTRIBUTE_DATA, *LPWIN32_FILE_ATTRIBUTE_DATA;

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL   __stdcall FlushFileBuffers       (HANDLE hFile);
  __declspec(dllimport) BOOL   __stdcall CreateDirectoryW       (const WCHAR *lpPathName, SECURITY_ATTRIBUTES *lpSecurityAttributes);
  __declspec(dllimport) BOOL   __stdcall RemoveDirectoryW       (const WCHAR *lpPathName);
  __declspec(dllimport) BOOL   __stdcall FindNextFileW          (HANDLE hFindFile, WIN32_FIND_DATAW *lpFindFileData);
  __declspec(dllimport) BOOL   __stdcall FindClose              (HANDLE hFindFile);
  __declspec(dllimport) BOOL   __stdcall FileTimeToLocalFileTime(const FILETIME *lpFileTime, FILETIME *lpLocalFileTime);

  __declspec(dllimport) HANDLE __stdcall FindFirstFileExW       (const WCHAR *lpFileName, FINDEX_INFO_LEVELS fInfoLevelId, VOID *lpFindFileData, FINDEX_SEARCH_OPS fSearchOp, VOID *lpSearchFilter, DWORD dwAdditionalFlags);
  __declspec(dllimport) BOOL   __stdcall GetFileAttributesExW   (const WCHAR *lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, VOID *lpFileInformation);
  __declspec(dllimport) BOOL   __stdcall GetFileSizeEx          (HANDLE hFile, LARGE_INTEGER *lpFileSize);
  __declspec(dllimport) BOOL   __stdcall DeleteFileW            (const WCHAR *lpFileName);
  __declspec(dllimport) HANDLE __stdcall CreateFileW            (const WCHAR *lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode, SECURITY_ATTRIBUTES *lpSecurityAttributes, DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes, HANDLE hTemplateFile);
  __declspec(dllimport) BOOL   __stdcall ReadFile               (HANDLE hFile, VOID *lpBuffer, DWORD nNumberOfBytesToRead, DWORD *lpNumberOfBytesRead, OVERLAPPED *lpOverlapped);
  __declspec(dllimport) BOOL   __stdcall WriteFile              (HANDLE hFile, const VOID *lpBuffer, DWORD nNumberOfBytesToWrite, DWORD *lpNumberOfBytesWritten, OVERLAPPED *lpOverlapped);
  __declspec(dllimport) BOOL   __stdcall GetDiskFreeSpaceExW    (WCHAR const *lpDirectoryName, ULARGE_INTEGER *lpFreeBytesAvailableToCaller, ULARGE_INTEGER *lpTotalNumberOfBytes, ULARGE_INTEGER *lpTotalNumberOfFreeBytes);
  __declspec(dllimport) UINT   __stdcall GetDriveTypeW          (LPCWSTR lpRootPathName);
  __declspec(dllimport) DWORD  __stdcall GetLogicalDriveStringsW (DWORD nBufferLength, LPWSTR lpBuffer);
  __declspec(dllimport) BOOL   __stdcall GetVolumeInformationW  (LPCWSTR lpRootPathName, LPWSTR lpVolumeNameBuffer, DWORD nVolumeNameSize, DWORD *lpVolumeSerialNumber, DWORD *lpMaximumComponentLength, DWORD *lpFileSystemFlags, LPWSTR lpFileSystemNameBuffer, DWORD nFileSystemNameSize);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/processenv.h ///////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) DWORD  __stdcall GetCurrentDirectoryW   (DWORD nBufferLength, WCHAR *lpBuffer);
  __declspec(dllimport) HANDLE __stdcall GetStdHandle           (DWORD nStdHandle);
  __declspec(dllimport) WCHAR* __stdcall GetEnvironmentStringsW ();
  __declspec(dllimport) BOOL   __stdcall FreeEnvironmentStringsW(WCHAR *penv);
  __declspec(dllimport) DWORD  __stdcall GetEnvironmentVariableW(WCHAR const *lpName, WCHAR *lpBuffer, DWORD nSize);
  __declspec(dllimport) BOOL   __stdcall SetEnvironmentVariableW(WCHAR const *lpName, WCHAR const *lpValue);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/psapi.h ////////////////////////////////////////////////////////////////////////////
  typedef struct _PROCESS_MEMORY_COUNTERS {
      DWORD cb;
      DWORD PageFaultCount;
      SIZE_T PeakWorkingSetSize;
      SIZE_T WorkingSetSize;
      SIZE_T QuotaPeakPagedPoolUsage;
      SIZE_T QuotaPagedPoolUsage;
      SIZE_T QuotaPeakNonPagedPoolUsage;
      SIZE_T QuotaNonPagedPoolUsage;
      SIZE_T PagefileUsage;
      SIZE_T PeakPagefileUsage;
  } PROCESS_MEMORY_COUNTERS;
  typedef PROCESS_MEMORY_COUNTERS *PPROCESS_MEMORY_COUNTERS;

  typedef struct _PROCESS_MEMORY_COUNTERS_EX2 {
      DWORD cb;
      DWORD PageFaultCount;
      SIZE_T PeakWorkingSetSize;
      SIZE_T WorkingSetSize;
      SIZE_T QuotaPeakPagedPoolUsage;
      SIZE_T QuotaPagedPoolUsage;
      SIZE_T QuotaPeakNonPagedPoolUsage;
      SIZE_T QuotaNonPagedPoolUsage;
      SIZE_T PagefileUsage;
      SIZE_T PeakPagefileUsage;
      SIZE_T PrivateUsage;
      SIZE_T PrivateWorkingSetSize;
      ULONG64 SharedCommitUsage;
  } PROCESS_MEMORY_COUNTERS_EX2;
  typedef PROCESS_MEMORY_COUNTERS_EX2 *PPROCESS_MEMORY_COUNTERS_EX2;

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL __stdcall GetProcessMemoryInfo(HANDLE Process, PPROCESS_MEMORY_COUNTERS ppsmemCounters, DWORD cb);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/sysinfoapi.h ///////////////////////////////////////////////////////////////////////
  typedef struct _SYSTEM_INFO {
      union {
          DWORD dwOemId;          // Obsolete field...do not use
          struct {
              WORD wProcessorArchitecture;
              WORD wReserved;
          } DUMMYSTRUCTNAME;
      } DUMMYUNIONNAME;
      DWORD dwPageSize;
      VOID *lpMinimumApplicationAddress;
      VOID *lpMaximumApplicationAddress;
      DWORD_PTR dwActiveProcessorMask;
      DWORD dwNumberOfProcessors;
      DWORD dwProcessorType;
      DWORD dwAllocationGranularity;
      WORD wProcessorLevel;
      WORD wProcessorRevision;
  } SYSTEM_INFO, *LPSYSTEM_INFO;

  typedef struct _MEMORYSTATUSEX {
      DWORD dwLength;
      DWORD dwMemoryLoad;
      DWORDLONG ullTotalPhys;
      DWORDLONG ullAvailPhys;
      DWORDLONG ullTotalPageFile;
      DWORDLONG ullAvailPageFile;
      DWORDLONG ullTotalVirtual;
      DWORDLONG ullAvailVirtual;
      DWORDLONG ullAvailExtendedVirtual;
  } MEMORYSTATUSEX, *LPMEMORYSTATUSEX;

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL __stdcall GlobalMemoryStatusEx   (LPMEMORYSTATUSEX lpBuffer);
  __declspec(dllimport) VOID __stdcall GetSystemInfo          (SYSTEM_INFO *lpSystemInfo);
  __declspec(dllimport) VOID __stdcall GetSystemTime          (SYSTEMTIME *lpSystemTime);
  __declspec(dllimport) VOID __stdcall GetSystemTimeAsFileTime(FILETIME *lpSystemTimeAsFileTime);
  __declspec(dllimport) VOID __stdcall GetLocalTime           (SYSTEMTIME *lpSystemTime);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/timezoneapi.h //////////////////////////////////////////////////////////////////////
  typedef struct _TIME_ZONE_INFORMATION {
      LONG       Bias;
      WCHAR      StandardName[32];
      SYSTEMTIME StandardDate;
      LONG       StandardBias;
      WCHAR      DaylightName[32];
      SYSTEMTIME DaylightDate;
      LONG       DaylightBias;
  } TIME_ZONE_INFORMATION, *PTIME_ZONE_INFORMATION, *LPTIME_ZONE_INFORMATION;

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL __stdcall FileTimeToSystemTime           (const FILETIME* lpFileTime, SYSTEMTIME *lpSystemTime);
  __declspec(dllimport) BOOL __stdcall SystemTimeToFileTime           (const SYSTEMTIME* lpSystemTime, FILETIME *lpFileTime);
  __declspec(dllimport) BOOL __stdcall TzSpecificLocalTimeToSystemTime(const TIME_ZONE_INFORMATION* lpTimeZoneInformation, const SYSTEMTIME* lpLocalTime, const LPSYSTEMTIME lpUniversalTime);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: shared/windef.h ///////////////////////////////////////////////////////////////////////
  typedef struct tagRECT {
      LONG left;
      LONG top;
      LONG right;
      LONG bottom;
  } RECT;

  struct HWND__ {
    int unused;
  };
  typedef struct HWND__ *HWND;

  struct DPI_AWARENESS_CONTEXT__ {
      int unused;
  };
  typedef struct DPI_AWARENESS_CONTEXT__ *DPI_AWARENESS_CONTEXT;

  typedef enum DPI_AWARENESS {
      DPI_AWARENESS_INVALID           = -1,
      DPI_AWARENESS_UNAWARE           = 0,
      DPI_AWARENESS_SYSTEM_AWARE      = 1,
      DPI_AWARENESS_PER_MONITOR_AWARE = 2
  } DPI_AWARENESS;

  #define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 ((DPI_AWARENESS_CONTEXT)-4)

  // NOTE: um/winuser.h //////////////////////////////////////////////////////////////////////////
  typedef struct tagWINDOWPLACEMENT {
      UINT  length;
      UINT  flags;
      UINT  showCmd;
      POINT ptMinPosition;
      POINT ptMaxPosition;
      RECT  rcNormalPosition;
  #ifdef _MAC
      RECT  rcDevice;
  #endif
  } WINDOWPLACEMENT;

  typedef struct tagWINDOWPOS {
      HWND    hwnd;
      HWND    hwndInsertAfter;
      int     x;
      int     y;
      int     cx;
      int     cy;
      UINT    flags;
  } WINDOWPOS, *LPWINDOWPOS, *PWINDOWPOS;

  typedef struct tagNCCALCSIZE_PARAMS {
      RECT       rgrc[3];
      PWINDOWPOS lppos;
  } NCCALCSIZE_PARAMS, *LPNCCALCSIZE_PARAMS;

  typedef WINDOWPLACEMENT *PWINDOWPLACEMENT, *LPWINDOWPLACEMENT;
  typedef LRESULT (__stdcall* WNDPROC)(HWND, UINT, WPARAM, LPARAM);

  #define WM_NCHITTEST        0x0084

  #define WS_OVERLAPPED       0x00000000L
  #define WS_POPUP            0x80000000L
  #define WS_CHILD            0x40000000L
  #define WS_MINIMIZE         0x20000000L
  #define WS_VISIBLE          0x10000000L
  #define WS_DISABLED         0x08000000L
  #define WS_CLIPSIBLINGS     0x04000000L
  #define WS_CLIPCHILDREN     0x02000000L
  #define WS_MAXIMIZE         0x01000000L
  #define WS_CAPTION          0x00C00000L     /* WS_BORDER | WS_DLGFRAME  */
  #define WS_BORDER           0x00800000L
  #define WS_DLGFRAME         0x00400000L
  #define WS_VSCROLL          0x00200000L
  #define WS_HSCROLL          0x00100000L
  #define WS_SYSMENU          0x00080000L
  #define WS_THICKFRAME       0x00040000L
  #define WS_GROUP            0x00020000L
  #define WS_TABSTOP          0x00010000L
  #define WS_MINIMIZEBOX      0x00020000L
  #define WS_MAXIMIZEBOX      0x00010000L
  #define WS_TILED            WS_OVERLAPPED
  #define WS_ICONIC           WS_MINIMIZE
  #define WS_SIZEBOX          WS_THICKFRAME
  #define WS_TILEDWINDOW      WS_OVERLAPPEDWINDOW

  #define WS_EX_LAYERED       0x00080000L
  #define WS_EX_TOOLWINDOW    0x00000080L
  #define WS_EX_TRANSPARENT   0x00000020L
  #define WS_EX_NOACTIVATE    0x08000000L
  #define WS_EX_APPWINDOW     0x00040000L

  #define HWND_TOPMOST        ((HWND)(-1))
  #define HWND_NOTOPMOST      ((HWND)(-2))


  #define WS_OVERLAPPEDWINDOW (WS_OVERLAPPED     | \
                               WS_CAPTION        | \
                               WS_SYSMENU        | \
                               WS_THICKFRAME     | \
                               WS_MINIMIZEBOX    | \
                               WS_MAXIMIZEBOX)


  #define SW_HIDE           0
  #define SW_NORMAL         1
  #define SW_SHOWNORMAL     1
  #define SW_MAXIMIZE       3
  #define SW_SHOWNOACTIVATE 4
  #define SW_SHOW           5
  #define SW_MINIMIZE       6
  #define SW_RESTORE        9
  #define SW_FORCEMINIMIZE  11

  #define SWP_NOSIZE          0x0001
  #define SWP_NOMOVE          0x0002
  #define SWP_NOZORDER        0x0004
  #define SWP_NOREDRAW        0x0008
  #define SWP_NOACTIVATE      0x0010
  #define SWP_FRAMECHANGED    0x0020  /* The frame changed: send WM_NCCALCSIZE */
  #define SWP_SHOWWINDOW      0x0040
  #define SWP_HIDEWINDOW      0x0080
  #define SWP_NOCOPYBITS      0x0100
  #define SWP_NOOWNERZORDER   0x0200  /* Don't do owner Z ordering */
  #define SWP_NOSENDCHANGING  0x0400  /* Don't send WM_WINDOWPOSCHANGING */
  #define SWP_DRAWFRAME       SWP_FRAMECHANGED
  #define SWP_NOREPOSITION    SWP_NOOWNERZORDER

  #define SM_CXEDGE         45
  #define SM_CYEDGE         46
  #define SM_CXFRAME        32
  #define SM_CYFRAME        33
  #define SM_CXPADDEDBORDER 92

  #define GWLP_WNDPROC      (-4)

  #define GWL_STYLE         (-16)
  #define GWL_EXSTYLE       (-20)

  #define WS_OVERLAPPED     0x00000000L

  #define WM_NCCALCSIZE     0x0083

  // WM_NCHITTEST and MOUSEHOOKSTRUCT Mouse Position Codes
  #define HTERROR             (-2)
  #define HTTRANSPARENT       (-1)
  #define HTNOWHERE           0
  #define HTCLIENT            1
  #define HTCAPTION           2
  #define HTSYSMENU           3
  #define HTGROWBOX           4
  #define HTSIZE              HTGROWBOX
  #define HTMENU              5
  #define HTHSCROLL           6
  #define HTVSCROLL           7
  #define HTMINBUTTON         8
  #define HTMAXBUTTON         9
  #define HTLEFT              10
  #define HTRIGHT             11
  #define HTTOP               12
  #define HTTOPLEFT           13
  #define HTTOPRIGHT          14
  #define HTBOTTOM            15
  #define HTBOTTOMLEFT        16
  #define HTBOTTOMRIGHT       17
  #define HTBORDER            18
  #define HTREDUCE            HTMINBUTTON
  #define HTZOOM              HTMAXBUTTON
  #define HTSIZEFIRST         HTLEFT
  #define HTSIZELAST          HTBOTTOMRIGHT
  #if(WINVER >= 0x0400)
  #define HTOBJECT            19
  #define HTCLOSE             20
  #define HTHELP              21
  #endif /* WINVER >= 0x0400 */

  #define WM_NULL             0x0000
  #define WM_GETICON          0x007F
  #define WM_LBUTTONDOWN      0x0201
  #define WM_LBUTTONUP        0x0202
  #define WM_LBUTTONDBLCLK    0x0203
  #define WM_RBUTTONDOWN      0x0204
  #define WM_RBUTTONUP        0x0205
  #define WM_RBUTTONDBLCLK    0x0206
  #define WM_APP              0x8000

  #define ICON_SMALL          0
  #define ICON_BIG            1
  #define IDI_APPLICATION     ((LPCWSTR)(ULONG_PTR)32512)

  #define NIM_ADD             0x00000000
  #define NIM_MODIFY          0x00000001
  #define NIM_DELETE          0x00000002

  #define NIF_MESSAGE         0x00000001
  #define NIF_ICON            0x00000002
  #define NIF_TIP             0x00000004

  #define MF_STRING           0x00000000
  #define MF_SEPARATOR        0x00000800

  #define TPM_RIGHTBUTTON     0x0002
  #define TPM_NONOTIFY        0x0080
  #define TPM_RETURNCMD       0x0100

  struct HICON__ { int unused; };
  typedef struct HICON__ *HICON;
  struct HMENU__ { int unused; };
  typedef struct HMENU__ *HMENU;

  typedef struct NOTIFYICONDATAW
  {
    DWORD cbSize;
    HWND  hWnd;
    UINT  uID;
    UINT  uFlags;
    UINT  uCallbackMessage;
    HICON hIcon;
    WCHAR szTip[128];
    DWORD dwState;
    DWORD dwStateMask;
    WCHAR szInfo[256];
    UINT  uVersion;
    WCHAR szInfoTitle[64];
    DWORD dwInfoFlags;
  } NOTIFYICONDATAW, *PNOTIFYICONDATAW;

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL     __stdcall GetWindowRect             (HWND hWnd, RECT *lpRect);
  __declspec(dllimport) BOOL     __stdcall SetWindowPos              (HWND hWnd, HWND hWndInsertAfter, int X, int Y, int cx, int cy, UINT uFlags);
  __declspec(dllimport) UINT     __stdcall GetWindowModuleFileNameA  (HWND hwnd, LPSTR pszFileName, UINT cchFileNameMax);
  __declspec(dllimport) BOOL     __stdcall ShowWindow                (HWND hWnd, int nCmdShow);
  __declspec(dllimport) BOOL     __stdcall GetWindowPlacement        (HWND hWnd, WINDOWPLACEMENT *lpwndpl);
  __declspec(dllimport) BOOL     __stdcall IsIconic                  (HWND hWnd);
  __declspec(dllimport) BOOL     __stdcall IsZoomed                  (HWND hWnd);
  __declspec(dllimport) BOOL     __stdcall IsWindowVisible           (HWND hWnd);
  __declspec(dllimport) BOOL     __stdcall BringWindowToTop          (HWND hWnd);
  __declspec(dllimport) BOOL     __stdcall SetForegroundWindow       (HWND hWnd);
  __declspec(dllimport) HWND     __stdcall SetFocus                  (HWND hWnd);
  __declspec(dllimport) HWND     __stdcall GetForegroundWindow       ();
  __declspec(dllimport) BOOL     __stdcall SetWindowTextW            (HWND hWnd, LPCWSTR lpString);
  __declspec(dllimport) UINT     __stdcall GetDoubleClickTime        ();
  __declspec(dllimport) int      __stdcall wsprintfW                 (LPWSTR lpOut, LPCWSTR lpFmt, ...);
  __declspec(dllimport) LONG_PTR __stdcall GetWindowLongPtrW         (HWND hWnd, int nIndex);
  __declspec(dllimport) LONG_PTR __stdcall SetWindowLongPtrW         (HWND hWnd, int nIndex, LONG_PTR dwNewLong);
  __declspec(dllimport) LONG     __stdcall GetWindowLongW            (HWND hWnd, int nIndex);
  __declspec(dllimport) LRESULT  __stdcall CallWindowProcW           (WNDPROC lpPrevWndFunc, HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
  __declspec(dllimport) int      __stdcall GetSystemMetrics          (int nIndex);
  __declspec(dllimport) BOOL     __stdcall GetCursorPos              (LPPOINT lpPoint);
  __declspec(dllimport) BOOL     __stdcall ScreenToClient            (HWND hWnd, LPPOINT lpPoint);
  __declspec(dllimport) LRESULT  __stdcall DefWindowProcW            (HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
  __declspec(dllimport) LRESULT  __stdcall SendMessageW              (HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
  __declspec(dllimport) BOOL     __stdcall PostMessageW              (HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
  __declspec(dllimport) HICON    __stdcall LoadIconW                 (HINSTANCE hInstance, LPCWSTR lpIconName);
  __declspec(dllimport) HMENU    __stdcall CreatePopupMenu           ();
  __declspec(dllimport) BOOL     __stdcall DestroyMenu               (HMENU hMenu);
  __declspec(dllimport) BOOL     __stdcall AppendMenuW               (HMENU hMenu, UINT uFlags, UINT_PTR uIDNewItem, LPCWSTR lpNewItem);
  __declspec(dllimport) BOOL     __stdcall TrackPopupMenu            (HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const RECT *prcRect);
  __declspec(dllimport) UINT     __stdcall RegisterWindowMessageW    (LPCWSTR lpString);
  __declspec(dllimport) BOOL     __stdcall Shell_NotifyIconW         (DWORD dwMessage, PNOTIFYICONDATAW lpData);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/powerbase.h ////////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) LONG __stdcall CallNtPowerInformation(UINT InformationLevel, VOID *InputBuffer, ULONG InputBufferLength, VOID *OutputBuffer, ULONG OutputBufferLength);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/pdh.h //////////////////////////////////////////////////////////////////////////////
  typedef LONG   PDH_STATUS;
  typedef HANDLE PDH_HQUERY;
  typedef HANDLE PDH_HCOUNTER;

  typedef struct _PDH_FMT_COUNTERVALUE {
      DWORD CStatus;
      union {
          LONG    longValue;
          double  doubleValue;
          LONGLONG largeValue;
          LPCSTR  AnsiStringValue;
          LPCWSTR WideStringValue;
      };
  } PDH_FMT_COUNTERVALUE;

  typedef struct _PDH_FMT_COUNTERVALUE_ITEM_W {
      LPWSTR              szName;
      PDH_FMT_COUNTERVALUE FmtValue;
  } PDH_FMT_COUNTERVALUE_ITEM_W, *PPDH_FMT_COUNTERVALUE_ITEM_W;

  #define PDH_FMT_DOUBLE 0x00000200

  // NOTE: um/pdhmsg.h ///////////////////////////////////////////////////////////////////////////
  #define PDH_CSTATUS_VALID_DATA 0x00000000L
  #define PDH_CSTATUS_NEW_DATA   0x00000001L
  #define PDH_MORE_DATA          0x800007D2L

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) PDH_STATUS __stdcall PdhOpenQueryW             (LPCWSTR szDataSource, DWORD_PTR dwUserData, PDH_HQUERY *phQuery);
  __declspec(dllimport) PDH_STATUS __stdcall PdhAddEnglishCounterW     (PDH_HQUERY hQuery, LPCWSTR szFullCounterPath, DWORD_PTR dwUserData, PDH_HCOUNTER *phCounter);
  __declspec(dllimport) PDH_STATUS __stdcall PdhCollectQueryData       (PDH_HQUERY hQuery);
  __declspec(dllimport) PDH_STATUS __stdcall PdhGetFormattedCounterArrayW(PDH_HCOUNTER hCounter, DWORD dwFormat, DWORD *lpdwBufferSize, DWORD *lpdwItemCount, PPDH_FMT_COUNTERVALUE_ITEM_W ItemBuffer);
  __declspec(dllimport) PDH_STATUS __stdcall PdhCloseQuery             (PDH_HQUERY hQuery);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/ioapiset.h /////////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL __stdcall DeviceIoControl(HANDLE hDevice, DWORD dwIoControlCode, VOID *lpInBuffer, DWORD nInBufferSize, VOID *lpOutBuffer, DWORD nOutBufferSize, DWORD *lpBytesReturned, OVERLAPPED *lpOverlapped);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/winioctl.h /////////////////////////////////////////////////////////////////////////
  typedef enum _STORAGE_PROPERTY_ID {
      StorageDeviceTemperatureProperty = 52,
  } STORAGE_PROPERTY_ID, *PSTORAGE_PROPERTY_ID;

  typedef enum _STORAGE_QUERY_TYPE {
      PropertyStandardQuery = 0,
  } STORAGE_QUERY_TYPE, *PSTORAGE_QUERY_TYPE;

  typedef struct _STORAGE_PROPERTY_QUERY {
      STORAGE_PROPERTY_ID PropertyId;
      STORAGE_QUERY_TYPE  QueryType;
      BYTE                AdditionalParameters[1];
  } STORAGE_PROPERTY_QUERY, *PSTORAGE_PROPERTY_QUERY;

  typedef struct _STORAGE_TEMPERATURE_INFO {
      WORD  Index;
      SHORT Temperature;
      SHORT OverThreshold;
      SHORT UnderThreshold;
      UCHAR OverThresholdChangable;
      UCHAR UnderThresholdChangable;
      UCHAR EventGenerated;
      BYTE  Reserved0;
      DWORD Reserved1;
  } STORAGE_TEMPERATURE_INFO, *PSTORAGE_TEMPERATURE_INFO;

  typedef struct _STORAGE_TEMPERATURE_DATA_DESCRIPTOR {
      DWORD Version;
      DWORD Size;
      SHORT CriticalTemperature;
      SHORT WarningTemperature;
      WORD  InfoCount;
      BYTE  Reserved0[2];
      DWORD Reserved1[2];
      STORAGE_TEMPERATURE_INFO TemperatureInfo[ANYSIZE_ARRAY];
  } STORAGE_TEMPERATURE_DATA_DESCRIPTOR, *PSTORAGE_TEMPERATURE_DATA_DESCRIPTOR;

  typedef struct _DISK_EXTENT {
      DWORD         DiskNumber;
      LARGE_INTEGER StartingOffset;
      LARGE_INTEGER ExtentLength;
  } DISK_EXTENT, *PDISK_EXTENT;

  typedef struct _VOLUME_DISK_EXTENTS {
      DWORD       NumberOfDiskExtents;
      DISK_EXTENT Extents[ANYSIZE_ARRAY];
  } VOLUME_DISK_EXTENTS, *PVOLUME_DISK_EXTENTS;

  #define IOCTL_STORAGE_QUERY_PROPERTY         0x002D1400
  #define IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS 0x00560000

  // NOTE: shared/d3dkmthk.h /////////////////////////////////////////////////////////////////////
  typedef UINT D3DKMT_HANDLE;

  #define KMTQAITYPE_ADAPTERREGISTRYINFO 8
  #define KMTQAITYPE_NODEPERFDATA        61
  #define KMTQAITYPE_ADAPTERPERFDATA     62

  typedef struct _D3DKMT_ADAPTERINFO {
      D3DKMT_HANDLE hAdapter;
      LUID          AdapterLuid;
      ULONG         NumOfSources;
      BOOL          bPrecisePresentRegionsPreferred;
  } D3DKMT_ADAPTERINFO, *PD3DKMT_ADAPTERINFO;

  typedef struct _D3DKMT_ENUMADAPTERS2 {
      ULONG              NumAdapters;
      D3DKMT_ADAPTERINFO *pAdapters;
  } D3DKMT_ENUMADAPTERS2, *PD3DKMT_ENUMADAPTERS2;

  typedef struct _D3DKMT_QUERYADAPTERINFO {
      D3DKMT_HANDLE hAdapter;
      UINT          Type;
      VOID         *pPrivateDriverData;
      UINT          PrivateDriverDataSize;
  } D3DKMT_QUERYADAPTERINFO, *PD3DKMT_QUERYADAPTERINFO;

  typedef struct _D3DKMT_ADAPTER_PERFDATA {
      UINT      PhysicalAdapterIndex;
      ULONGLONG MemoryFrequency;
      ULONGLONG MaxMemoryFrequency;
      ULONGLONG MaxMemoryFrequencyOC;
      ULONGLONG MemoryBandwidth;
      ULONGLONG PCIEBandwidth;
      ULONG     FanRPM;
      ULONG     Power;
      ULONG     Temperature;
      UCHAR     PowerStateOverride;
  } D3DKMT_ADAPTER_PERFDATA, *PD3DKMT_ADAPTER_PERFDATA;

  typedef struct _D3DKMT_ADAPTERREGISTRYINFO {
      WCHAR AdapterString[MAX_PATH];
      WCHAR BiosString[MAX_PATH];
      WCHAR DacType[MAX_PATH];
      WCHAR ChipType[MAX_PATH];
  } D3DKMT_ADAPTERREGISTRYINFO, *PD3DKMT_ADAPTERREGISTRYINFO;

  typedef struct _D3DKMT_NODE_PERFDATA {
      UINT      NodeOrdinal;
      UINT      PhysicalAdapterIndex;
      ULONGLONG Frequency;
      ULONGLONG MaxFrequency;
      ULONGLONG MaxFrequencyOC;
      ULONG     Voltage;
      ULONG     VoltageMax;
      ULONG     VoltageMaxOC;
      ULONGLONG MaxTransitionLatency;
  } D3DKMT_NODE_PERFDATA, *PD3DKMT_NODE_PERFDATA;

  typedef struct _D3DKMT_CLOSEADAPTER {
      D3DKMT_HANDLE hAdapter;
  } D3DKMT_CLOSEADAPTER, *PD3DKMT_CLOSEADAPTER;

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) LONG __stdcall D3DKMTEnumAdapters2           (D3DKMT_ENUMADAPTERS2 *unnamedParam1);
  __declspec(dllimport) LONG __stdcall D3DKMTQueryAdapterInfo        (D3DKMT_QUERYADAPTERINFO *unnamedParam1);
  __declspec(dllimport) LONG __stdcall D3DKMTCloseAdapter            (D3DKMT_CLOSEADAPTER const *unnamedParam1);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/dwmapi.h //////////////////////////////////////////////////////////////////////////
  typedef struct _MARGINS
  {
      int cxLeftWidth;      // width of left border that retains its size
      int cxRightWidth;     // width of right border that retains its size
      int cyTopHeight;      // height of top border that retains its size
      int cyBottomHeight;   // height of bottom border that retains its size
  } MARGINS, *PMARGINS;

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) HRESULT __stdcall DwmExtendFrameIntoClientArea(HWND hWnd, const MARGINS* pMarInset);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/wininet.h //////////////////////////////////////////////////////////////////////////
  typedef WORD INTERNET_PORT;
  typedef VOID *HINTERNET;

  // NOTE: um/winhttp.h //////////////////////////////////////////////////////////////////////////
  #define WINHTTP_ACCESS_TYPE_DEFAULT_PROXY   0
  #define WINHTTP_ACCESS_TYPE_NO_PROXY        1
  #define WINHTTP_ACCESS_TYPE_NAMED_PROXY     3
  #define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4

  #define INTERNET_DEFAULT_PORT           0           // use the protocol-specific default
  #define INTERNET_DEFAULT_HTTP_PORT      80          //    "     "  HTTP   "
  #define INTERNET_DEFAULT_HTTPS_PORT     443         //    "     "  HTTPS  "

  // NOTE: WinHttpOpen
  #define WINHTTP_FLAG_ASYNC              0x10000000  // this session is asynchronous (where supported)
  #define WINHTTP_FLAG_SECURE_DEFAULTS    0x30000000  // note that this flag also forces async

  // NOTE: WinHttpOpenRequest
  #define WINHTTP_FLAG_SECURE                0x00800000  // use SSL if applicable (HTTPS)
  #define WINHTTP_FLAG_ESCAPE_PERCENT        0x00000004  // if escaping enabled, escape percent as well
  #define WINHTTP_FLAG_NULL_CODEPAGE         0x00000008  // assume all symbols are ASCII, use fast convertion
  #define WINHTTP_FLAG_ESCAPE_DISABLE        0x00000040  // disable escaping
  #define WINHTTP_FLAG_ESCAPE_DISABLE_QUERY  0x00000080  // if escaping enabled escape path part, but do not escape query
  #define WINHTTP_FLAG_BYPASS_PROXY_CACHE    0x00000100  // add "pragma: no-cache" request header
  #define WINHTTP_FLAG_REFRESH               WINHTTP_FLAG_BYPASS_PROXY_CACHE
  #define WINHTTP_FLAG_AUTOMATIC_CHUNKING    0x00000200  // Send request without content-length header or chunked TE

  #define WINHTTP_NO_PROXY_NAME     NULL
  #define WINHTTP_NO_PROXY_BYPASS   NULL

  //
  // WINHTTP_QUERY_FLAG_NUMBER - if this bit is set in the dwInfoLevel parameter of
  // HttpQueryHeader(), then the value of the header will be converted to a number
  // before being returned to the caller, if applicable
  //
  #define WINHTTP_QUERY_FLAG_NUMBER                  0x20000000

  #define WINHTTP_QUERY_MIME_VERSION                 0
  #define WINHTTP_QUERY_CONTENT_TYPE                 1
  #define WINHTTP_QUERY_CONTENT_TRANSFER_ENCODING    2
  #define WINHTTP_QUERY_CONTENT_ID                   3
  #define WINHTTP_QUERY_CONTENT_DESCRIPTION          4
  #define WINHTTP_QUERY_CONTENT_LENGTH               5
  #define WINHTTP_QUERY_CONTENT_LANGUAGE             6
  #define WINHTTP_QUERY_ALLOW                        7
  #define WINHTTP_QUERY_PUBLIC                       8
  #define WINHTTP_QUERY_DATE                         9
  #define WINHTTP_QUERY_EXPIRES                      10
  #define WINHTTP_QUERY_LAST_MODIFIED                11
  #define WINHTTP_QUERY_MESSAGE_ID                   12
  #define WINHTTP_QUERY_URI                          13
  #define WINHTTP_QUERY_DERIVED_FROM                 14
  #define WINHTTP_QUERY_COST                         15
  #define WINHTTP_QUERY_LINK                         16
  #define WINHTTP_QUERY_PRAGMA                       17
  #define WINHTTP_QUERY_VERSION                      18  // special: part of status line
  #define WINHTTP_QUERY_STATUS_CODE                  19  // special: part of status line
  #define WINHTTP_QUERY_STATUS_TEXT                  20  // special: part of status line
  #define WINHTTP_QUERY_RAW_HEADERS                  21  // special: all headers as ASCIIZ
  #define WINHTTP_QUERY_RAW_HEADERS_CRLF             22  // special: all headers
  #define WINHTTP_QUERY_CONNECTION                   23
  #define WINHTTP_QUERY_ACCEPT                       24
  #define WINHTTP_QUERY_ACCEPT_CHARSET               25
  #define WINHTTP_QUERY_ACCEPT_ENCODING              26
  #define WINHTTP_QUERY_ACCEPT_LANGUAGE              27
  #define WINHTTP_QUERY_AUTHORIZATION                28
  #define WINHTTP_QUERY_CONTENT_ENCODING             29
  #define WINHTTP_QUERY_FORWARDED                    30
  #define WINHTTP_QUERY_FROM                         31
  #define WINHTTP_QUERY_IF_MODIFIED_SINCE            32
  #define WINHTTP_QUERY_LOCATION                     33
  #define WINHTTP_QUERY_ORIG_URI                     34
  #define WINHTTP_QUERY_REFERER                      35
  #define WINHTTP_QUERY_RETRY_AFTER                  36
  #define WINHTTP_QUERY_SERVER                       37
  #define WINHTTP_QUERY_TITLE                        38
  #define WINHTTP_QUERY_USER_AGENT                   39
  #define WINHTTP_QUERY_WWW_AUTHENTICATE             40
  #define WINHTTP_QUERY_PROXY_AUTHENTICATE           41
  #define WINHTTP_QUERY_ACCEPT_RANGES                42
  #define WINHTTP_QUERY_SET_COOKIE                   43
  #define WINHTTP_QUERY_COOKIE                       44
  #define WINHTTP_QUERY_REQUEST_METHOD               45  // special: GET/POST etc.
  #define WINHTTP_QUERY_REFRESH                      46
  #define WINHTTP_QUERY_CONTENT_DISPOSITION          47

  // NOTE: WinHttpQueryHeaders prettifiers for optional parameters.
  #define WINHTTP_HEADER_NAME_BY_INDEX           NULL
  #define WINHTTP_NO_OUTPUT_BUFFER               NULL
  #define WINHTTP_NO_HEADER_INDEX                NULL

  // NOTE: Http Response Status Codes
  #define HTTP_STATUS_CONTINUE            100 // OK to continue with request
  #define HTTP_STATUS_SWITCH_PROTOCOLS    101 // server has switched protocols in upgrade header

  #define HTTP_STATUS_OK                  200 // request completed
  #define HTTP_STATUS_CREATED             201 // object created, reason = new URI
  #define HTTP_STATUS_ACCEPTED            202 // async completion (TBS)
  #define HTTP_STATUS_PARTIAL             203 // partial completion
  #define HTTP_STATUS_NO_CONTENT          204 // no info to return
  #define HTTP_STATUS_RESET_CONTENT       205 // request completed, but clear form
  #define HTTP_STATUS_PARTIAL_CONTENT     206 // partial GET fulfilled
  #define HTTP_STATUS_WEBDAV_MULTI_STATUS 207 // WebDAV Multi-Status

  #define HTTP_STATUS_AMBIGUOUS           300 // server couldn't decide what to return
  #define HTTP_STATUS_MOVED               301 // object permanently moved
  #define HTTP_STATUS_REDIRECT            302 // object temporarily moved
  #define HTTP_STATUS_REDIRECT_METHOD     303 // redirection w/ new access method
  #define HTTP_STATUS_NOT_MODIFIED        304 // if-modified-since was not modified
  #define HTTP_STATUS_USE_PROXY           305 // redirection to proxy, location header specifies proxy to use
  #define HTTP_STATUS_REDIRECT_KEEP_VERB  307 // HTTP/1.1: keep same verb
  #define HTTP_STATUS_PERMANENT_REDIRECT  308 // Object permanently moved keep verb

  #define HTTP_STATUS_BAD_REQUEST         400 // invalid syntax
  #define HTTP_STATUS_DENIED              401 // access denied
  #define HTTP_STATUS_PAYMENT_REQ         402 // payment required
  #define HTTP_STATUS_FORBIDDEN           403 // request forbidden
  #define HTTP_STATUS_NOT_FOUND           404 // object not found
  #define HTTP_STATUS_BAD_METHOD          405 // method is not allowed
  #define HTTP_STATUS_NONE_ACCEPTABLE     406 // no response acceptable to client found
  #define HTTP_STATUS_PROXY_AUTH_REQ      407 // proxy authentication required
  #define HTTP_STATUS_REQUEST_TIMEOUT     408 // server timed out waiting for request
  #define HTTP_STATUS_CONFLICT            409 // user should resubmit with more info
  #define HTTP_STATUS_GONE                410 // the resource is no longer available
  #define HTTP_STATUS_LENGTH_REQUIRED     411 // the server refused to accept request w/o a length
  #define HTTP_STATUS_PRECOND_FAILED      412 // precondition given in request failed
  #define HTTP_STATUS_REQUEST_TOO_LARGE   413 // request entity was too large
  #define HTTP_STATUS_URI_TOO_LONG        414 // request URI too long
  #define HTTP_STATUS_UNSUPPORTED_MEDIA   415 // unsupported media type
  #define HTTP_STATUS_RETRY_WITH          449 // retry after doing the appropriate action.

  #define HTTP_STATUS_SERVER_ERROR        500 // internal server error
  #define HTTP_STATUS_NOT_SUPPORTED       501 // required not supported
  #define HTTP_STATUS_BAD_GATEWAY         502 // error response received from gateway
  #define HTTP_STATUS_SERVICE_UNAVAIL     503 // temporarily overloaded
  #define HTTP_STATUS_GATEWAY_TIMEOUT     504 // timed out waiting for gateway
  #define HTTP_STATUS_VERSION_NOT_SUP     505 // HTTP version not supported

  #define HTTP_STATUS_FIRST               HTTP_STATUS_CONTINUE
  #define HTTP_STATUS_LAST                HTTP_STATUS_VERSION_NOT_SUP

  #define WINHTTP_CALLBACK_STATUS_RESOLVING_NAME              0x00000001
  #define WINHTTP_CALLBACK_STATUS_NAME_RESOLVED               0x00000002
  #define WINHTTP_CALLBACK_STATUS_CONNECTING_TO_SERVER        0x00000004
  #define WINHTTP_CALLBACK_STATUS_CONNECTED_TO_SERVER         0x00000008
  #define WINHTTP_CALLBACK_STATUS_SENDING_REQUEST             0x00000010
  #define WINHTTP_CALLBACK_STATUS_REQUEST_SENT                0x00000020
  #define WINHTTP_CALLBACK_STATUS_RECEIVING_RESPONSE          0x00000040
  #define WINHTTP_CALLBACK_STATUS_RESPONSE_RECEIVED           0x00000080
  #define WINHTTP_CALLBACK_STATUS_CLOSING_CONNECTION          0x00000100
  #define WINHTTP_CALLBACK_STATUS_CONNECTION_CLOSED           0x00000200
  #define WINHTTP_CALLBACK_STATUS_HANDLE_CREATED              0x00000400
  #define WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING              0x00000800
  #define WINHTTP_CALLBACK_STATUS_DETECTING_PROXY             0x00001000
  #define WINHTTP_CALLBACK_STATUS_REDIRECT                    0x00004000
  #define WINHTTP_CALLBACK_STATUS_INTERMEDIATE_RESPONSE       0x00008000
  #define WINHTTP_CALLBACK_STATUS_SECURE_FAILURE              0x00010000
  #define WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE           0x00020000
  #define WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE              0x00040000
  #define WINHTTP_CALLBACK_STATUS_READ_COMPLETE               0x00080000
  #define WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE              0x00100000
  #define WINHTTP_CALLBACK_STATUS_REQUEST_ERROR               0x00200000
  #define WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE        0x00400000

  #define WINHTTP_CALLBACK_STATUS_GETPROXYFORURL_COMPLETE     0x01000000
  #define WINHTTP_CALLBACK_STATUS_CLOSE_COMPLETE              0x02000000
  #define WINHTTP_CALLBACK_STATUS_SHUTDOWN_COMPLETE           0x04000000
  #define WINHTTP_CALLBACK_STATUS_SETTINGS_WRITE_COMPLETE     0x10000000
  #define WINHTTP_CALLBACK_STATUS_SETTINGS_READ_COMPLETE      0x20000000

  #define WINHTTP_CALLBACK_FLAG_RESOLVE_NAME              (WINHTTP_CALLBACK_STATUS_RESOLVING_NAME       | WINHTTP_CALLBACK_STATUS_NAME_RESOLVED)
  #define WINHTTP_CALLBACK_FLAG_CONNECT_TO_SERVER         (WINHTTP_CALLBACK_STATUS_CONNECTING_TO_SERVER | WINHTTP_CALLBACK_STATUS_CONNECTED_TO_SERVER)
  #define WINHTTP_CALLBACK_FLAG_SEND_REQUEST              (WINHTTP_CALLBACK_STATUS_SENDING_REQUEST      | WINHTTP_CALLBACK_STATUS_REQUEST_SENT)
  #define WINHTTP_CALLBACK_FLAG_RECEIVE_RESPONSE          (WINHTTP_CALLBACK_STATUS_RECEIVING_RESPONSE   | WINHTTP_CALLBACK_STATUS_RESPONSE_RECEIVED)
  #define WINHTTP_CALLBACK_FLAG_CLOSE_CONNECTION          (WINHTTP_CALLBACK_STATUS_CLOSING_CONNECTION   | WINHTTP_CALLBACK_STATUS_CONNECTION_CLOSED)
  #define WINHTTP_CALLBACK_FLAG_HANDLES                   (WINHTTP_CALLBACK_STATUS_HANDLE_CREATED       | WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING)
  #define WINHTTP_CALLBACK_FLAG_DETECTING_PROXY           WINHTTP_CALLBACK_STATUS_DETECTING_PROXY
  #define WINHTTP_CALLBACK_FLAG_REDIRECT                  WINHTTP_CALLBACK_STATUS_REDIRECT
  #define WINHTTP_CALLBACK_FLAG_INTERMEDIATE_RESPONSE     WINHTTP_CALLBACK_STATUS_INTERMEDIATE_RESPONSE
  #define WINHTTP_CALLBACK_FLAG_SECURE_FAILURE            WINHTTP_CALLBACK_STATUS_SECURE_FAILURE
  #define WINHTTP_CALLBACK_FLAG_SENDREQUEST_COMPLETE      WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE
  #define WINHTTP_CALLBACK_FLAG_HEADERS_AVAILABLE         WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE
  #define WINHTTP_CALLBACK_FLAG_DATA_AVAILABLE            WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE
  #define WINHTTP_CALLBACK_FLAG_READ_COMPLETE             WINHTTP_CALLBACK_STATUS_READ_COMPLETE
  #define WINHTTP_CALLBACK_FLAG_WRITE_COMPLETE            WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE
  #define WINHTTP_CALLBACK_FLAG_REQUEST_ERROR             WINHTTP_CALLBACK_STATUS_REQUEST_ERROR

  #define WINHTTP_CALLBACK_FLAG_GETPROXYFORURL_COMPLETE   WINHTTP_CALLBACK_STATUS_GETPROXYFORURL_COMPLETE

  #define WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS           (WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE       \
                                                          | WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE         \
                                                          | WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE            \
                                                          | WINHTTP_CALLBACK_STATUS_READ_COMPLETE             \
                                                          | WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE            \
                                                          | WINHTTP_CALLBACK_STATUS_REQUEST_ERROR             \
                                                          | WINHTTP_CALLBACK_STATUS_GETPROXYFORURL_COMPLETE)

  #define WINHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS         0xffffffff
  #define WINHTTP_INVALID_STATUS_CALLBACK                 ((WINHTTP_STATUS_CALLBACK)(-1L))

  typedef struct _WINHTTP_EXTENDED_HEADER
  {
      union
      {
          CHAR const *pwszName;
          WCHAR const *pszName;
      };
      union
      {
          WCHAR const *pwszValue;
          CHAR const *pszValue;
      };
  } WINHTTP_EXTENDED_HEADER, *PWINHTTP_EXTENDED_HEADER;

  typedef struct _WINHTTP_ASYNC_RESULT
  {
      DWORD *dwResult;  // indicates which async API has encountered an error
      DWORD dwError;    // the error code if the API failed
  } WINHTTP_ASYNC_RESULT, *LPWINHTTP_ASYNC_RESULT, *PWINHTTP_ASYNC_RESULT;

  typedef
  VOID
  (*WINHTTP_STATUS_CALLBACK)(
      HINTERNET hInternet,
      DWORD *dwContext,
      DWORD dwInternetStatus,
      VOID *lpvStatusInformation,
      DWORD dwStatusInformationLength
      );

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) HINTERNET               __stdcall WinHttpOpen(WCHAR const *pszAgentW, DWORD dwAccessType, WCHAR const *pszProxyW, WCHAR const *pszProxyBypassW, DWORD dwFlags);
  __declspec(dllimport) BOOL                    __stdcall WinHttpCloseHandle(HINTERNET hInternet);
  __declspec(dllimport) HINTERNET               __stdcall WinHttpConnect(HINTERNET hSession, WCHAR const *pswzServerName, INTERNET_PORT nServerPort, DWORD dwReserved);
  __declspec(dllimport) BOOL                    __stdcall WinHttpReadData(HINTERNET hRequest, VOID *lpBuffer, DWORD dwNumberOfBytesToRead, DWORD *lpdwNumberOfBytesRead);
  __declspec(dllimport) HINTERNET               __stdcall WinHttpOpenRequest(HINTERNET hConnect, WCHAR const *pwszVerb, WCHAR const *pwszObjectName, WCHAR const *pwszVersion, WCHAR const *pwszReferrer, WCHAR const *ppwszAcceptTypes, DWORD dwFlags);
  __declspec(dllimport) BOOL                    __stdcall WinHttpSendRequest(HINTERNET hRequest, WCHAR const *lpszHeaders, DWORD dwHeadersLength, VOID *lpOptional, DWORD dwOptionalLength, DWORD dwTotalLength, DWORD_PTR dwContext);
  __declspec(dllimport) DWORD                   __stdcall WinHttpAddRequestHeadersEx(HINTERNET hRequest, DWORD dwModifiers, ULONGLONG ullFlags, ULONGLONG ullExtra, DWORD cHeaders, WINHTTP_EXTENDED_HEADER *pHeaders);
  __declspec(dllimport) BOOL                    __stdcall WinHttpSetCredentials(HINTERNET   hRequest,     // HINTERNET handle returned by WinHttpOpenRequest.
                                                                                DWORD       AuthTargets,  // Only WINHTTP_AUTH_TARGET_SERVER and WINHTTP_AUTH_TARGET_PROXY are supported in this version and they are mutually exclusive
                                                                                DWORD       AuthScheme,   // must be one of the supported Auth Schemes returned from WinHttpQueryAuthSchemes()
                                                                                WCHAR *     pwszUserName, // 1) NULL if default creds is to be used, in which case pszPassword will be ignored
                                                                                WCHAR *     pwszPassword, // 1) "" == Blank Password; 2)Parameter ignored if pszUserName is NULL; 3) Invalid to pass in NULL if pszUserName is not NULL
                                                                                VOID *      pAuthParams);
  __declspec(dllimport) BOOL                    __stdcall WinHttpQueryHeaders(HINTERNET hRequest, DWORD dwInfoLevel, WCHAR const *pwszName, VOID *lpBuffer, DWORD *lpdwBufferLength, DWORD *lpdwIndex);
  __declspec(dllimport) BOOL                    __stdcall WinHttpReceiveResponse(HINTERNET hRequest, VOID *lpReserved);
  __declspec(dllimport) WINHTTP_STATUS_CALLBACK __stdcall WinHttpSetStatusCallback(HINTERNET hInternet, WINHTTP_STATUS_CALLBACK lpfnInternetCallback, DWORD dwNotificationFlags, DWORD_PTR dwReserved);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/DbgHelp.h //////////////////////////////////////////////////////////////////////////
  #define SYMOPT_CASE_INSENSITIVE           0x00000001
  #define SYMOPT_UNDNAME                    0x00000002
  #define SYMOPT_DEFERRED_LOADS             0x00000004
  #define SYMOPT_NO_CPP                     0x00000008
  #define SYMOPT_LOAD_LINES                 0x00000010
  #define SYMOPT_OMAP_FIND_NEAREST          0x00000020
  #define SYMOPT_LOAD_ANYTHING              0x00000040
  #define SYMOPT_IGNORE_CVREC               0x00000080
  #define SYMOPT_NO_UNQUALIFIED_LOADS       0x00000100
  #define SYMOPT_FAIL_CRITICAL_ERRORS       0x00000200
  #define SYMOPT_EXACT_SYMBOLS              0x00000400
  #define SYMOPT_ALLOW_ABSOLUTE_SYMBOLS     0x00000800
  #define SYMOPT_IGNORE_NT_SYMPATH          0x00001000
  #define SYMOPT_INCLUDE_32BIT_MODULES      0x00002000
  #define SYMOPT_PUBLICS_ONLY               0x00004000
  #define SYMOPT_NO_PUBLICS                 0x00008000
  #define SYMOPT_AUTO_PUBLICS               0x00010000
  #define SYMOPT_NO_IMAGE_SEARCH            0x00020000
  #define SYMOPT_SECURE                     0x00040000
  #define SYMOPT_NO_PROMPTS                 0x00080000
  #define SYMOPT_OVERWRITE                  0x00100000
  #define SYMOPT_IGNORE_IMAGEDIR            0x00200000
  #define SYMOPT_FLAT_DIRECTORY             0x00400000
  #define SYMOPT_FAVOR_COMPRESSED           0x00800000
  #define SYMOPT_ALLOW_ZERO_ADDRESS         0x01000000
  #define SYMOPT_DISABLE_SYMSRV_AUTODETECT  0x02000000
  #define SYMOPT_READONLY_CACHE             0x04000000
  #define SYMOPT_SYMPATH_LAST               0x08000000
  #define SYMOPT_DISABLE_FAST_SYMBOLS       0x10000000
  #define SYMOPT_DISABLE_SYMSRV_TIMEOUT     0x20000000
  #define SYMOPT_DISABLE_SRVSTAR_ON_STARTUP 0x40000000
  #define SYMOPT_DEBUG                      0x80000000

  #define MAX_SYM_NAME                      2000

  typedef enum {
      AddrMode1616,
      AddrMode1632,
      AddrModeReal,
      AddrModeFlat
  } ADDRESS_MODE;

  typedef struct _tagADDRESS64 {
      DWORD64       Offset;
      WORD          Segment;
      ADDRESS_MODE  Mode;
  } ADDRESS64, *LPADDRESS64;


  typedef struct _KDHELP64 {
      DWORD64  Thread;
      DWORD    ThCallbackStack;
      DWORD    ThCallbackBStore;
      DWORD    NextCallback;
      DWORD    FramePointer;
      DWORD64  KiCallUserMode;
      DWORD64  KeUserCallbackDispatcher;
      DWORD64  SystemRangeStart;
      DWORD64  KiUserExceptionDispatcher;
      DWORD64  StackBase;
      DWORD64  StackLimit;
      DWORD    BuildVersion;
      DWORD    RetpolineStubFunctionTableSize;
      DWORD64  RetpolineStubFunctionTable;
      DWORD    RetpolineStubOffset;
      DWORD    RetpolineStubSize;
      DWORD64  Reserved0[2];
  } KDHELP64, *PKDHELP64;

  typedef struct _tagSTACKFRAME64 {
      ADDRESS64 AddrPC;         // program counter
      ADDRESS64 AddrReturn;     // return address
      ADDRESS64 AddrFrame;      // frame pointer
      ADDRESS64 AddrStack;      // stack pointer
      ADDRESS64 AddrBStore;     // backing store pointer
      VOID     *FuncTableEntry; // pointer to pdata/fpo or NULL
      DWORD64   Params[4];      // possible arguments to the function
      BOOL      Far;            // WOW far call
      BOOL      Virtual;        // is this a virtual frame?
      DWORD64   Reserved[3];
      KDHELP64  KdHelp;
  } STACKFRAME64;

  typedef struct _IMAGEHLP_LINEW64 {
      DWORD   SizeOfStruct; // set to sizeof(IMAGEHLP_LINE64)
      VOID   *Key;          // internal
      DWORD   LineNumber;   // line number in file
      WCHAR  *FileName;     // full filename
      DWORD64 Address;      // first instruction of line
  } IMAGEHLP_LINEW64;

  typedef struct _SYMBOL_INFOW {
      ULONG   SizeOfStruct;
      ULONG   TypeIndex; // Type Index of symbol
      ULONG64 Reserved[2];
      ULONG   Index;
      ULONG   Size;
      ULONG64 ModBase; // Base Address of module comtaining this symbol
      ULONG   Flags;
      ULONG64 Value;    // Value of symbol, ValuePresent should be 1
      ULONG64 Address;  // Address of symbol including base address of module
      ULONG   Register; // register holding value or pointer to value
      ULONG   Scope;    // scope of the symbol
      ULONG   Tag;      // pdb classification
      ULONG   NameLen;  // Actual length of name
      ULONG   MaxNameLen;
      WCHAR   Name[1]; // Name of symbol
  } SYMBOL_INFOW;

  typedef BOOL   (__stdcall READ_PROCESS_MEMORY_ROUTINE64)(HANDLE hProcess, DWORD64 qwBaseAddress, VOID *lpBuffer, DWORD nSize, DWORD *lpNumberOfBytesRead);
  typedef VOID * (__stdcall FUNCTION_TABLE_ACCESS_ROUTINE64)(HANDLE ahProcess, DWORD64 AddrBase);
  typedef DWORD64(__stdcall GET_MODULE_BASE_ROUTINE64)(HANDLE hProcess, DWORD64 Address);
  typedef DWORD64(__stdcall TRANSLATE_ADDRESS_ROUTINE64)(HANDLE hProcess, HANDLE hThread, ADDRESS64 *lpaddr);

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL    __stdcall StackWalk64             (DWORD MachineType, HANDLE hProcess, HANDLE hThread, STACKFRAME64 *StackFrame, VOID *ContextRecord, READ_PROCESS_MEMORY_ROUTINE64 *ReadMemoryRoutine, FUNCTION_TABLE_ACCESS_ROUTINE64 *FunctionTableAccessRoutine, GET_MODULE_BASE_ROUTINE64 *GetModuleBaseRoutine, TRANSLATE_ADDRESS_ROUTINE64 *TranslateAddress);
  __declspec(dllimport) BOOL    __stdcall SymFromAddrW            (HANDLE hProcess, DWORD64 Address, DWORD64 *Displacement, SYMBOL_INFOW *Symbol);
  __declspec(dllimport) VOID *  __stdcall SymFunctionTableAccess64(HANDLE hProcess, DWORD64 AddrBase);
  __declspec(dllimport) BOOL    __stdcall SymGetLineFromAddrW64   (HANDLE hProcess, DWORD64 dwAddr, DWORD *pdwDisplacement, IMAGEHLP_LINEW64 *Line);
  __declspec(dllimport) DWORD64 __stdcall SymGetModuleBase64      (HANDLE hProcess, DWORD64 qwAddr);
  __declspec(dllimport) BOOL    __stdcall SymRefreshModuleList    (HANDLE hProcess);
  #if defined(__cplusplus)
  };
  #endif

  // NOTE: um/errhandlingapi.h ///////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) DWORD __stdcall GetLastError(VOID);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/libloaderapi.h /////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) HMODULE __stdcall LoadLibraryA      (const CHAR *lpLibFileName);
  __declspec(dllimport) BOOL    __stdcall FreeLibrary       (HMODULE hLibModule);
  __declspec(dllimport) void *  __stdcall GetProcAddress    (HMODULE hModule, const CHAR *lpProcName);
  __declspec(dllimport) HMODULE __stdcall GetModuleHandleA  (const CHAR *lpModuleName);
  __declspec(dllimport) DWORD   __stdcall GetModuleFileNameW(HMODULE hModule, WCHAR *lpFilename, DWORD nSize);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/synchapi.h /////////////////////////////////////////////////////////////////////////
  typedef RTL_CONDITION_VARIABLE CONDITION_VARIABLE, *PCONDITION_VARIABLE;

  typedef RTL_BARRIER SYNCHRONIZATION_BARRIER;
  typedef PRTL_BARRIER PSYNCHRONIZATION_BARRIER;
  typedef PRTL_BARRIER LPSYNCHRONIZATION_BARRIER;

  #define SYNCHRONIZATION_BARRIER_FLAGS_SPIN_ONLY  0x01
  #define SYNCHRONIZATION_BARRIER_FLAGS_BLOCK_ONLY 0x02
  #define SYNCHRONIZATION_BARRIER_FLAGS_NO_DELETE  0x04

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) VOID  __stdcall InitializeConditionVariable          (CONDITION_VARIABLE *ConditionVariable);
  __declspec(dllimport) VOID  __stdcall WakeConditionVariable                (CONDITION_VARIABLE *ConditionVariable);
  __declspec(dllimport) VOID  __stdcall WakeAllConditionVariable             (CONDITION_VARIABLE *ConditionVariable);
  __declspec(dllimport) BOOL  __stdcall SleepConditionVariableCS             (CONDITION_VARIABLE *ConditionVariable, CRITICAL_SECTION *CriticalSection, DWORD dwMilliseconds);

  __declspec(dllimport) VOID  __stdcall InitializeCriticalSection            (CRITICAL_SECTION *lpCriticalSection);
  __declspec(dllimport) VOID  __stdcall EnterCriticalSection                 (CRITICAL_SECTION *lpCriticalSection);
  __declspec(dllimport) VOID  __stdcall LeaveCriticalSection                 (CRITICAL_SECTION *lpCriticalSection);
  __declspec(dllimport) BOOL  __stdcall InitializeCriticalSectionAndSpinCount(CRITICAL_SECTION *lpCriticalSection, DWORD dwSpinCount);
  __declspec(dllimport) BOOL  __stdcall InitializeCriticalSectionEx          (CRITICAL_SECTION *lpCriticalSection, DWORD dwSpinCount, DWORD Flags);
  __declspec(dllimport) DWORD __stdcall SetCriticalSectionSpinCount          (CRITICAL_SECTION *lpCriticalSection, DWORD dwSpinCount);
  __declspec(dllimport) BOOL  __stdcall TryEnterCriticalSection              (CRITICAL_SECTION *lpCriticalSection);
  __declspec(dllimport) VOID  __stdcall DeleteCriticalSection                (CRITICAL_SECTION *lpCriticalSection);

  __declspec(dllimport) DWORD __stdcall WaitForSingleObject                  (HANDLE hHandle, DWORD dwMilliseconds);
  __declspec(dllimport) BOOL  __stdcall ReleaseSemaphore                     (HANDLE hSemaphore, LONG lReleaseCount, LONG *lpPreviousCount);
  __declspec(dllimport) VOID  __stdcall Sleep                                (DWORD dwMilliseconds);

  __declspec(dllimport) BOOL  __stdcall EnterSynchronizationBarrier          (SYNCHRONIZATION_BARRIER *lpBarrier, DWORD dwFlags);
  __declspec(dllimport) BOOL  __stdcall InitializeSynchronizationBarrier     (SYNCHRONIZATION_BARRIER *lpBarrier, LONG lTotalThreads, LONG lSpinCount);
  __declspec(dllimport) BOOL  __stdcall DeleteSynchronizationBarrier         (SYNCHRONIZATION_BARRIER *lpBarrier);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/profileapi.h ///////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL __stdcall QueryPerformanceCounter  (LARGE_INTEGER* lpPerformanceCount);
  __declspec(dllimport) BOOL __stdcall QueryPerformanceFrequency(LARGE_INTEGER* lpFrequency);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/processthreadsapi.h ////////////////////////////////////////////////////////////////
  typedef struct _PROCESS_INFORMATION {
      HANDLE hProcess;
      HANDLE hThread;
      DWORD dwProcessId;
      DWORD dwThreadId;
  } PROCESS_INFORMATION, *PPROCESS_INFORMATION, *LPPROCESS_INFORMATION;

  typedef struct _STARTUPINFOW {
      DWORD   cb;
      WCHAR  *lpReserved;
      WCHAR  *lpDesktop;
      WCHAR  *lpTitle;
      DWORD   dwX;
      DWORD   dwY;
      DWORD   dwXSize;
      DWORD   dwYSize;
      DWORD   dwXCountChars;
      DWORD   dwYCountChars;
      DWORD   dwFillAttribute;
      DWORD   dwFlags;
      WORD    wShowWindow;
      WORD    cbReserved2;
      BYTE   *lpReserved2;
      HANDLE  hStdInput;
      HANDLE  hStdOutput;
      HANDLE  hStdError;
  } STARTUPINFOW, *LPSTARTUPINFOW;

  typedef DWORD (__stdcall *PTHREAD_START_ROUTINE)(
      VOID *lpThreadParameter
      );
  typedef PTHREAD_START_ROUTINE LPTHREAD_START_ROUTINE;

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL   __stdcall CreateProcessW    (WCHAR const *lpApplicationName, WCHAR *lpCommandLine, SECURITY_ATTRIBUTES *lpProcessAttributes, SECURITY_ATTRIBUTES *lpThreadAttributes, BOOL bInheritHandles, DWORD dwCreationFlags, VOID *lpEnvironment, WCHAR const *lpCurrentDirectory, STARTUPINFOW *lpStartupInfo, PROCESS_INFORMATION *lpProcessInformation);
  __declspec(dllimport) HANDLE __stdcall CreateThread      (SECURITY_ATTRIBUTES *lpThreadAttributes, SIZE_T dwStackSize, PTHREAD_START_ROUTINE lpStartAddress, VOID *lpParameter, DWORD dwCreationFlags, DWORD *lpThreadId);
  __declspec(dllimport) DWORD  __stdcall GetCurrentThreadId(VOID);
  __declspec(dllimport) BOOL   __stdcall GetSystemTimes    (LPFILETIME lpIdleTime, LPFILETIME lpKernelTime, LPFILETIME lpUserTime);
  __declspec(dllimport) BOOL   __stdcall GetExitCodeProcess(HANDLE hProcess, DWORD *lpExitCode);
  __declspec(dllimport) void   __stdcall ExitProcess       (UINT uExitCode);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/memoryapi.h ////////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) VOID * __stdcall VirtualAlloc  (VOID *lpAddress, SIZE_T dwSize, DWORD flAllocationType, DWORD flProtect);
  __declspec(dllimport) BOOL   __stdcall VirtualProtect(VOID *lpAddress, SIZE_T dwSize, DWORD flNewProtect, DWORD *lpflOldProtect);
  __declspec(dllimport) BOOL   __stdcall VirtualFree   (VOID *lpAddress, SIZE_T dwSize, DWORD dwFreeType);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: shared/bcrypt.h ///////////////////////////////////////////////////////////////////////
  typedef VOID *BCRYPT_ALG_HANDLE;
  typedef LONG  NTSTATUS;

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) NTSTATUS __stdcall BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE *phAlgorithm, const WCHAR *pszAlgId, const WCHAR *pszImplementation, ULONG dwFlags);
  __declspec(dllimport) NTSTATUS __stdcall BCryptGenRandom            (BCRYPT_ALG_HANDLE hAlgorithm, UCHAR *pbBuffer, ULONG cbBuffer, ULONG dwFlags);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/shellapi.h /////////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) HINSTANCE __stdcall ShellExecuteW(HWND hwnd, WCHAR const *lpOperation, WCHAR const *lpFile, WCHAR const *lpParameters, WCHAR const *lpDirectory, INT nShowCmd);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/debugapi.h /////////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL      __stdcall IsDebuggerPresent();
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/namedpipeapi.h /////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL __stdcall CreatePipe   (HANDLE *hReadPipe, HANDLE *hWritePipe, LPSECURITY_ATTRIBUTES lpPipeAttributes, DWORD nSize);
  __declspec(dllimport) BOOL __stdcall PeekNamedPipe(HANDLE hNamedPipe, VOID *lpBuffer, DWORD nBufferSize, DWORD *lpBytesRead, DWORD *lpTotalBytesAvail, DWORD *lpBytesLeftThisMessage);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/handleapi.h ////////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL __stdcall SetHandleInformation(HANDLE hObject, DWORD dwMask, DWORD dwFlags);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/commdlg.h //////////////////////////////////////////////////////////////////////////
  typedef UINT_PTR (__stdcall *LPOFNHOOKPROC)(HWND, UINT, WPARAM, LPARAM);
  typedef struct tagOFNW {
     DWORD         lStructSize;
     HWND          hwndOwner;
     HINSTANCE     hInstance;
     WCHAR const * lpstrFilter;
     LPWSTR        lpstrCustomFilter;
     DWORD         nMaxCustFilter;
     DWORD         nFilterIndex;
     LPWSTR        lpstrFile;
     DWORD         nMaxFile;
     LPWSTR        lpstrFileTitle;
     DWORD         nMaxFileTitle;
     WCHAR const * lpstrInitialDir;
     WCHAR const * lpstrTitle;
     DWORD         Flags;
     WORD          nFileOffset;
     WORD          nFileExtension;
     WCHAR const * lpstrDefExt;
     LPARAM        lCustData;
     LPOFNHOOKPROC lpfnHook;
     WCHAR const * lpTemplateName;
     #ifdef _MAC
     LPEDITMENU    lpEditInfo;
     LPCSTR        lpstrPrompt;
     #endif
     #if (_WIN32_WINNT >= 0x0500)
     void *        pvReserved;
     DWORD         dwReserved;
     DWORD         FlagsEx;
     #endif // (_WIN32_WINNT >= 0x0500)
  } OPENFILENAMEW, *LPOPENFILENAMEW;


  #define OFN_READONLY                 0x00000001
  #define OFN_OVERWRITEPROMPT          0x00000002
  #define OFN_HIDEREADONLY             0x00000004
  #define OFN_NOCHANGEDIR              0x00000008
  #define OFN_SHOWHELP                 0x00000010
  #define OFN_ENABLEHOOK               0x00000020
  #define OFN_ENABLETEMPLATE           0x00000040
  #define OFN_ENABLETEMPLATEHANDLE     0x00000080
  #define OFN_NOVALIDATE               0x00000100
  #define OFN_ALLOWMULTISELECT         0x00000200
  #define OFN_EXTENSIONDIFFERENT       0x00000400
  #define OFN_PATHMUSTEXIST            0x00000800
  #define OFN_FILEMUSTEXIST            0x00001000
  #define OFN_CREATEPROMPT             0x00002000
  #define OFN_SHAREAWARE               0x00004000
  #define OFN_NOREADONLYRETURN         0x00008000
  #define OFN_NOTESTFILECREATE         0x00010000
  #define OFN_NONETWORKBUTTON          0x00020000
  #define OFN_NOLONGNAMES              0x00040000     // force no long names for 4.x modules
  #if(WINVER >= 0x0400)
  #define OFN_EXPLORER                 0x00080000     // new look commdlg
  #define OFN_NODEREFERENCELINKS       0x00100000
  #define OFN_LONGNAMES                0x00200000     // force long names for 3.x modules
  // OFN_ENABLEINCLUDENOTIFY and OFN_ENABLESIZING require
  // Windows 2000 or higher to have any effect.
  #define OFN_ENABLEINCLUDENOTIFY      0x00400000     // send include message to callback
  #define OFN_ENABLESIZING             0x00800000
  #endif /* WINVER >= 0x0400 */
  #if (_WIN32_WINNT >= 0x0500)
  #define OFN_DONTADDTORECENT          0x02000000
  #define OFN_FORCESHOWHIDDEN          0x10000000    // Show All files including System and hidden files
  #endif // (_WIN32_WINNT >= 0x0500)
  
  //FlagsEx Values
  #if (_WIN32_WINNT >= 0x0500)
  #define  OFN_EX_NOPLACESBAR         0x00000001
  #endif // (_WIN32_WINNT >= 0x0500)

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL __stdcall GetSaveFileNameW(LPOPENFILENAMEW);
  __declspec(dllimport) BOOL __stdcall GetOpenFileNameW(LPOPENFILENAMEW);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/shlwapi.h //////////////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
  __declspec(dllimport) BOOL __stdcall PathRelativePathToW(WCHAR *pszPath, WCHAR const *pszFrom, DWORD dwAttrFrom, WCHAR const *pszTo, DWORD dwAttrTo);
  __declspec(dllimport) BOOL __stdcall PathIsRelativeW(WCHAR *pszPath);
  #if defined(__cplusplus)
  }
  #endif

  // NOTE: um/pathcch.h //////////////////////////////////////////////////////////////////////////
  typedef enum PATHCCH_OPTIONS
  {
      PATHCCH_NONE = 0x0,

      // This option allows applications to gain access to long paths. It has two
      // different behaviors. For process configured to enable long paths it will allow
      // the returned path to be longer than the max path limit that is normally imposed.
      // For process that are not this option will convert long paths into the extended
      // length DOS device form (with \\?\ prefix) when the path is longer than the limit.
      // This form is not length limited by the Win32 file system API on all versions of Windows.
      // This second behavior is the same behavior for OSes that don't have the long path feature.
      // This can not be specified with PATHCCH_ENSURE_IS_EXTENDED_LENGTH_PATH.
      PATHCCH_ALLOW_LONG_PATHS = 0x01,

      // Can only be used when PATHCCH_ALLOW_LONG_PATHS is specified. This
      // Forces the API to treat the caller as long path enabled, independent of the
      // process's long name enabled state. Cannot be used with PATHCCH_FORCE_DISABLE_LONG_NAME_PROCESS.
      PATHCCH_FORCE_ENABLE_LONG_NAME_PROCESS = 0x02,

      // Can only be used when PATHCCH_ALLOW_LONG_PATHS is specified. This
      // Forces the API to treat the caller as long path disabled, independent of the
      // process's long name enabled state. Cannot be used with PATHCCH_FORCE_ENABLE_LONG_NAME_PROCESS.
      PATHCCH_FORCE_DISABLE_LONG_NAME_PROCESS = 0x04,

      // Disable the normalization of path segments that includes removing trailing dots and spaces.
      // This enables access to paths that win32 path normalization will block.
      PATHCCH_DO_NOT_NORMALIZE_SEGMENTS = 0x08,

      // Convert the input path into the extended length DOS device path form (with the \\?\ prefix)
      // if not already in that form. This enables access to paths that are otherwise not addressable
      // due to Win32 normalization rules (that can strip trailing dots and spaces) and path
      // length limitations. This option implies the same behavior of PATHCCH_DO_NOT_NORMALIZE_SEGMENTS.
      // This can not be specified with PATHCCH_ALLOW_LONG_PATHS.
      PATHCCH_ENSURE_IS_EXTENDED_LENGTH_PATH = 0x10,

      // When combining or normalizing a path ensure there is a trailing backslash.
      PATHCCH_ENSURE_TRAILING_SLASH = 0x020,

      // Convert forward slashes to back slashes and collapse multiple slashes.
      // This is needed to to support sub-path or identity comparisons.
      PATHCCH_CANONICALIZE_SLASHES = 0x040,
  } PATHCCH_OPTIONS;

  #if defined(__cplusplus)
  extern "C"
  {
  #endif
      __declspec(dllimport) HRESULT __stdcall PathCchCanonicalizeEx(PWSTR pszPathOut, size_t cchPathOut, WCHAR const *pszPathIn, ULONG dwFlags);
  #if defined(__cplusplus)
  };
  #endif

  // NOTE: um/errhandlingapi.h ///////////////////////////////////////////////////////////////////
  #if defined(__cplusplus)
  extern "C"
  {
  #endif
      __declspec(dllimport) VOID __stdcall RaiseException(DWORD dwExceptionCode, DWORD dwExceptionFlags, DWORD nNumberOfArguments, const ULONG_PTR* lpArguments);
  #if defined(__cplusplus)
  };
  #endif

  // NOTE: include/excpt.h ///////////////////////////////////////////////////////////////////
  #define EXCEPTION_EXECUTE_HANDLER      1
  #define EXCEPTION_CONTINUE_SEARCH      0
  #define EXCEPTION_CONTINUE_EXECUTION (-1)

  // NOTE: um/shellscalingapi.h
  typedef enum MONITOR_DPI_TYPE {
      MDT_EFFECTIVE_DPI = 0,
      MDT_ANGULAR_DPI = 1,
      MDT_RAW_DPI = 2,
      MDT_DEFAULT = MDT_EFFECTIVE_DPI
  } MONITOR_DPI_TYPE;

  DN_MSVC_WARNING_POP
#endif // !defined(_INC_WINDOWS)

// NOTE: ntpoapi.h ///////////////////////////////////////////////////////////////////////////////
// NOTE: PROCESSOR_POWER_INFORMATION was omitted from the Windows SDK's WinNT.h even though it is
// documented by Microsoft. It is available in ntpoapi.h, but including that header would pull in
// the WDK, so define the documented structure locally instead.
#if !defined(_NTPOAPI_H) && !defined(__NTPOAPI_H)
typedef struct _PROCESSOR_POWER_INFORMATION
{
  ULONG Number;
  ULONG MaxMhz;
  ULONG CurrentMhz;
  ULONG MhzLimit;
  ULONG MaxIdleState;
  ULONG CurrentIdleState;
} PROCESSOR_POWER_INFORMATION, *PPROCESSOR_POWER_INFORMATION;
#endif

#endif // !defined(DN_OS_WINDOWS_H)
