#if defined(_CLANGD)
  #define DN_WITH_TESTS 1
  #define DN_WITH_OS 1
  #define DN_WITH_NET 1
  #define DN_WITH_NET_CURL 1
  #define DN_ARENA_TEMP_MEM_UAF_GUARD 1
  #define DN_GLOBAL_MEM_DEBUGGER 1
  #include "dn.h"
  #include <windows.h>
#endif

#if DN_STR8_AVX512F
  #include <immintrin.h>
#endif

typedef enum DN_ArenaUAFCheckReportType_ {
  DN_ArenaUAFCheckReportType_AllocViolation,
  DN_ArenaUAFCheckReportType_TempEndOutOfOrder,
} DN_ArenaUAFCheckReportType_;

typedef struct DN_Globals DN_Globals;
struct DN_Globals
{
  DN_Core *dn;

  // NOTE: Staging for `DN_GlobalMemDebuggerEnable()` calls made before `DN_Init` has run (there is
  // no `DN_Core` to store the state in yet). Once `DN_Init` runs, the authoritative state lives in
  // `dn->global_mem_debugger` (which is shared across the EXE/DLL boundary via `DN_Set`).
  bool global_mem_debugger_enabled_pending;

  // NOTE: Staging for always-on memory statistics recorded before this module has a `DN_Core`
  // (e.g. the `DN_Core` allocation itself, or a hot-reload DLL's static initialisers before its
  // first `DN_Set`). Promoted into the core by `DN_Set` and then wiped.
  DN_GlobalMemStats global_mem_stats_pending;
};

typedef struct DN_TcGlobals DN_TcGlobals;
struct DN_TcGlobals
{
  DN_TcCore *tc;
  bool       mem_debugger_reentrancy_check;
};

static                 DN_Globals   g_dn_globals;
static DN_THREAD_LOCAL DN_TcGlobals g_dn_tc_globals;

static DN_GlobalMemStats *DN_GlobalMemStatsActive_(void)
{
  DN_Core *dn               = g_dn_globals.dn;
  DN_GlobalMemStats *result = dn ? &dn->global_mem_debugger.mem_stats : &g_dn_globals.global_mem_stats_pending;
  return result;
}

// NOTE: The memory debugger takes its own locks and then may assert or log. Logging allocates
// through thread-local arenas which are tracked by the memory debugger, which would re-enter those
// same locks on this thread and dead-lock. This guard marks the current thread as being inside the
// debugger's own bookkeeping so nested tracking (and the allocation recursion it implies) is
// dropped.
static bool DN_GlobalMemDebuggerReentrancyBegin_(void)
{
  bool result                                   = !g_dn_tc_globals.mem_debugger_reentrancy_check;
  g_dn_tc_globals.mem_debugger_reentrancy_check = true;
  return result;
}

static void DN_GlobalMemDebuggerReentrancyEnd_(void)
{
  g_dn_tc_globals.mem_debugger_reentrancy_check = false;
}

static DN_Str8 DN_GlobalMemDebuggerStackTraceNow_(DN_GlobalMemDebugger *debugger, DN_U16 skip)
{
  (void)skip; // NOTE: Unused when stack traces are compiled out (DN_WITH_OS == 0).
  DN_Str8 trace = DN_Str8FromStackTraceNowOsMemAlloc(128, skip);
  if (trace.count == 0)
    return trace;

  DN_TicketMutexBegin(&debugger->alloc_table_mutex);
  DN_U32              hash = DN_Murmur3Hash(/*seed=*/ 0, trace.data, DN_Cast(int) trace.count);
  DN_HTableAddResult  add  = DN_HTableMake(&debugger->stack_trace_string_intern_table, &hash);
  DN_Assert(add.success);
  DN_GlobalMemDebuggerStr8Ref *ref = DN_Cast(DN_GlobalMemDebuggerStr8Ref *) add.slot.value;
  if (!add.existed) {
    ref->str8  = trace;
    ref->count = 0;
    debugger->alloc_table_bytes_allocated_for_stack_traces += trace.count + 1;
  }
  ref->count++;
  DN_Str8 result  = ref->str8;
  bool    existed = add.existed;
  DN_TicketMutexEnd(&debugger->alloc_table_mutex);

  // NOTE: The intern table owns the trace buffer when it is a new entry. Otherwise this temporary
  // duplicate is not referenced by anyone and can be released here.
  if (existed)
    DN_HeapDealloc(&debugger->heap, trace.data, trace.count + 1);
  return result;
}

// NOTE: Stable grouping key for memory lists that did not opt into stack-trace capture. Hashes the
// call site's contents (not its pointers) so that dynamically named call sites still group correctly.
static void DN_GlobalMemDebuggerCallsiteHeapBytesAdd_(DN_GlobalMemDebugger *debugger, DN_CallSite call_site)
{
  if (call_site.name.count)
    debugger->alloc_table_bytes_allocated_for_heap_callsite_strings += call_site.name.count + 1;
  if (call_site.file.count)
    debugger->alloc_table_bytes_allocated_for_heap_callsite_strings += call_site.file.count + 1;
  if (call_site.function.count)
    debugger->alloc_table_bytes_allocated_for_heap_callsite_strings += call_site.function.count + 1;
}

static void DN_GlobalMemDebuggerCallsiteHeapBytesDel_(DN_GlobalMemDebugger *debugger, DN_CallSite call_site)
{
  if (call_site.name.count)
    debugger->alloc_table_bytes_allocated_for_heap_callsite_strings -= call_site.name.count + 1;
  if (call_site.file.count)
    debugger->alloc_table_bytes_allocated_for_heap_callsite_strings -= call_site.file.count + 1;
  if (call_site.function.count)
    debugger->alloc_table_bytes_allocated_for_heap_callsite_strings -= call_site.function.count + 1;
}

static DN_U32 DN_GlobalMemDebuggerCallSiteHash_(DN_CallSite call_site)
{
  DN_U32 result = 0;
  if (call_site.name.count)
    result = DN_Murmur3Hash(result, call_site.name.data, DN_Cast(int) call_site.name.count);
  if (call_site.file.count)
    result = DN_Murmur3Hash(result, call_site.file.data, DN_Cast(int) call_site.file.count);
  if (call_site.function.count)
    result = DN_Murmur3Hash(result, call_site.function.data, DN_Cast(int) call_site.function.count);
  result = DN_Murmur3Hash(result, &call_site.line, sizeof(call_site.line));
  return result;
}

static void DN_GlobalMemDebuggerStackTraceStringInternDel_(DN_GlobalMemDebugger *debugger, DN_Str8 trace)
{
  if (trace.count) {
    DN_U32                 key = DN_Murmur3Hash(/*seed=*/ 0, trace.data, DN_Cast(int) trace.count);
    DN_GlobalMemDebuggerStr8Ref *ref = DN_Cast(DN_GlobalMemDebuggerStr8Ref *) DN_HTableValueFromFind(&debugger->stack_trace_string_intern_table, &key);
    DN_Assert(ref && ref->count >= 1);
    ref->count--;
    if (ref->count == 0) {
      debugger->alloc_table_bytes_allocated_for_stack_traces -= ref->str8.count + 1;
      DN_HTableDel(&debugger->stack_trace_string_intern_table, &key);
      DN_HeapDealloc(&debugger->heap, ref->str8.data, ref->str8.count + 1);
    }
  }
}

static DN_U64 DN_MemListWasted_(DN_MemList const *mem)
{
  DN_U64 result = 0;
  if (mem && mem->curr)
    result = (mem->stats.info.reserve - mem->stats.info.used) - (mem->curr->reserve - mem->curr->used);
  return result;
}

#if DN_GLOBAL_MEM_DEBUGGER
static void DN_GlobalMemListRegister_(DN_MemList *mem)
{
  DN_Core *dn = g_dn_globals.dn;
  if (!dn || !mem || !dn->global_mem_debugger.mem_list_table.kvs)
    return;
  if (!DN_GlobalMemDebuggerReentrancyBegin_())
    return;
  DN_TicketMutexBegin(&dn->global_mem_debugger.mem_list_mutex);
  DN_HTableAddResult     add   = DN_HTableMake(&dn->global_mem_debugger.mem_list_table, &mem);
  DN_GlobalMemList *entry = DN_Cast(DN_GlobalMemList *) add.slot.value;
  if (entry) {
    entry->mem_list = mem;
    if (!add.existed) {
      entry->allocs       = NULL;
      entry->allocs_count = 0;
      entry->allocs_max   = 0;
    }
  }
  DN_TicketMutexEnd(&dn->global_mem_debugger.mem_list_mutex);
  DN_GlobalMemDebuggerReentrancyEnd_();
}
#else
  #define DN_GlobalMemListRegister_(mem) ((void)(mem))
#endif

static void DN_GlobalMemListUnregister_(DN_MemList *mem)
{
  if (mem) {
    DN_GlobalMemStats *stats = DN_GlobalMemStatsActive_();
    DN_AtomicSubU64(&stats->mem_list_used_bytes,    mem->stats.info.used);
    DN_AtomicSubU64(&stats->mem_list_commit_bytes,  mem->stats.info.commit);
    DN_AtomicSubU64(&stats->mem_list_reserve_bytes, mem->stats.info.reserve);
    DN_AtomicSubU64(&stats->mem_list_wasted_bytes,  DN_MemListWasted_(mem));
  }

#if DN_GLOBAL_MEM_DEBUGGER
  DN_Core *dn = g_dn_globals.dn;
  if (!dn || !mem || !dn->global_mem_debugger.mem_list_table.kvs)
    return;
  if (!DN_GlobalMemDebuggerReentrancyBegin_())
    return;
  DN_TicketMutexBegin(&dn->global_mem_debugger.mem_list_mutex);
  DN_GlobalMemList *entry = DN_Cast(DN_GlobalMemList *) DN_HTableValueFromFind(&dn->global_mem_debugger.mem_list_table, &mem);
  if (entry && entry->allocs) {
    for (DN_ForItSize(it, DN_GlobalMemListAlloc, entry->allocs, entry->allocs_count)) {
      DN_Str8 stack_trace = it.data->stack_trace;
      if (stack_trace.count) {
        DN_TicketMutexBegin(&dn->global_mem_debugger.alloc_table_mutex);
        DN_GlobalMemDebuggerStackTraceStringInternDel_(&dn->global_mem_debugger, stack_trace);
        DN_TicketMutexEnd(&dn->global_mem_debugger.alloc_table_mutex);
      }
    }
    DN_HeapDealloc(&dn->global_mem_debugger.heap, entry->allocs, entry->allocs_max * sizeof(DN_GlobalMemListAlloc));
    entry->allocs       = NULL;
    entry->allocs_count = 0;
    entry->allocs_max   = 0;
  }
  DN_HTableDel(&dn->global_mem_debugger.mem_list_table, &mem);
  DN_TicketMutexEnd(&dn->global_mem_debugger.mem_list_mutex);
  DN_GlobalMemDebuggerReentrancyEnd_();
#endif
}

static void DN_GlobalMemListAllocTrack_(DN_MemList *mem, void *ptr, DN_U64 size, DN_U64 alloc_size, DN_CallSite call_site)
{
  if (alloc_size) {
    DN_GlobalMemStats *stats = DN_GlobalMemStatsActive_();
    DN_AtomicAddU64(&stats->mem_list_used_bytes, alloc_size);
  }

#if !DN_GLOBAL_MEM_DEBUGGER
  (void)mem;
  (void)ptr;
  (void)size;
  (void)call_site;
#endif

#if DN_GLOBAL_MEM_DEBUGGER
  DN_Core *dn = g_dn_globals.dn;

  // NOTE: Fast path. Stack-trace capture is expensive, so avoid it entirely when tracking is
  // already off. This is re-checked again after the capture below to handle concurrent shutdown.
  if (!dn || !dn->global_mem_debugger.enabled)
    return;
  if (!mem || !ptr || !dn->global_mem_debugger.mem_list_table.kvs)
    return;

  // NOTE: Excluded heaps are not tracked (e.g. the debugger's own snapshot arena while the snapshot
  // holds the alloc table mutex), nor are memory lists that opted out of per-list allocation tracking
  // (e.g. the debugger's own UI rendering its drill-down table from the frame arena).
  if (DN_BitIsSet(mem->heap.flags, DN_HeapFlags_ExcludeFromMemDebugger) ||
      DN_BitIsSet(mem->flags, DN_MemListFlags_ExcludeAllocsFromGlobalMemDebugger))
    return;
  if (!DN_GlobalMemDebuggerReentrancyBegin_())
    return;

  // NOTE: Stack-trace capture is opt-in per memory list (and only compiled in when the global
  // memory debugger is enabled) because symbolicating a stack trace per allocation is expensive.
  // Memory lists that do not opt in are grouped by their call site in the drill-down instead.
  DN_Str8 stack_trace = DN_ZeroInit;
  if (DN_BitIsSet(mem->flags, DN_MemListFlags_GlobalMemDebuggerCaptureStackTrace))
    stack_trace = DN_GlobalMemDebuggerStackTraceNow_(&dn->global_mem_debugger, /*skip=*/ 4);

  DN_TicketMutexBegin(&dn->global_mem_debugger.mem_list_mutex);

  // NOTE: Re-check after the stack-trace capture. Shutdown clears the enabled flag before it takes
  // mem_list_mutex and resets the debugger, so a tracking call that started before shutdown can
  // finish capturing here afterward. Drop the captured trace and bail instead of appending to the
  // freshly reset session.
  if (!dn->global_mem_debugger.enabled) {
    if (stack_trace.count) {
      DN_TicketMutexBegin(&dn->global_mem_debugger.alloc_table_mutex);
      DN_GlobalMemDebuggerStackTraceStringInternDel_(&dn->global_mem_debugger, stack_trace);
      DN_TicketMutexEnd(&dn->global_mem_debugger.alloc_table_mutex);
    }
    DN_TicketMutexEnd(&dn->global_mem_debugger.mem_list_mutex);
    DN_GlobalMemDebuggerReentrancyEnd_();
    return;
  }

  DN_GlobalMemList *entry = DN_Cast(DN_GlobalMemList *) DN_HTableValueFromFind(&dn->global_mem_debugger.mem_list_table, &mem);
  if (entry) {
    DN_TicketMutexBegin(&entry->alloc_mutex);
    DN_GlobalMemListAlloc alloc = DN_ZeroInit;
    alloc.ptr         = ptr;
    alloc.size        = size;
    alloc.alloc_size  = alloc_size;
    alloc.position    = DN_MemListPos(mem) - size;
    alloc.call_site   = call_site;
    alloc.stack_trace = stack_trace;
    void *appended = DN_PArrayAppendHeap(entry->allocs, &entry->allocs_count, &entry->allocs_max, &dn->global_mem_debugger.heap, alloc);
    DN_Assert(appended);
    DN_TicketMutexEnd(&entry->alloc_mutex);
  } else if (stack_trace.count) {
    DN_TicketMutexBegin(&dn->global_mem_debugger.alloc_table_mutex);
    DN_GlobalMemDebuggerStackTraceStringInternDel_(&dn->global_mem_debugger, stack_trace);
    DN_TicketMutexEnd(&dn->global_mem_debugger.alloc_table_mutex);
  }
  DN_TicketMutexEnd(&dn->global_mem_debugger.mem_list_mutex);
  DN_GlobalMemDebuggerReentrancyEnd_();
#endif
}

static void DN_GlobalMemListAllocsSync_(DN_MemList *mem, DN_MemListInfo const *old_info, DN_U64 old_wasted)
{
  if (mem && old_info) {
    DN_GlobalMemStats *stats = DN_GlobalMemStatsActive_();
    DN_I64 used_delta    = DN_Cast(DN_I64) mem->stats.info.used    - DN_Cast(DN_I64) old_info->used;
    DN_I64 commit_delta  = DN_Cast(DN_I64) mem->stats.info.commit  - DN_Cast(DN_I64) old_info->commit;
    DN_I64 reserve_delta = DN_Cast(DN_I64) mem->stats.info.reserve - DN_Cast(DN_I64) old_info->reserve;
    if (used_delta > 0)
      DN_AtomicAddU64(&stats->mem_list_used_bytes, DN_Cast(DN_U64) used_delta);
    else if (used_delta < 0)
      DN_AtomicSubU64(&stats->mem_list_used_bytes, DN_Cast(DN_U64) -used_delta);
    if (commit_delta > 0)
      DN_AtomicAddU64(&stats->mem_list_commit_bytes, DN_Cast(DN_U64) commit_delta);
    else if (commit_delta < 0)
      DN_AtomicSubU64(&stats->mem_list_commit_bytes, DN_Cast(DN_U64) -commit_delta);
    if (reserve_delta > 0)
      DN_AtomicAddU64(&stats->mem_list_reserve_bytes, DN_Cast(DN_U64) reserve_delta);
    else if (reserve_delta < 0)
      DN_AtomicSubU64(&stats->mem_list_reserve_bytes, DN_Cast(DN_U64) -reserve_delta);

    DN_U64 new_wasted = DN_MemListWasted_(mem);
    if (new_wasted > old_wasted)
      DN_AtomicAddU64(&stats->mem_list_wasted_bytes, new_wasted - old_wasted);
    else if (old_wasted > new_wasted)
      DN_AtomicSubU64(&stats->mem_list_wasted_bytes, old_wasted - new_wasted);
  }

#if DN_GLOBAL_MEM_DEBUGGER
  DN_Core *dn = g_dn_globals.dn;
  if (!dn || !dn->global_mem_debugger.enabled)
    return;
  if (!mem || !dn->global_mem_debugger.mem_list_table.kvs)
    return;
  if (DN_BitIsSet(mem->heap.flags, DN_HeapFlags_ExcludeFromMemDebugger))
    return;
  if (!DN_GlobalMemDebuggerReentrancyBegin_())
    return;

  // NOTE: The tail block's used watermark (absolute list position). Any tracked allocation whose data
  // ends above it was freed by the reset and can be dropped. Allocations are appended in ascending
  // list-position order, so the freed ones form a suffix that we pop off. No block walk required.
  DN_U64 live_end = DN_MemListPos(mem);

  DN_TicketMutexBegin(&dn->global_mem_debugger.mem_list_mutex);
  DN_GlobalMemList *entry = DN_Cast(DN_GlobalMemList *) DN_HTableValueFromFind(&dn->global_mem_debugger.mem_list_table, &mem);
  if (entry) {
    DN_TicketMutexBegin(&entry->alloc_mutex);
    while (entry->allocs_count && entry->allocs[entry->allocs_count - 1].position + entry->allocs[entry->allocs_count - 1].size > live_end) {
      DN_GlobalMemListAlloc *popped = &entry->allocs[entry->allocs_count - 1];
      if (popped->stack_trace.count) {
        DN_TicketMutexBegin(&dn->global_mem_debugger.alloc_table_mutex);
        DN_GlobalMemDebuggerStackTraceStringInternDel_(&dn->global_mem_debugger, popped->stack_trace);
        DN_TicketMutexEnd(&dn->global_mem_debugger.alloc_table_mutex);
      }
      entry->allocs_count--;
    }
    DN_TicketMutexEnd(&entry->alloc_mutex);
  }
  DN_TicketMutexEnd(&dn->global_mem_debugger.mem_list_mutex);
  DN_GlobalMemDebuggerReentrancyEnd_();
#endif
}

#if DN_GLOBAL_MEM_DEBUGGER
static void DN_GlobalMemDebuggerCommitUpdateLocked_(DN_GlobalMemDebugger *debugger, DN_MemBlock *block)
{
  DN_UPtr                uptr  = DN_Cast(DN_UPtr) block;
  DN_GlobalMemDebuggerPtrData *alloc = DN_Cast(DN_GlobalMemDebuggerPtrData *) DN_HTableValueFromFind(&debugger->alloc_table, &uptr);
  if (alloc && (alloc->flags & DN_GlobalMemDebuggerPtrFlag_Freed) == 0)
    alloc->bytes[DN_GlobalMemDebuggerAllocType_Commit] = block->commit;
}
#endif

static void DN_GlobalMemDebuggerCommitUpdate_(DN_MemList *mem, DN_MemBlock *block, DN_U64 commit_delta)
{
  if (commit_delta) {
    DN_GlobalMemStats *stats = DN_GlobalMemStatsActive_();
    DN_AtomicAddU64(&stats->mem_list_commit_bytes, commit_delta);
  }

#if !DN_GLOBAL_MEM_DEBUGGER
  (void)mem;
  (void)block;
#endif

#if DN_GLOBAL_MEM_DEBUGGER
  DN_Core *dn = g_dn_globals.dn;
  if (!dn || !dn->global_mem_debugger.enabled)
    return;
  if (!mem || !block || !dn->global_mem_debugger.alloc_table.kvs)
    return;

  // NOTE: Excluded heaps are not tracked by the debugger, and the snapshot holds the alloc table
  // mutex while it allocates from its own (excluded) arena, so skip excluded heaps to avoid a
  // re-entrant deadlock.
  if (DN_BitIsSet(mem->heap.flags, DN_HeapFlags_ExcludeFromMemDebugger))
    return;
  if (g_dn_tc_globals.mem_debugger_reentrancy_check)
    return;

  DN_TicketMutexBegin(&dn->global_mem_debugger.alloc_table_mutex);
  DN_GlobalMemDebuggerCommitUpdateLocked_(&dn->global_mem_debugger, block);
  DN_TicketMutexEnd(&dn->global_mem_debugger.alloc_table_mutex);
#endif
}

static void DN_GlobalMemDebuggerReset_(DN_GlobalMemDebugger *debugger)
{
  if (!debugger || !debugger->alloc_table.kvs)
    return;
  if (!DN_GlobalMemDebuggerReentrancyBegin_())
    return;

  // NOTE: Drop the per-memory-list allocation records. The registered memory lists themselves are
  // preserved so allocation tracking can resume immediately after the reset.
  DN_TicketMutexBegin(&debugger->mem_list_mutex);
  for (DN_ForItSize(it, DN_GlobalMemListKV, debugger->mem_list_kvs, debugger->mem_list_table.max)) {
    DN_GlobalMemListKV *kv = it.data;
    if (!DN_HTableHashIsValue(kv->hash))
      continue;
    DN_GlobalMemList *entry = &kv->value;
    DN_TicketMutexBegin(&entry->alloc_mutex);
    if (entry->allocs) {
      DN_HeapDealloc(&debugger->heap, entry->allocs, entry->allocs_max * sizeof(DN_GlobalMemListAlloc));
      entry->allocs       = NULL;
      entry->allocs_count = 0;
      entry->allocs_max   = 0;
    }
    DN_TicketMutexEnd(&entry->alloc_mutex);
  }
  DN_TicketMutexEnd(&debugger->mem_list_mutex);

  // NOTE: Drop all tracked heap allocations. Interned stack-trace strings are intentionally kept as
  // a cache: an allocation/deallocation that raced with the reset may still be holding a pointer to
  // an interned trace, and the cache is safe to reuse.
  DN_TicketMutexBegin(&debugger->alloc_table_mutex);
  for (DN_ForItSize(it, DN_GlobalMemDebuggerKV, debugger->alloc_table_kvs, debugger->alloc_table.max)) {
    DN_GlobalMemDebuggerKV *kv = it.data;
    if (!DN_HTableHashIsValue(kv->hash))
      continue;
    DN_GlobalMemDebuggerPtrData *alloc = &kv->value;
    if (debugger->flags & DN_GlobalMemDebuggerFlags_HeapAllocCallSiteStrings) {
      DN_GlobalMemDebuggerCallsiteHeapBytesDel_(debugger, alloc->call_site);
      if (alloc->call_site.name.count)
        DN_HeapDealloc(&debugger->heap, alloc->call_site.name.data, alloc->call_site.name.count + 1);
      if (alloc->call_site.file.count)
        DN_HeapDealloc(&debugger->heap, alloc->call_site.file.data, alloc->call_site.file.count + 1);
      if (alloc->call_site.function.count)
        DN_HeapDealloc(&debugger->heap, alloc->call_site.function.data, alloc->call_site.function.count + 1);
    }
  }
  DN_HTableDeinit(&debugger->alloc_table);
  {
    DN_HTableInitArgs init_args         = DN_HTableInitArgsDefault(DN_GlobalMemDebuggerKV, debugger->alloc_table_kvs, hash, key, value);
    debugger->alloc_table = DN_HTableInitHeapAssert(init_args, &debugger->heap);
  }
  DN_TicketMutexEnd(&debugger->alloc_table_mutex);

  DN_GlobalMemDebuggerReentrancyEnd_();
}

DN_API void DN_Init(DN_Core *dn, DN_InitFlags flags, DN_TcInitArgs args)
{
  (void)args;
  DN_Set(dn);
  dn->init_flags = flags;

  if (DN_BitIsSet(flags, DN_InitFlags_OS)) {
    #if DN_WITH_OS
    DN_OsCore *os = &dn->os;
    dn->os_init   = true;
    DN_Os_SetLogPrintFuncToOS();

    // NOTE: Query OS information
    {
      #if defined(DN_PLATFORM_WIN32)
      SYSTEM_INFO system_info = DN_ZeroInit;
      GetSystemInfo(&system_info);
      os->logical_processor_count = system_info.dwNumberOfProcessors;
      os->page_size               = system_info.dwPageSize;
      os->alloc_granularity       = system_info.dwAllocationGranularity;
      #else
        #if defined(DN_PLATFORM_EMSCRIPTEN)
        os->logical_processor_count = 1;
        #else
        os->logical_processor_count = get_nprocs();
        #endif
      os->page_size               = getpagesize();
      os->alloc_granularity       = os->page_size;
      #endif
    }

    {
      // NOTE: We initially exclude the OS allocation from the mem debugger because when we allocate
      // memory, it hits the debug hook and tries to register the allocation. The memory debugger
      // on `DN_Os_W32Init` to create stack traces which has not run yet. So we exclude it for now
      // and add it into the memory debugger manually after the fact.
      DN_Heap heap = DN_Os_HeapInitDefault();
      heap.flags  |= DN_HeapFlags_ExcludeFromMemDebugger;

      os->mem      = DN_MemListFromHeap(DN_Megabytes(1), DN_Kilobytes(4), DN_MemListFlags_Nil, heap, "DN OS MemList");
      os->arena    = DN_ArenaFromMemList(os->mem);

      #if defined(DN_PLATFORM_WIN32)
      os->platform_context = DN_ArenaNew(&os->arena, DN_OsW32Core, DN_ZMem_Yes);
      #elif defined(DN_PLATFORM_POSIX) || defined(DN_PLATFORM_EMSCRIPTEN)
      os->platform_context = DN_ArenaNew(&os->arena, DN_OsPosixCore, DN_ZMem_Yes);
      #endif

      #if defined(DN_PLATFORM_WIN32)
      DN_Os_W32Init(DN_Cast(DN_OsW32Core *) os->platform_context);
      #else
      DN_Os_PosixInit(DN_Cast(DN_OsPosixCore *)os->platform_context);
      #endif
    }

    // NOTE: Mem Debugger
    if (DN_GLOBAL_MEM_DEBUGGER) {
      // NOTE: Promote any enable request staged before DN_Init into the shared core so every module
      // that reaches this `DN_Core` observes the same state.
      if (g_dn_globals.global_mem_debugger_enabled_pending) {
        g_dn_globals.global_mem_debugger_enabled_pending = false;
        dn->global_mem_debugger.enabled                  = true;
      }

      // NOTE: Setup the mem debugger table with allocation tracking turned off on because we're
      // allocating before we've setup the table to track allocations itself (and would otherwise cause an recursive loop).
      dn->global_mem_debugger.heap       = DN_Os_HeapInitBasic();
      dn->global_mem_debugger.heap.flags |= DN_HeapFlags_ExcludeFromMemDebugger;

      // NOTE: Backing heap for the per-frame snapshot. It is created here (in the EXE) so the heap's
      // OS function pointers remain valid across DLL hot reloads, and it is excluded so building the
      // snapshot never recurses into the debugger's own tracking.
      dn->global_mem_debugger.snapshot_heap       = DN_Os_HeapInitVirtual();
      dn->global_mem_debugger.snapshot_heap.flags |= DN_HeapFlags_ExcludeFromMemDebugger;

      if (DN_BitIsSet(flags, DN_InitFlags_GlobalMemDebuggerHeapAllocCallSiteStrings))
        dn->global_mem_debugger.flags |= DN_GlobalMemDebuggerFlags_HeapAllocCallSiteStrings;

      if (dn->global_mem_debugger.enabled) {
        // NOTE: The debugger was enabled before DN_Init ran, so it has observed every allocation
        // since the process started. We manually record the allocations made while bootstrapping
        // below, giving us a complete mapping of allocations <-> deallocations. Only in this case is
        // it safe to assert on untracked deallocations.
        dn->global_mem_debugger.flags |= DN_GlobalMemDebuggerFlags_AssertOnUntrackedDeallocs;
      }

      // NOTE: Initialise the allocation table which tracks heaps allocations
      DN_CallSite alloc_call_site = DN_CallSiteNowNamed("DN Memory Debugger Hash Table");
      {
        DN_HTableInitArgs init_args         = DN_HTableInitArgsDefault(DN_GlobalMemDebuggerKV, dn->global_mem_debugger.alloc_table_kvs, hash, key, value);
        dn->global_mem_debugger.alloc_table = DN_HTableInitHeapAssert(init_args, &dn->global_mem_debugger.heap);
      }

      // NOTE: Initialise the mem-list table which tracks memory list allocators and their individual allocations
      {
        DN_HTableInitArgs init_args            = DN_HTableInitArgsDefault(DN_GlobalMemListKV, dn->global_mem_debugger.mem_list_kvs, hash, key, value);
        dn->global_mem_debugger.mem_list_table = DN_HTableInitHeapAssert(init_args, &dn->global_mem_debugger.heap);
      }

      // NOTE: Initialise the stack trace table which string interns the stack trace
      {
        DN_HTableInitArgs init_args                             = DN_HTableInitArgsDefault(DN_GlobalMemDebuggerStringInternKV, dn->global_mem_debugger.stack_trace_string_intern_table_kvs, hash, key, value);
        dn->global_mem_debugger.stack_trace_string_intern_table = DN_HTableInitHeapAssert(init_args, &dn->global_mem_debugger.heap);
      }

      // NOTE: Unset the exclusion flag and manually add the pointers we allocated
      os->mem->heap.flags &= ~DN_HeapFlags_ExcludeFromMemDebugger;
      for (DN_MemBlock *block = os->arena.mem->curr; block; block = block->prev)
        DN_GlobalMemDebuggerAlloc(&dn->global_mem_debugger, block, block->reserve, block->commit, /*alloc_can_leak=*/true, alloc_call_site);

      // NOTE: The OS mem list was created before the registry existed, register it now
      DN_GlobalMemListRegister_(os->mem);
    }

    os->cpu_report = DN_CpuGetReport();

    #define DN_CPU_FEAT_XENTRY(label) g_dn_cpu_feature_decl[DN_CpuFeature_##label] = DN_Literal(DN_CpuFeatureDecl){DN_CpuFeature_##label, DN_Str8Lit(#label)};
    DN_CPU_FEAT_XMACRO
    #undef DN_CPU_FEAT_XENTRY
    DN_Assert(g_dn_globals.dn);

    // NOTE: Initialise thread context
    DN_Heap tc_heap  = DN_Os_HeapInitDefault();
    tc_heap.flags   |= DN_HeapFlags_MemDebuggerCanLeakPtr;
    DN_TcInitFromHeap(&dn->main_tc, DN_Os_ThreadID(), args, tc_heap);
    DN_TcEquip(&dn->main_tc);
    #endif // DN_WITH_OS
  }

  // NOTE: Print out init features
  char buf[4096];
  DN_USize buf_size = 0;
  if (DN_BitIsSet(flags, DN_InitFlags_LogLibFeatures)) {
    DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), "DN initialised:\n");
    #if DN_WITH_OS
    DN_F32 page_size_kib         = dn->os.page_size / 1024.0f;
    DN_F32 alloc_granularity_kib = dn->os.alloc_granularity / 1024.0f;
    DN_FmtAppendTruncate(buf,
                         &buf_size,
                         sizeof(buf),
                         DN_Str8Lit("..."),
                         "  OS Page/Granularity/Cores: %.0fKiB/%.0fKiB/%u\n",
                         page_size_kib,
                         alloc_granularity_kib,
                         dn->os.logical_processor_count);
    #endif

    DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), "  Thread Context: ");
    if (DN_BitIsSet(flags, DN_InitFlags_OS)) {
      DN_Arena *arena = dn->main_tc.main_arena;
      DN_Str8   heap  = DN_Str8Lit("");
      switch (arena->mem->heap.type) {
        case DN_HeapType_Nil:     break;
        case DN_HeapType_Basic:   heap = DN_Str8Lit("Basic"); break;
        case DN_HeapType_Virtual: heap = DN_Str8Lit("Virtual"); break;
      }
      DN_Str8x32 main_commit  = DN_Str8x32FromByteCountU64Auto(dn->main_tc.main_arena->mem->curr->commit);
      DN_Str8x32 main_reserve = DN_Str8x32FromByteCountU64Auto(dn->main_tc.main_arena->mem->curr->reserve);
      DN_Str8x32 err_commit   = DN_Str8x32FromByteCountU64Auto(dn->main_tc.err_sink.arena->mem->curr->commit);
      DN_Str8x32 err_reserve  = DN_Str8x32FromByteCountU64Auto(dn->main_tc.err_sink.arena->mem->curr->reserve);
      DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), "M %.*s/%.*s", DN_Str8PrintFmt(main_commit), DN_Str8PrintFmt(main_reserve));
      if (dn->main_tc.temp_arenas_count) {
        DN_Arena  *temp         = dn->main_tc.temp_arenas[0];
        DN_Str8x32 temp_commit  = DN_Str8x32FromByteCountU64Auto(temp->mem->curr->commit);
        DN_Str8x32 temp_reserve = DN_Str8x32FromByteCountU64Auto(temp->mem->curr->reserve);
        DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), " T(x%zu) %.*s/%.*s", dn->main_tc.temp_arenas_count, DN_Str8PrintFmt(temp_commit), DN_Str8PrintFmt(temp_reserve));
      }
      DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), " E %.*s/%.*s (%.*s)\n", DN_Str8PrintFmt(err_commit), DN_Str8PrintFmt(err_reserve), DN_Str8PrintFmt(heap));
    } else {
      DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), "N/A\n");
    }

    #if DN_HAS_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
    if (DN_ASAN_POISON) {
      DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), "  ASAN manual poisoning%s\n", DN_ASAN_VET_POISON ? " (+vet sanity checks)" : "");
      DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), "  ASAN poison guard size: %u\n", DN_ASAN_POISON_GUARD_SIZE);
    }
    #endif

    if (DN_GLOBAL_MEM_DEBUGGER)
      DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), "  Global memory debugger available\n");

    #if defined(DN_PLATFORM_EMSCRIPTEN) || defined(DN_PLATFORM_POSIX)
    DN_OsPosixCore *posix = DN_Cast(DN_OsPosixCore *)g_dn_globals.dn->os.platform_context;
    DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), "  Clock GetTime: %S\n", posix->clock_monotonic_raw ? DN_Str8Lit("CLOCK_MONOTONIC_RAW") : DN_Str8Lit("CLOCK_MONOTONIC"));
    #endif

    // TODO(doyle): Add stacktrace feature log
  }

  if (DN_BitIsSet(flags, DN_InitFlags_LogCPUFeatures)) {
    DN_Assert(dn->os_init);
    #if DN_WITH_OS
    DN_CpuReport const *report = &dn->os.cpu_report;
    DN_Str8             brand  = DN_Str8TrimWhitespaceAround(DN_Str8FromPtr(report->brand, sizeof(report->brand) - 1));
    DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), "  CPU '%.*s' from '%s' detected:\n", DN_Str8PrintFmt(brand), report->vendor);

    DN_USize longest_feature_name = 0;
    for (DN_ForIndexU(feature_index, DN_CpuFeature_Count)) {
      DN_CpuFeatureDecl feature_decl = g_dn_cpu_feature_decl[feature_index];
      longest_feature_name           = DN_Max(longest_feature_name, feature_decl.label.count);
    }

    for (DN_ForIndexU(feature_index, DN_CpuFeature_Count)) {
      DN_CpuFeatureDecl feature_decl = g_dn_cpu_feature_decl[feature_index];
      bool              has_feature  = DN_CpuHasFeature(report, feature_decl.value);
      DN_FmtAppendTruncate(buf,
                           &buf_size,
                           sizeof(buf),
                           DN_Str8Lit("..."),
                           "    %.*s:%*s%s\n",
                           DN_Str8PrintFmt(feature_decl.label),
                           DN_Cast(int)(longest_feature_name - feature_decl.label.count),
                           "",
                           has_feature ? "available" : "not available");
    }
    #endif
  }

  if (buf_size)
    DN_LogDebugF("%.*s", DN_Cast(int)buf_size, buf);
}

DN_API DN_Core *DN_InitOsMemAlloc(DN_InitFlags flags, DN_TcInitArgs args)
{
  DN_Core *result = {};
  #if defined(DN_WITH_OS)
  result = DN_Cast(DN_Core *)DN_Os_MemAlloc(sizeof(DN_Core), DN_ZMem_Yes);
  DN_Init(result, flags, args);
  DN_GlobalMemDebuggerAlloc(&result->global_mem_debugger, result, /*reserve=*/ sizeof(*result), /*commit=*/ sizeof(*result), /*ptr_can_leak=*/ true, DN_CallSiteNowNamed("DN Core Init"));
  #else
  (void)args; (void)flags;
  DN_AssertInvalidCodePath;
  #endif
  return result;
}

static void DN_GlobalMemStatsPromoteField_(DN_U64 *dst, DN_U64 *src)
{
  // NOTE: Drain the staged value atomically. Any value staged concurrently after this read is left
  // in `src` for the next promotion instead of being wiped.
  DN_U64 value = DN_AtomicAddU64(src, 0);
  if (value) {
    DN_AtomicAddU64(dst, value);
    DN_AtomicSubU64(src, value);
  }
}

DN_API void DN_Set(DN_Core *dn)
{
  g_dn_globals.dn = dn;
  if (dn) {
    DN_GlobalMemStats *pending = &g_dn_globals.global_mem_stats_pending;
    DN_GlobalMemStats *stats   = &dn->global_mem_debugger.mem_stats;
    DN_GlobalMemStatsPromoteField_(&stats->reserve_bytes,     &pending->reserve_bytes);
    DN_GlobalMemStatsPromoteField_(&stats->commit_bytes,      &pending->commit_bytes);
    DN_GlobalMemStatsPromoteField_(&stats->vmem_allocs_total, &pending->vmem_allocs_total);
    DN_GlobalMemStatsPromoteField_(&stats->vmem_allocs_frame, &pending->vmem_allocs_frame);
    DN_GlobalMemStatsPromoteField_(&stats->mem_allocs_total,       &pending->mem_allocs_total);
    DN_GlobalMemStatsPromoteField_(&stats->mem_allocs_frame,       &pending->mem_allocs_frame);
    DN_GlobalMemStatsPromoteField_(&stats->mem_list_used_bytes,    &pending->mem_list_used_bytes);
    DN_GlobalMemStatsPromoteField_(&stats->mem_list_commit_bytes,  &pending->mem_list_commit_bytes);
    DN_GlobalMemStatsPromoteField_(&stats->mem_list_reserve_bytes, &pending->mem_list_reserve_bytes);
    DN_GlobalMemStatsPromoteField_(&stats->mem_list_wasted_bytes,  &pending->mem_list_wasted_bytes);
    DN_TcEquip(&dn->main_tc);
  }
}

DN_API DN_Core *DN_Get()
{
  DN_Core *result = g_dn_globals.dn;
  return result;
}

DN_API bool DN_GlobalMemDebuggerEnable(bool enable)
{
  bool result = false;
  if (!DN_GLOBAL_MEM_DEBUGGER)
    return result;

  DN_Core *dn = g_dn_globals.dn;
  if (dn) {
    DN_GlobalMemDebugger *debugger = &dn->global_mem_debugger;
    result                         = debugger->enabled;
    if (result != enable) {
      if (enable) {
        // NOTE: Do not clear AssertOnUntrackedDeallocs. Any allocation made while tracking was off is
        // still live and will be freed after re-enabling, so those deallocations remain untracked and
        // must continue to be ignored.
        debugger->enabled = true;
      } else {
        // NOTE: Clear the flag before taking the debugger locks and resetting. In-flight tracking calls
        // observe this at their second enabled check and discard anything they captured.
        debugger->enabled = false;

        // NOTE: Once tracking has been turned off we can no longer have a complete view of allocations
        // and deallocations, even after re-enabling. Drop the assert so untracked deallocations go
        // through instead of tripping the allocation-table assertion.
        debugger->flags &= ~DN_GlobalMemDebuggerFlags_AssertOnUntrackedDeallocs;
        DN_GlobalMemDebuggerReset_(debugger);
      }
    }
  } else {
    // NOTE: Called before DN_Init. Stage the request; DN_Init promotes it into the shared core.
    result                                           = g_dn_globals.global_mem_debugger_enabled_pending;
    g_dn_globals.global_mem_debugger_enabled_pending = enable;
  }

  return result;
}

DN_API bool DN_GlobalMemDebuggerEnabled(void)
{
  bool result = false;
  if (DN_GLOBAL_MEM_DEBUGGER) {
    DN_Core *dn = g_dn_globals.dn;
    result      = dn ? dn->global_mem_debugger.enabled : g_dn_globals.global_mem_debugger_enabled_pending;
  }
  return result;
}

DN_API DN_GlobalMemDebugger *DN_GlobalMemDebuggerGet(void)
{
  DN_Core *dn                  = g_dn_globals.dn;
  DN_GlobalMemDebugger *result = dn ? &dn->global_mem_debugger : NULL;
  return result;
}

DN_API void DN_GlobalMemStatsAlloc(DN_USize size)
{
  DN_GlobalMemStats *stats = DN_GlobalMemStatsActive_();
  DN_AtomicAddU64(&stats->reserve_bytes,     size);
  DN_AtomicAddU64(&stats->commit_bytes,      size);
  DN_AtomicAddU64(&stats->mem_allocs_total,  1);
  DN_AtomicAddU64(&stats->mem_allocs_frame,  1);
}

DN_API void DN_GlobalMemStatsDealloc(DN_USize size)
{
  DN_GlobalMemStats *stats = DN_GlobalMemStatsActive_();
  DN_AtomicSubU64(&stats->reserve_bytes, size);
  DN_AtomicSubU64(&stats->commit_bytes,  size);
}

DN_API void DN_GlobalMemStatsReserve(DN_USize reserve, bool committed)
{
  DN_GlobalMemStats *stats = DN_GlobalMemStatsActive_();
  DN_AtomicAddU64(&stats->reserve_bytes, reserve);
  if (committed) {
    DN_AtomicAddU64(&stats->commit_bytes,      reserve);
    DN_AtomicAddU64(&stats->vmem_allocs_total, 1);
    DN_AtomicAddU64(&stats->vmem_allocs_frame, 1);
  }
}

DN_API void DN_GlobalMemStatsCommit(DN_USize commit)
{
  DN_GlobalMemStats *stats = DN_GlobalMemStatsActive_();
  DN_AtomicAddU64(&stats->commit_bytes,      commit);
  DN_AtomicAddU64(&stats->vmem_allocs_total, 1);
  DN_AtomicAddU64(&stats->vmem_allocs_frame, 1);
}

DN_API void DN_GlobalMemStatsDecommit(DN_USize commit)
{
  DN_GlobalMemStats *stats = DN_GlobalMemStatsActive_();
  DN_AtomicSubU64(&stats->commit_bytes, commit);
}

DN_API void DN_GlobalMemStatsRelease(DN_USize reserve, DN_USize commit)
{
  DN_GlobalMemStats *stats = DN_GlobalMemStatsActive_();
  DN_AtomicSubU64(&stats->reserve_bytes, reserve);
  DN_AtomicSubU64(&stats->commit_bytes,  commit);
}

DN_API void DN_BeginFrame()
{
  DN_Core *dn = g_dn_globals.dn;
  if (!dn)
    return;
  DN_GlobalMemStats *stats = &dn->global_mem_debugger.mem_stats;
  DN_AtomicSetValue64(&stats->mem_allocs_frame,  0);
  DN_AtomicSetValue64(&stats->vmem_allocs_frame, 0);
}

DN_API bool DN_VerifyArgsF(DN_VerifyType type, bool expr, DN_CallSite call_site, DN_Str8 expr_str8, char const *fmt, ...)
{
  bool result = expr;
  if (result)
    return result;

  DN_TcScratch scratch = DN_TcScratchBeginArena(NULL, 0);
  {
    DN_Str8Builder builder = DN_Str8BuilderFromArena(&scratch.arena);

    // NOTE: Log message prefix
    DN_Str8BuilderAppendF(&builder, "Verify [%.*s] failed%s", DN_Str8PrintFmt(expr_str8), fmt ? ". " : "");

    // NOTE: Log user message
    if (fmt) {
      va_list args;
      va_start(args, fmt);
      DN_Str8BuilderAppendFV(&builder, fmt, args);
      va_end(args);
    }

    // NOTE: Log stack trace
    if (type == DN_VerifyType_Nil && DN_PARANOIA_LEVEL) {
      DN_Str8 trace = DN_Str8FromStackTraceNowArena(&scratch.arena, 128 /*limit*/, 4 /*skip*/);
      DN_Str8BuilderAppendF(&builder, "\nTrace:\n  ");
      DN_Str8BuilderAppendRef(&builder, DN_Str8PadNewLinesArena(trace, DN_Str8Lit("  "), &scratch.arena));
    }

    DN_Str8         log            = DN_Str8FromStr8BuilderArena(&builder, &scratch.arena);
    DN_LogType      log_type       = type == DN_VerifyType_Nil ? DN_LogType_Error : DN_LogType_Warning;
    DN_LogTypeParam log_type_param = DN_LogTypeParamFromType(log_type);
    DN_LogPrintF(log_type_param, call_site, DN_LogFlags_Nil, "%.*s", DN_Str8PrintFmt(log));
  }
  DN_TcScratchEnd(&scratch);

  if (type == DN_VerifyType_Nil && DN_PARANOIA_LEVEL) {
    DN_DebugBreak;
  }
  return result;
}

DN_API bool DN_VerifyArgs(DN_VerifyType type, bool expr, DN_CallSite call_site, DN_Str8 expr_str8) {
  bool result = DN_VerifyArgsF(type, expr, call_site, expr_str8, /*fmt=*/ 0);
  return result;
}

DN_API bool DN_MemStartsWith(void const *lhs, DN_USize lhs_count, void const *rhs, DN_USize rhs_count)
{
  bool result = false;
  if (lhs_count >= rhs_count)
    result = DN_MemEqUnsafe(lhs, rhs, rhs_count);
  return result;
}

DN_API bool DN_MemEq(void const *lhs, DN_USize lhs_count, void const *rhs, DN_USize rhs_count)
{
  bool result = lhs_count == rhs_count && DN_Memcmp(lhs, rhs, rhs_count) == 0;
  return result;
}

DN_API bool DN_MemEqUnsafe(void const *lhs, void const *rhs, DN_USize count)
{
  bool result = DN_Memcmp(lhs, rhs, count) == 0;
  return result;
}

#if !defined(DN_PLATFORM_ARM64) && !defined(DN_PLATFORM_EMSCRIPTEN)
  #define DN_SUPPORTS_CPU_ID
#endif

#if defined(DN_SUPPORTS_CPU_ID) && (defined(DN_COMPILER_GCC) || defined(DN_COMPILER_CLANG))
  #include <cpuid.h>
#endif

DN_CpuFeatureDecl g_dn_cpu_feature_decl[DN_CpuFeature_Count];

DN_API DN_U64 DN_AtomicSetValue64(DN_U64 volatile *target, DN_U64 value)
{
#if defined(DN_COMPILER_MSVC) || defined(DN_COMPILER_CLANG_CL)
  __int64 result;
  do {
    result = *target;
  } while (DN_AtomicCompareExchange64(target, value, result) != result);
  return DN_Cast(DN_U64) result;
#elif defined(DN_COMPILER_GCC) || defined(DN_COMPILER_CLANG)
  DN_U64 result = __sync_lock_test_and_set(target, value);
  return result;
#else
  #error Unsupported compiler
#endif
}

DN_API DN_U32 DN_AtomicSetValue32(DN_U32 volatile *target, DN_U32 value)
{
#if defined(DN_COMPILER_MSVC) || defined(DN_COMPILER_CLANG_CL)
  long result;
  do {
    result = *target;
  } while (DN_AtomicCompareExchange32(target, value, result) != result);
  return result;
#elif defined(DN_COMPILER_GCC) || defined(DN_COMPILER_CLANG)
  long result = __sync_lock_test_and_set(target, value);
  return result;
#else
  #error Unsupported compiler
#endif
}

DN_API DN_USize DN_AlignUpPowerOfTwoUSize(DN_USize val)
{
  DN_USize leading_zeros = DN_CountLeadingZerosUSize(val);
  DN_USize bits          = sizeof(DN_USize) * 8 - 1;
  DN_USize result        = leading_zeros == 0 ? SIZE_MAX : 1ULL << (bits - leading_zeros + 1);
  return result;
}

DN_API DN_U64 DN_AlignUpPowerOfTwoU64(DN_U64 val)
{
  DN_U64 leading_zeros = DN_CountLeadingZerosU64(val);
  DN_U64 result        = leading_zeros == 0 ? UINT64_MAX : 1ULL << (63 - leading_zeros + 1);
  return result;
}

DN_API DN_U32 DN_AlignUpPowerOfTwoU32(DN_U32 val)
{
  DN_U32 leading_zeros = DN_CountLeadingZerosU32(val);
  DN_U32 result        = leading_zeros == 0 ? UINT32_MAX : 1ULL << (31 - leading_zeros + 1);
  return result;
}

DN_API bool DN_OnceEveryTick(DN_U64 *trigger_tick, DN_U64 now_tick, DN_U64 tick_interval)
{
  bool result = now_tick >= *trigger_tick;
  if (result)
    *trigger_tick = now_tick + tick_interval;
  return result;
}

DN_API DN_Retry DN_RetryInit(DN_U64 min_interval_in_ticks, DN_U64 max_interval_in_ticks, DN_F32 backoff_coeff)
{
  DN_Retry result              = {};
  result.min_interval_in_ticks = min_interval_in_ticks;
  result.max_interval_in_ticks = max_interval_in_ticks;
  result.interval_in_ticks     = min_interval_in_ticks;
  result.backoff_coeff         = backoff_coeff;
  return result;
}

DN_API void DN_RetryReset(DN_Retry *retry)
{
  retry->interval_in_ticks = retry->min_interval_in_ticks;
}

DN_API bool DN_RetryNow(DN_Retry *retry, DN_U64 now_tick)
{
  bool result = !retry->has_fired || (now_tick - retry->last_attempt_at_tick) >= retry->interval_in_ticks;
  if (result) {
    retry->has_fired            = true;
    retry->last_attempt_at_tick = now_tick;
  }
  return result;
}

DN_API void DN_RetrySetResult(DN_Retry *retry, bool success)
{
  if (success) {
    retry->interval_in_ticks = retry->min_interval_in_ticks;
  } else {
    retry->interval_in_ticks = DN_Cast(DN_U64)(retry->interval_in_ticks * retry->backoff_coeff);
    retry->interval_in_ticks = DN_Min(retry->interval_in_ticks, retry->max_interval_in_ticks);
  }
}

DN_API void DN_RetrySetSuccess(DN_Retry *retry)
{
  DN_RetrySetResult(retry, true);
}

DN_API void DN_RetrySetFailed(DN_Retry *retry)
{
  DN_RetrySetResult(retry, false);
}

DN_API void DN_ByteSwapU64Ptr(DN_U8 *dest, DN_U64 src)
{
  dest[0] = DN_Cast(DN_U8)((src >> 56) & 0xFF);
  dest[1] = DN_Cast(DN_U8)((src >> 48) & 0xFF);
  dest[2] = DN_Cast(DN_U8)((src >> 40) & 0xFF);
  dest[3] = DN_Cast(DN_U8)((src >> 32) & 0xFF);
  dest[4] = DN_Cast(DN_U8)((src >> 24) & 0xFF);
  dest[5] = DN_Cast(DN_U8)((src >> 16) & 0xFF);
  dest[6] = DN_Cast(DN_U8)((src >> 8) & 0xFF);
  dest[7] = DN_Cast(DN_U8)(src & 0xFF);
}

DN_API DN_CpuIDResult DN_CpuID(DN_CpuIDArgs args)
{
  DN_CpuIDResult result = DN_ZeroInit;
#if defined(DN_SUPPORTS_CPU_ID)
  __cpuidex(result.values, args.eax, args.ecx);
#endif
  return result;
}

DN_API DN_USize DN_CpuHasFeatureArray(DN_CpuReport const *report, DN_CpuFeatureQuery *features, DN_USize features_size)
{
  DN_USize       result = 0;
  DN_USize const BITS   = sizeof(report->features[0]) * 8;
  for (DN_ForIndexU(feature_index, features_size)) {
    DN_CpuFeatureQuery *query       = features + feature_index;
    DN_USize            chunk_index = query->feature / BITS;
    DN_USize            chunk_bit   = query->feature % BITS;
    DN_U64              chunk       = report->features[chunk_index];
    query->available                = chunk & (1ULL << chunk_bit);
    result += DN_Cast(int) query->available;
  }

  return result;
}

DN_API bool DN_CpuHasFeature(DN_CpuReport const *report, DN_CpuFeature feature)
{
  DN_CpuFeatureQuery query = DN_ZeroInit;
  query.feature            = feature;
  bool result              = DN_CpuHasFeatureArray(report, &query, 1) == 1;
  return result;
}

DN_API bool DN_CpuHasAllFeatures(DN_CpuReport const *report, DN_CpuFeature const *features, DN_USize features_size)
{
  bool result = true;
  for (DN_USize index = 0; result && index < features_size; index++)
    result &= DN_CpuHasFeature(report, features[index]);
  return result;
}

DN_API void DN_CpuSetFeature(DN_CpuReport *report, DN_CpuFeature feature)
{
  DN_Assert(feature < DN_CpuFeature_Count);
  DN_USize const BITS        = sizeof(report->features[0]) * 8;
  DN_USize       chunk_index = feature / BITS;
  DN_USize       chunk_bit   = feature % BITS;
  report->features[chunk_index] |= (1ULL << chunk_bit);
}

DN_API DN_CpuReport DN_CpuGetReport()
{
  DN_CpuReport   result                 = DN_ZeroInit;
#if defined(DN_SUPPORTS_CPU_ID)
  DN_CpuIDResult fn_0000_[500]          = DN_ZeroInit;
  DN_CpuIDResult fn_8000_[500]          = DN_ZeroInit;
  int const      EXTENDED_FUNC_BASE_EAX = 0x80000000;
  int const      REGISTER_SIZE          = sizeof(fn_0000_[0].reg.eax);

  // NOTE: Query standard/extended numbers
  {
    DN_CpuIDArgs args = DN_ZeroInit;

    // NOTE: Query standard function (e.g. eax = 0x0)         for function count + cpu vendor
    args        = DN_Literal(DN_CpuIDArgs)DN_ZeroInit;
    fn_0000_[0] = DN_CpuID(args);

    // NOTE: Query extended function (e.g. eax = 0x80000000) for function count + cpu vendor
    args        = DN_Literal(DN_CpuIDArgs)DN_ZeroInit;
    args.eax    = DN_Cast(int) EXTENDED_FUNC_BASE_EAX;
    fn_8000_[0] = DN_CpuID(args);
  }

  // NOTE: Extract function count
  int const STANDARD_FUNC_MAX_EAX = fn_0000_[0x0000].reg.eax;
  int const EXTENDED_FUNC_MAX_EAX = fn_8000_[0x0000].reg.eax;

  // NOTE: Enumerate all CPUID results for the known function counts
  {
    DN_AssertF((STANDARD_FUNC_MAX_EAX + 1) <= DN_ArrayCountI(fn_0000_),
               "Max standard count is %d",
               STANDARD_FUNC_MAX_EAX + 1);
    DN_AssertF((DN_Cast(DN_ISize) EXTENDED_FUNC_MAX_EAX - EXTENDED_FUNC_BASE_EAX + 1) <= DN_ArrayCountI(fn_8000_),
               "Max extended count is %zu",
               DN_Cast(DN_ISize) EXTENDED_FUNC_MAX_EAX - EXTENDED_FUNC_BASE_EAX + 1);

    for (int eax = 1; eax <= STANDARD_FUNC_MAX_EAX; eax++) {
      DN_CpuIDArgs args = DN_ZeroInit;
      args.eax          = eax;
      fn_0000_[eax]     = DN_CpuID(args);
    }

    for (int eax = EXTENDED_FUNC_BASE_EAX + 1, index = 1; eax <= EXTENDED_FUNC_MAX_EAX; eax++, index++) {
      DN_CpuIDArgs args = DN_ZeroInit;
      args.eax          = eax;
      fn_8000_[index]   = DN_CpuID(args);
    }
  }

  // NOTE: Query CPU vendor
  {
    DN_Memcpy(result.vendor + 0, &fn_8000_[0x0000].reg.ebx, REGISTER_SIZE);
    DN_Memcpy(result.vendor + 4, &fn_8000_[0x0000].reg.edx, REGISTER_SIZE);
    DN_Memcpy(result.vendor + 8, &fn_8000_[0x0000].reg.ecx, REGISTER_SIZE);
  }

  // NOTE: Query CPU brand
  if (EXTENDED_FUNC_MAX_EAX >= (EXTENDED_FUNC_BASE_EAX + 4)) {
    DN_Memcpy(result.brand + 0, &fn_8000_[0x0002].reg.eax, REGISTER_SIZE);
    DN_Memcpy(result.brand + 4, &fn_8000_[0x0002].reg.ebx, REGISTER_SIZE);
    DN_Memcpy(result.brand + 8, &fn_8000_[0x0002].reg.ecx, REGISTER_SIZE);
    DN_Memcpy(result.brand + 12, &fn_8000_[0x0002].reg.edx, REGISTER_SIZE);

    DN_Memcpy(result.brand + 16, &fn_8000_[0x0003].reg.eax, REGISTER_SIZE);
    DN_Memcpy(result.brand + 20, &fn_8000_[0x0003].reg.ebx, REGISTER_SIZE);
    DN_Memcpy(result.brand + 24, &fn_8000_[0x0003].reg.ecx, REGISTER_SIZE);
    DN_Memcpy(result.brand + 28, &fn_8000_[0x0003].reg.edx, REGISTER_SIZE);

    DN_Memcpy(result.brand + 32, &fn_8000_[0x0004].reg.eax, REGISTER_SIZE);
    DN_Memcpy(result.brand + 36, &fn_8000_[0x0004].reg.ebx, REGISTER_SIZE);
    DN_Memcpy(result.brand + 40, &fn_8000_[0x0004].reg.ecx, REGISTER_SIZE);
    DN_Memcpy(result.brand + 44, &fn_8000_[0x0004].reg.edx, REGISTER_SIZE);

    DN_Assert(result.brand[sizeof(result.brand) - 1] == 0);
  }

  // NOTE: Query CPU features
  for (DN_USize ext_index = 0; ext_index < DN_CpuFeature_Count; ext_index++) {
    bool available = false;

    // NOTE: Mask bits taken from various manuals
    //   - AMD64 Architecture Programmer's Manual, Volumes 1-5
    //   - https://en.wikipedia.org/wiki/CPUID#Calling_CPUID
    switch (DN_Cast(DN_CpuFeature)           ext_index) {
      case DN_CpuFeature_3DNow:              available = (fn_8000_[0x0001].reg.edx & (1 << 31)); break;
      case DN_CpuFeature_3DNowExt:           available = (fn_8000_[0x0001].reg.edx & (1 << 30)); break;
      case DN_CpuFeature_ABM:                available = (fn_8000_[0x0001].reg.ecx & (1 << 5)); break;
      case DN_CpuFeature_AES:                available = (fn_0000_[0x0001].reg.ecx & (1 << 25)); break;
      case DN_CpuFeature_AVX:                available = (fn_0000_[0x0001].reg.ecx & (1 << 28)); break;
      case DN_CpuFeature_AVX2:               available = (fn_0000_[0x0007].reg.ebx & (1 << 0)); break;
      case DN_CpuFeature_AVX512F:            available = (fn_0000_[0x0007].reg.ebx & (1 << 16)); break;
      case DN_CpuFeature_AVX512DQ:           available = (fn_0000_[0x0007].reg.ebx & (1 << 17)); break;
      case DN_CpuFeature_AVX512IFMA:         available = (fn_0000_[0x0007].reg.ebx & (1 << 21)); break;
      case DN_CpuFeature_AVX512PF:           available = (fn_0000_[0x0007].reg.ebx & (1 << 26)); break;
      case DN_CpuFeature_AVX512ER:           available = (fn_0000_[0x0007].reg.ebx & (1 << 27)); break;
      case DN_CpuFeature_AVX512CD:           available = (fn_0000_[0x0007].reg.ebx & (1 << 28)); break;
      case DN_CpuFeature_AVX512BW:           available = (fn_0000_[0x0007].reg.ebx & (1 << 30)); break;
      case DN_CpuFeature_AVX512VL:           available = (fn_0000_[0x0007].reg.ebx & (1 << 31)); break;
      case DN_CpuFeature_AVX512VBMI:         available = (fn_0000_[0x0007].reg.ecx & (1 << 1)); break;
      case DN_CpuFeature_AVX512VBMI2:        available = (fn_0000_[0x0007].reg.ecx & (1 << 6)); break;
      case DN_CpuFeature_AVX512VNNI:         available = (fn_0000_[0x0007].reg.ecx & (1 << 11)); break;
      case DN_CpuFeature_AVX512BITALG:       available = (fn_0000_[0x0007].reg.ecx & (1 << 12)); break;
      case DN_CpuFeature_AVX512VPOPCNTDQ:    available = (fn_0000_[0x0007].reg.ecx & (1 << 14)); break;
      case DN_CpuFeature_AVX5124VNNIW:       available = (fn_0000_[0x0007].reg.edx & (1 << 2)); break;
      case DN_CpuFeature_AVX5124FMAPS:       available = (fn_0000_[0x0007].reg.edx & (1 << 3)); break;
      case DN_CpuFeature_AVX512VP2INTERSECT: available = (fn_0000_[0x0007].reg.edx & (1 << 8)); break;
      case DN_CpuFeature_AVX512FP16:         available = (fn_0000_[0x0007].reg.edx & (1 << 23)); break;
      case DN_CpuFeature_CLZERO:             available = (fn_8000_[0x0008].reg.ebx & (1 << 0)); break;
      case DN_CpuFeature_CMPXCHG8B:          available = (fn_0000_[0x0001].reg.edx & (1 << 8)); break;
      case DN_CpuFeature_CMPXCHG16B:         available = (fn_0000_[0x0001].reg.ecx & (1 << 13)); break;
      case DN_CpuFeature_F16C:               available = (fn_0000_[0x0001].reg.ecx & (1 << 29)); break;
      case DN_CpuFeature_FMA:                available = (fn_0000_[0x0001].reg.ecx & (1 << 12)); break;
      case DN_CpuFeature_FMA4:               available = (fn_8000_[0x0001].reg.ecx & (1 << 16)); break;
      case DN_CpuFeature_FP128:              available = (fn_8000_[0x001A].reg.eax & (1 << 0)); break;
      case DN_CpuFeature_FP256:              available = (fn_8000_[0x001A].reg.eax & (1 << 2)); break;
      case DN_CpuFeature_FPU:                available = (fn_0000_[0x0001].reg.edx & (1 << 0)); break;
      case DN_CpuFeature_MMX:                available = (fn_0000_[0x0001].reg.edx & (1 << 23)); break;
      case DN_CpuFeature_MONITOR:            available = (fn_0000_[0x0001].reg.ecx & (1 << 3)); break;
      case DN_CpuFeature_MOVBE:              available = (fn_0000_[0x0001].reg.ecx & (1 << 22)); break;
      case DN_CpuFeature_MOVU:               available = (fn_8000_[0x001A].reg.eax & (1 << 1)); break;
      case DN_CpuFeature_MmxExt:             available = (fn_8000_[0x0001].reg.edx & (1 << 22)); break;
      case DN_CpuFeature_PCLMULQDQ:          available = (fn_0000_[0x0001].reg.ecx & (1 << 1)); break;
      case DN_CpuFeature_POPCNT:             available = (fn_0000_[0x0001].reg.ecx & (1 << 23)); break;
      case DN_CpuFeature_RDRAND:             available = (fn_0000_[0x0001].reg.ecx & (1 << 30)); break;
      case DN_CpuFeature_RDSEED:             available = (fn_0000_[0x0007].reg.ebx & (1 << 18)); break;
      case DN_CpuFeature_RDTscP:             available = (fn_8000_[0x0001].reg.edx & (1 << 27)); break;
      case DN_CpuFeature_SHA:                available = (fn_0000_[0x0007].reg.ebx & (1 << 29)); break;
      case DN_CpuFeature_SSE:                available = (fn_0000_[0x0001].reg.edx & (1 << 25)); break;
      case DN_CpuFeature_SSE2:               available = (fn_0000_[0x0001].reg.edx & (1 << 26)); break;
      case DN_CpuFeature_SSE3:               available = (fn_0000_[0x0001].reg.ecx & (1 << 0)); break;
      case DN_CpuFeature_SSE41:              available = (fn_0000_[0x0001].reg.ecx & (1 << 19)); break;
      case DN_CpuFeature_SSE42:              available = (fn_0000_[0x0001].reg.ecx & (1 << 20)); break;
      case DN_CpuFeature_SSE4A:              available = (fn_8000_[0x0001].reg.ecx & (1 << 6)); break;
      case DN_CpuFeature_SSSE3:              available = (fn_0000_[0x0001].reg.ecx & (1 << 9)); break;
      case DN_CpuFeature_Tsc:                available = (fn_0000_[0x0001].reg.edx & (1 << 4)); break;
      case DN_CpuFeature_TscInvariant:       available = (fn_8000_[0x0007].reg.edx & (1 << 8)); break;
      case DN_CpuFeature_VAES:               available = (fn_0000_[0x0007].reg.ecx & (1 << 9)); break;
      case DN_CpuFeature_VPCMULQDQ:          available = (fn_0000_[0x0007].reg.ecx & (1 << 10)); break;
      case DN_CpuFeature_Count:              DN_AssertInvalidCodePath; break;
    }

    if (available)
      DN_CpuSetFeature(&result, DN_Cast(DN_CpuFeature) ext_index);
  }
#endif // DN_SUPPORTS_CPU_ID
  return result;
}

DN_API DN_U64 DN_CpuTscNowFunctionWrapper()
{
  DN_U64 result = DN_CpuTscNow();
  return result;
}

DN_API void DN_TicketMutexBegin(DN_TicketMutex *mutex)
{
  DN_UInt ticket = DN_AtomicAddU32(&mutex->ticket, 1);
  DN_TicketMutexBeginTicket(mutex, ticket);
}

DN_API void DN_TicketMutexEnd(DN_TicketMutex *mutex)
{
  DN_AtomicAddU32(&mutex->serving, 1);
}

DN_API DN_UInt DN_TicketMutexMakeTicket(DN_TicketMutex *mutex)
{
  DN_UInt result = DN_AtomicAddU32(&mutex->ticket, 1);
  return result;
}

DN_API void DN_TicketMutexBeginTicket(DN_TicketMutex const *mutex, DN_UInt ticket)
{
  DN_AssertF(mutex->serving <= ticket,
             "Mutex skipped ticket? Was ticket generated by the correct mutex via MakeTicket? ticket = %u, "
             "mutex->serving = %u",
             ticket,
             mutex->serving);
  while (ticket != mutex->serving) {
    // NOTE: Use spinlock intrinsic
    _mm_pause();
  }
}

DN_API bool DN_TicketMutexCanLock(DN_TicketMutex const *mutex, DN_UInt ticket)
{
  bool result = (ticket == mutex->serving);
  return result;
}

#if defined(DN_COMPILER_MSVC) || defined(DN_COMPILER_CLANG_CL)
  #if !defined(DN_CRT_SECURE_NO_WARNINGS_PREVIOUSLY_DEFINED)
    #undef _CRT_SECURE_NO_WARNINGS
  #endif
#endif

// NOTE: DN_Bit
DN_API void DN_BitUnsetInplace(DN_USize *flags, DN_USize bitfield)
{
  *flags = (*flags & ~bitfield);
}

DN_API void DN_BitSetInplace(DN_USize *flags, DN_USize bitfield)
{
  *flags = (*flags | bitfield);
}

DN_API bool DN_BitIsSet(DN_USize bits, DN_USize bits_to_set)
{
  bool result = DN_Cast(bool)((bits & bits_to_set) == bits_to_set);
  return result;
}

DN_API bool DN_BitIsAny(DN_USize bits, DN_USize bits_to_check)
{
  bool result = DN_Cast(bool)(bits & bits_to_check);
  return result;
}

DN_API bool DN_BitIsNotSet(DN_USize bits, DN_USize bits_to_check)
{
  bool result = !DN_BitIsSet(bits, bits_to_check);
  return result;
}

DN_API DN_I64 DN_SafeAddI64(DN_I64 a, DN_I64 b)
{
  DN_I64 result = a <= INT64_MAX - b ? (a + b) : INT64_MAX;
  return result;
}

DN_API DN_I64 DN_SafeMulI64(DN_I64 a, DN_I64 b)
{
  DN_I64 result = a <= INT64_MAX / b ? (a * b) : INT64_MAX;
  return result;
}

DN_API DN_U64 DN_SafeAddU64(DN_U64 a, DN_U64 b)
{
  DN_U64 result = a <= UINT64_MAX - b ? (a + b) : UINT64_MAX;
  return result;
}

DN_API DN_U64 DN_SafeSubU64(DN_U64 a, DN_U64 b)
{
  DN_U64 result = a >= b ? (a - b) : 0;
  return result;
}

DN_API DN_U64 DN_SafeMulU64(DN_U64 a, DN_U64 b)
{
  DN_U64 result = a <= UINT64_MAX / b ? (a * b) : UINT64_MAX;
  return result;
}

DN_API DN_U32 DN_SafeSubU32(DN_U32 a, DN_U32 b)
{
  DN_U32 result = a >= b ? (a - b) : 0;
  return result;
}

// NOTE: INT*_MAX literals will be promoted to the type of uintmax_t as uintmax_t is the highest
// possible rank (unsigned > signed).
DN_API int DN_SaturateCastUSizeToInt(DN_USize val)
{
  int result = DN_Cast(uintmax_t) val <= INT_MAX ? DN_Cast(int) val : INT_MAX;
  return result;
}

DN_API DN_I8 DN_SaturateCastUSizeToI8(DN_USize val)
{
  DN_I8 result = DN_Cast(uintmax_t) val <= INT8_MAX ? DN_Cast(DN_I8) val : INT8_MAX;
  return result;
}

DN_API DN_I16 DN_SaturateCastUSizeToI16(DN_USize val)
{
  DN_I16 result = DN_Cast(uintmax_t) val <= INT16_MAX ? DN_Cast(DN_I16) val : INT16_MAX;
  return result;
}

DN_API DN_I32 DN_SaturateCastUSizeToI32(DN_USize val)
{
  DN_I32 result = DN_Cast(uintmax_t) val <= INT32_MAX ? DN_Cast(DN_I32) val : INT32_MAX;
  return result;
}

DN_API DN_I64 DN_SaturateCastUSizeToI64(DN_USize val)
{
  DN_I64 result = DN_Cast(uintmax_t) val <= INT64_MAX ? DN_Cast(DN_I64) val : INT64_MAX;
  return result;
}

// NOTE: Both operands are unsigned and the lowest rank operand will be promoted to
// match the highest rank operand.
DN_API DN_U8 DN_SaturateCastUSizeToU8(DN_USize val)
{
  DN_U8 result = val <= UINT8_MAX ? DN_Cast(DN_U8) val : UINT8_MAX;
  return result;
}

DN_API DN_U16 DN_SaturateCastUSizeToU16(DN_USize val)
{
  DN_U16 result = val <= UINT16_MAX ? DN_Cast(DN_U16) val : UINT16_MAX;
  return result;
}

DN_API DN_U32 DN_SaturateCastUSizeToU32(DN_USize val)
{
  DN_U32 result = val <= UINT32_MAX ? DN_Cast(DN_U32) val : UINT32_MAX;
  return result;
}

DN_API DN_U64 DN_SaturateCastUSizeToU64(DN_USize val)
{
  DN_U64 result = DN_Cast(DN_U64) val <= UINT64_MAX ? DN_Cast(DN_U64) val : UINT64_MAX;
  return result;
}

// NOTE: DN_SaturateCastU64To*
DN_API int DN_SaturateCastU64ToInt(DN_U64 val)
{
  int result = val <= INT_MAX ? DN_Cast(int) val : INT_MAX;
  return result;
}

DN_API DN_I8 DN_SaturateCastU64ToI8(DN_U64 val)
{
  DN_I8 result = val <= INT8_MAX ? DN_Cast(DN_I8) val : INT8_MAX;
  return result;
}

DN_API DN_I16 DN_SaturateCastU64ToI16(DN_U64 val)
{
  DN_I16 result = val <= INT16_MAX ? DN_Cast(DN_I16) val : INT16_MAX;
  return result;
}

DN_API DN_I32 DN_SaturateCastU64ToI32(DN_U64 val)
{
  DN_I32 result = val <= INT32_MAX ? DN_Cast(DN_I32) val : INT32_MAX;
  return result;
}

DN_API DN_I64 DN_SaturateCastU64ToI64(DN_U64 val)
{
  DN_I64 result = val <= INT64_MAX ? DN_Cast(DN_I64) val : INT64_MAX;
  return result;
}

// NOTE: Both operands are unsigned and the lowest rank operand will be promoted to match the
// highest rank operand.
DN_API DN_UInt DN_SaturateCastU64ToUInt(DN_U64 val)
{
  DN_UInt result = val <= UINT8_MAX ? DN_Cast(DN_UInt) val : UINT_MAX;
  return result;
}

DN_API DN_U8 DN_SaturateCastU64ToU8(DN_U64 val)
{
  DN_U8 result = val <= UINT8_MAX ? DN_Cast(DN_U8) val : UINT8_MAX;
  return result;
}

DN_API DN_U16 DN_SaturateCastU64ToU16(DN_U64 val)
{
  DN_U16 result = val <= UINT16_MAX ? DN_Cast(DN_U16) val : UINT16_MAX;
  return result;
}

DN_API DN_U32 DN_SaturateCastU64ToU32(DN_U64 val)
{
  DN_U32 result = val <= UINT32_MAX ? DN_Cast(DN_U32) val : UINT32_MAX;
  return result;
}

// NOTE: Both operands are signed so the lowest rank operand will be promoted to match the highest
// rank operand.
DN_API int DN_SaturateCastISizeToInt(DN_ISize val)
{
  DN_Assert(val >= INT_MIN && val <= INT_MAX);
  int result = DN_Cast(int) DN_Clamp(val, INT_MIN, INT_MAX);
  return result;
}

DN_API DN_I8 DN_SaturateCastISizeToI8(DN_ISize val)
{
  DN_Assert(val >= INT8_MIN && val <= INT8_MAX);
  DN_I8 result = DN_Cast(DN_I8) DN_Clamp(val, INT8_MIN, INT8_MAX);
  return result;
}

DN_API DN_I16 DN_SaturateCastISizeToI16(DN_ISize val)
{
  DN_Assert(val >= INT16_MIN && val <= INT16_MAX);
  DN_I16 result = DN_Cast(DN_I16) DN_Clamp(val, INT16_MIN, INT16_MAX);
  return result;
}

DN_API DN_I32 DN_SaturateCastISizeToI32(DN_ISize val)
{
  DN_Assert(val >= INT32_MIN && val <= INT32_MAX);
  DN_I32 result = DN_Cast(DN_I32) DN_Clamp(val, INT32_MIN, INT32_MAX);
  return result;
}

DN_API DN_I64 DN_SaturateCastISizeToI64(DN_ISize val)
{
  DN_Assert(DN_Cast(DN_I64) val >= INT64_MIN && DN_Cast(DN_I64) val <= INT64_MAX);
  DN_I64 result = DN_Cast(DN_I64) DN_Clamp(DN_Cast(DN_I64) val, INT64_MIN, INT64_MAX);
  return result;
}

// NOTE: If the value is a negative integer, we clamp to 0. Otherwise, we know that the value is
// >=0, we can upcast safely to bounds check against the maximum allowed value.
DN_API DN_UInt DN_SaturateCastISizeToUInt(DN_ISize val)
{
  DN_UInt result = 0;
  if (val >= DN_Cast(DN_ISize)0) {
    if (DN_Cast(uintmax_t) val <= UINT_MAX)
      result = DN_Cast(DN_UInt) val;
    else
      result = UINT_MAX;
  }
  return result;
}

DN_API DN_U8 DN_SaturateCastISizeToU8(DN_ISize val)
{
  DN_U8 result = 0;
  if (val >= DN_Cast(DN_ISize) 0) {
    if (DN_Cast(uintmax_t) val <= UINT8_MAX)
      result = DN_Cast(DN_U8) val;
    else
      result = UINT8_MAX;
  }
  return result;
}

DN_API DN_U16 DN_SaturateCastISizeToU16(DN_ISize val)
{
  DN_U16 result = 0;
  if (val >= DN_Cast(DN_ISize) 0) {
    if (DN_Cast(uintmax_t) val <= UINT16_MAX)
      result = DN_Cast(DN_U16) val;
    else
      result = UINT16_MAX;
  }
  return result;
}

DN_API DN_U32 DN_SaturateCastISizeToU32(DN_ISize val)
{
  DN_U32 result = 0;
  if (val >= DN_Cast(DN_ISize) 0) {
    if (DN_Cast(uintmax_t) val <= UINT32_MAX)
      result = DN_Cast(DN_U32) val;
    else
      result = UINT32_MAX;
  }
  return result;
}

DN_API DN_U64 DN_SaturateCastISizeToU64(DN_ISize val)
{
  DN_U64 result = 0;
  if (val >= DN_Cast(DN_ISize) 0) {
    if (DN_Cast(uintmax_t) val <= UINT64_MAX)
      result = DN_Cast(DN_U64) val;
    else
      result = UINT64_MAX;
  }
  return result;
}

// NOTE: Both operands are signed so the lowest rank operand will be promoted to match the highest
// rank operand.
DN_API DN_ISize DN_SaturateCastI64ToISize(DN_I64 val)
{
  DN_ISize result = DN_Cast(DN_I64) DN_Clamp(val, DN_ISIZE_MIN, DN_ISIZE_MAX);
  return result;
}

DN_API DN_I8 DN_SaturateCastI64ToI8(DN_I64 val)
{
  DN_I8 result = DN_Cast(DN_I8) DN_Clamp(val, INT8_MIN, INT8_MAX);
  return result;
}

DN_API DN_I16 DN_SaturateCastI64ToI16(DN_I64 val)
{
  DN_I16 result = DN_Cast(DN_I16) DN_Clamp(val, INT16_MIN, INT16_MAX);
  return result;
}

DN_API DN_I32 DN_SaturateCastI64ToI32(DN_I64 val)
{
  DN_I32 result = DN_Cast(DN_I32) DN_Clamp(val, INT32_MIN, INT32_MAX);
  return result;
}

DN_API DN_UInt DN_SaturateCastI64ToUInt(DN_I64 val)
{
  DN_UInt result = 0;
  if (val >= DN_Cast(DN_I64) 0) {
    if (DN_Cast(uintmax_t) val <= UINT_MAX)
      result = DN_Cast(DN_UInt) val;
    else
      result = UINT_MAX;
  }
  return result;
}

DN_API DN_USize DN_SaturateCastI64ToUSize(DN_I64 val)
{
  DN_USize result = 0;
  if (val >= DN_Cast(DN_I64) 0) {
    if (DN_Cast(uintmax_t) val <= DN_USIZE_MAX)
      result = DN_Cast(DN_USize) val;
    else
      result = DN_USIZE_MAX;
  }
  return result;
}

DN_API DN_U8 DN_SaturateCastI64ToU8(DN_I64 val)
{
  DN_U8 result = 0;
  if (val >= DN_Cast(DN_I64) 0) {
    if (DN_Cast(uintmax_t) val <= UINT8_MAX)
      result = DN_Cast(DN_U8) val;
    else
      result = UINT8_MAX;
  }
  return result;
}

DN_API DN_U16 DN_SaturateCastI64ToU16(DN_I64 val)
{
  DN_U16 result = 0;
  if (val >= DN_Cast(DN_I64) 0) {
    if (DN_Cast(uintmax_t) val <= UINT16_MAX)
      result = DN_Cast(DN_U16) val;
    else
      result = UINT16_MAX;
  }
  return result;
}

DN_API DN_U32 DN_SaturateCastI64ToU32(DN_I64 val)
{
  DN_U32 result = 0;
  if (val >= DN_Cast(DN_I64) 0) {
    if (DN_Cast(uintmax_t) val <= UINT32_MAX)
      result = DN_Cast(DN_U32) val;
    else
      result = UINT32_MAX;
  }
  return result;
}

DN_API DN_U64 DN_SaturateCastI64ToU64(DN_I64 val)
{
  DN_U64 result = 0;
  if (val >= DN_Cast(DN_I64) 0) {
    if (DN_Cast(uintmax_t) val <= UINT64_MAX)
      result = DN_Cast(DN_U64) val;
    else
      result = UINT64_MAX;
  }
  return result;
}

DN_API DN_I8 DN_SaturateCastIntToI8(int val)
{
  DN_I8 result = DN_Cast(DN_I8) DN_Clamp(val, INT8_MIN, INT8_MAX);
  return result;
}

DN_API DN_I16 DN_SaturateCastIntToI16(int val)
{
  DN_I16 result = DN_Cast(DN_I16) DN_Clamp(val, INT16_MIN, INT16_MAX);
  return result;
}

DN_API DN_U8 DN_SaturateCastIntToU8(int val)
{
  DN_U8 result = 0;
  if (val >= DN_Cast(DN_ISize) 0) {
    if (DN_Cast(uintmax_t) val <= UINT8_MAX)
      result = DN_Cast(DN_U8) val;
    else
      result = UINT8_MAX;
  }
  return result;
}

DN_API DN_U16 DN_SaturateCastIntToU16(int val)
{
  DN_U16 result = 0;
  if (val >= DN_Cast(DN_ISize) 0) {
    if (DN_Cast(uintmax_t) val <= UINT16_MAX)
      result = DN_Cast(DN_U16) val;
    else
      result = UINT16_MAX;
  }
  return result;
}

DN_API DN_U32 DN_SaturateCastIntToU32(int val)
{
  DN_StaticAssert(sizeof(val) <= sizeof(DN_U32)); // Sanity check to allow simplifying of casting
  DN_U32 result = 0;
  if (val >= 0)
    result = DN_Cast(DN_U32) val;
  return result;
}

DN_API DN_U64 DN_SaturateCastIntToU64(int val)
{
  DN_StaticAssert(sizeof(val) <= sizeof(DN_U64)); // Sanity check to allow simplifying of casting
  DN_U64 result = 0;
  if (val >= 0)
    result = DN_Cast(DN_U64) val;
  return result;
}

// NOTE: DN_Asan
DN_StaticAssert(DN_IsPowerOfTwoAligned(DN_ASAN_POISON_GUARD_SIZE, DN_ASAN_POISON_ALIGNMENT)); // ASAN poison guard size must be a power-of-two and aligned to ASAN's alignment requirement (8 bytes)
DN_API void DN_ASanPoisonMemoryRegion(void const volatile *ptr, DN_USize size)
{
  if (!ptr || !size)
    return;

#if DN_HAS_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
  DN_AssertF(DN_IsPowerOfTwoAligned(ptr, 8),
             "Poisoning requires the pointer to be aligned on an 8 byte boundary");

  __asan_poison_memory_region(ptr, size);
  if (DN_ASAN_VET_POISON) {
    DN_AssertAlways(__asan_address_is_poisoned(ptr));
    DN_AssertAlways(__asan_address_is_poisoned((char *)ptr + (size - 1)));
  }
#else
  (void)ptr;
  (void)size;
#endif
}

DN_API void DN_ASanUnpoisonMemoryRegion(void const volatile *ptr, DN_USize size)
{
  if (!ptr || !size)
    return;

#if DN_HAS_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
  __asan_unpoison_memory_region(ptr, size);
  if (DN_ASAN_VET_POISON)
    DN_AssertAlways(__asan_region_is_poisoned((void *)ptr, size) == 0);
#else
  (void)ptr;
  (void)size;
#endif
}

DN_API DN_F32 DN_EpsilonClampF32(DN_F32 value, DN_F32 target, DN_F32 epsilon)
{
  DN_F32 delta  = DN_Abs(target - value);
  DN_F32 result = (delta < epsilon) ? target : value;
  return result;
}

static DN_MemBlock *DN_MemBlockFromHeap_(DN_U64 reserve, DN_U64 commit, DN_Heap heap, DN_CallSite call_site)
{
  DN_MemBlock *result = NULL;
  switch (heap.type) {
    case DN_HeapType_Nil:
      break;

    case DN_HeapType_Basic: {
      DN_USize real_reserve = reserve;
      if (reserve == 0)
        real_reserve = DN_ARENA_RESERVE_SIZE;

      DN_AssertF(real_reserve > DN_ARENA_HEADER_SIZE, "%I64u > %I64u", real_reserve, DN_ARENA_HEADER_SIZE);
      result = DN_Cast(DN_MemBlock *) DN_HeapAllocCallSite(&heap, real_reserve, real_reserve, DN_HeapAllocFlag_Nil, call_site);
      if (!result)
        return result;

      result->used    = DN_ARENA_HEADER_SIZE;
      result->commit  = real_reserve;
      result->reserve = real_reserve;
    } break;

    case DN_HeapType_Virtual: {
      DN_AssertF(heap.virtual_page_size,
                 "Page size must be set to a non-zero, power of two value. Virtual memory "
                 "functions are usually initialised by values obtained during initialisation, has "
                 "DN_Init() been called yet?");
      DN_Assert(DN_IsPowerOfTwo(heap.virtual_page_size));

      DN_USize const page_size    = heap.virtual_page_size;
      DN_U64         real_reserve = reserve ? reserve : DN_ARENA_RESERVE_SIZE;
      DN_U64         real_commit  = commit ? commit   : DN_ARENA_COMMIT_SIZE;
      real_reserve                = DN_AlignUpPowerOfTwo(real_reserve, page_size);
      real_commit                 = DN_Min(DN_AlignUpPowerOfTwo(real_commit, page_size), real_reserve);
      DN_AssertF(DN_ARENA_HEADER_SIZE < real_commit && real_commit <= real_reserve, "%zu < %I64u <= %I64u", DN_ARENA_HEADER_SIZE, real_commit, real_reserve);

      result = DN_Cast(DN_MemBlock *) DN_HeapAllocCallSite(&heap, real_reserve, real_commit, DN_HeapAllocFlag_Nil, call_site);
      if (result) {
        result->used    = DN_ARENA_HEADER_SIZE;
        result->commit  = real_commit;
        result->reserve = real_reserve;
      }
    } break;
  }

  return result;
}

static bool DN_ArenaHasPoison_(DN_MemListFlags flags)
{
  DN_MSVC_WARNING_PUSH
  DN_MSVC_WARNING_DISABLE(6237) // warning C6237: (<zero> && <expression>) is always zero.  <expression> is never evaluated and might have side effects.
  bool result = DN_ASAN_POISON && DN_BitIsNotSet(flags, DN_MemListFlags_NoPoison);
  DN_MSVC_WARNING_POP
  return result;
}

static DN_MemBlock *DN_MemBlockFromHeapFlags_(DN_U64 reserve, DN_U64 commit, DN_MemListFlags flags, DN_Heap heap, DN_CallSite call_site)
{
  DN_MemBlock *result = DN_MemBlockFromHeap_(reserve, commit, heap, call_site);
  if (result && DN_ArenaHasPoison_(flags)) {
    char *poison         = DN_Cast(char *)result + result->used;
    DN_USize poison_size = result->commit - result->used;
    DN_ASanPoisonMemoryRegion(poison, poison_size);
  }
  return result;
}

static void DN_MemListOnNewBlock_(DN_MemList *mem, DN_MemBlock const *block)
{
  DN_Assert(mem);
  if (block) {
    mem->stats.info.used    += block->used;
    mem->stats.info.commit  += block->commit;
    mem->stats.info.reserve += block->reserve;
    mem->stats.info.blocks  += 1;

    mem->stats.hwm.used    = DN_Max(mem->stats.hwm.used,    mem->stats.info.used);
    mem->stats.hwm.commit  = DN_Max(mem->stats.hwm.commit,  mem->stats.info.commit);
    mem->stats.hwm.reserve = DN_Max(mem->stats.hwm.reserve, mem->stats.info.reserve);
    mem->stats.hwm.blocks  = DN_Max(mem->stats.hwm.blocks,  mem->stats.info.blocks);

    DN_GlobalMemStats *stats = DN_GlobalMemStatsActive_();
    DN_AtomicAddU64(&stats->mem_list_used_bytes,    block->used);
    DN_AtomicAddU64(&stats->mem_list_commit_bytes,  block->commit);
    DN_AtomicAddU64(&stats->mem_list_reserve_bytes, block->reserve);
    if (block->prev) {
      DN_U64 wasted = block->prev->reserve - block->prev->used;
      if (wasted)
        DN_AtomicAddU64(&stats->mem_list_wasted_bytes, wasted);
    }
  }
}

DN_API DN_Str8 DN_ArgvPeek(DN_ArgvIterator *it, DN_USize offset)
{
  DN_Assert(it->init);
  DN_Str8 result = DN_Str8FromCStr8((it->arg_index + offset) < it->argc ? it->argv[(it->arg_index + offset)] : NULL);
  return result;
}

DN_API void DN_ArgvEat(DN_ArgvIterator *it, int count)
{
  it->arg_index += count;
  it->arg_index = DN_Min(it->arg_index, it->argc);
}

DN_API bool DN_ArgvIterate(DN_ArgvIterator *it, int argc, char **argv)
{
  if (it->init) {
    DN_ArgvEat(it, 1);
  } else {
    it->argv = argv;
    it->argc = argc;
    it->init = true;
  }

  // NOTE: Extract string and increment iterator
  it->arg     = DN_ArgvPeek(it, 0);
  bool result = it->arg_index < it->argc;
  return result;
}

DN_API DN_MemStats DN_MemStatsSum(DN_MemStats lhs, DN_MemStats rhs)
{
  DN_MemStats array[] = {lhs, rhs};
  DN_MemStats result  = DN_MemStatsSumArray(array, DN_ArrayCountU(array));
  return result;
}

DN_API DN_MemStats DN_MemStatsSumArray(DN_MemStats const *array, DN_USize count)
{
  DN_MemStats result = DN_ZeroInit;
  for (DN_ForItSize(it, DN_MemStats const, array, count)) {
    DN_MemStats stats    = *it.data;
    result.info.used    += stats.info.used;
    result.info.commit  += stats.info.commit;
    result.info.reserve += stats.info.reserve;
    result.info.blocks  += stats.info.blocks;

    result.hwm.used      = DN_Max(result.hwm.used, result.info.used);
    result.hwm.commit    = DN_Max(result.hwm.commit, result.info.commit);
    result.hwm.reserve   = DN_Max(result.hwm.reserve, result.info.reserve);
    result.hwm.blocks    = DN_Max(result.hwm.blocks, result.info.blocks);
  }
  return result;
}

DN_API DN_Heap DN_HeapInitBasic(DN_HeapBasicAllocFunc *basic_alloc, DN_HeapBasicDeallocFunc *basic_dealloc)
{
  DN_Heap result       = DN_ZeroInit;
  result.type          = DN_HeapType_Basic;
  result.basic_alloc   = basic_alloc;
  result.basic_dealloc = basic_dealloc;
  return result;
}

DN_API DN_Heap DN_HeapInitVirtual(DN_U32 page_size, DN_HeapVirtualReserveFunc *virtual_reserve, DN_HeapVirtualCommitFunc *virtual_commit, DN_HeapVirtualReleaseFunc *virtual_release)
{
  DN_Heap result           = DN_ZeroInit;
  result.type              = DN_HeapType_Virtual;
  result.virtual_page_size = page_size;
  result.virtual_reserve   = virtual_reserve;
  result.virtual_commit    = virtual_commit;
  result.virtual_release   = virtual_release;
  return result;
}

DN_API void *DN_HeapAllocCallSite(DN_Heap *heap, DN_USize reserve, DN_USize commit, DN_HeapAllocFlag flags, DN_CallSite call_site)
{
  void *result = NULL;
  if (heap) {
    switch (heap->type) {
      case DN_HeapType_Nil:
        break;

      case DN_HeapType_Basic: {
        result = heap->basic_alloc(reserve);
      } break;
      case DN_HeapType_Virtual: {
        DN_MemCommit mem_commit = reserve == commit ? DN_MemCommit_Yes : DN_MemCommit_No;
        result                  = DN_Cast(DN_MemBlock *) heap->virtual_reserve(reserve, mem_commit, DN_MemPage_ReadWrite);
        if (result) {
          bool commit_success = true;
          if (mem_commit == DN_MemCommit_No && commit > 0) {
            // NOTE: If mem-commit is yes, then the entire block of memory that was reserved is
            // committed in the same syscall as the allocation itself as an optimisation. If
            // mem-commit is no, which is this branch, then we commit just the range that the user
            // requested in `commit`.
            commit_success = heap->virtual_commit(result, commit, DN_MemPage_ReadWrite);
          }

          if (!commit_success) {
            heap->virtual_release(result, reserve, /*commit=*/ 0);
            result = NULL;
          }
        }
      } break;
    }
  }

  if (result) {
    heap->bytes_alloc       += reserve;
    heap->bytes_alloc_total += reserve;
    DN_Core *dn              = g_dn_globals.dn;
    if (dn && DN_GlobalMemDebuggerEnabled() && DN_BitIsNotSet(flags, DN_HeapAllocFlag_MemDebuggerExcludePtr) && DN_BitIsNotSet(heap->flags, DN_HeapFlags_ExcludeFromMemDebugger)) {
      (void)call_site;
      bool ptr_can_leak = flags & DN_HeapAllocFlag_MemDebuggerCanLeakPtr || heap->flags & DN_HeapFlags_MemDebuggerCanLeakPtr;
      DN_GlobalMemDebuggerAlloc(&dn->global_mem_debugger, result, reserve, commit, ptr_can_leak, call_site);
    }
  }
  return result;
}

static void DN_HeapDeallocSized_(DN_Heap *heap, void *ptr, DN_USize reserve, DN_USize commit)
{
  if (!heap)
    return;
  if (!ptr) {
    DN_Assert(reserve == 0);
    return;
  }

  heap->bytes_alloc -= reserve;
  heap->bytes_freed += reserve;

  if (DN_GlobalMemDebuggerEnabled() && DN_BitIsNotSet(heap->flags, DN_HeapFlags_ExcludeFromMemDebugger)) {
    DN_Core *dn = g_dn_globals.dn;
    if (dn)
      DN_GlobalMemDebuggerDealloc(&dn->global_mem_debugger, ptr);
  }

  if (heap->type == DN_HeapType_Basic)
    heap->basic_dealloc(ptr, reserve);
  else
    heap->virtual_release(ptr, reserve, commit);
}

DN_API void DN_HeapDealloc(DN_Heap *heap, void *ptr, DN_USize size)
{
  DN_HeapDeallocSized_(heap, ptr, size, size);
}

DN_API DN_MemList* DN_MemListFromBufferCallSite(void *buffer, DN_USize size, DN_MemListFlags flags, DN_CallSite call_site)
{
  DN_Assert(buffer);
  DN_AssertF(DN_ARENA_HEADER_SIZE < size, "Buffer (%zu bytes) too small, need atleast %zu bytes to store arena metadata", size, DN_ARENA_HEADER_SIZE);
  DN_AssertF(DN_IsPowerOfTwo(size), "Buffer (%zu bytes) must be a power-of-two", size);

  // NOTE: Init block
  DN_MemBlock *block = DN_Cast(DN_MemBlock *) buffer;
  block->prev          = NULL;
  block->commit        = size;
  block->reserve       = size;
  block->used          = DN_ARENA_HEADER_SIZE;
  block->reserve_sum   = 0;
  if (block && DN_ArenaHasPoison_(flags))
    DN_ASanPoisonMemoryRegion(DN_Cast(char *) block + DN_ARENA_HEADER_SIZE, block->commit - DN_ARENA_HEADER_SIZE);

  // NOTE: The memory list lives in the block header, immediately after the block
  DN_MemList *mem = DN_Cast(DN_MemList *) (DN_Cast(char *) block + DN_MEM_LIST_OFFSET);
  *mem            = DN_Literal(DN_MemList)DN_ZeroInit;
  mem->flags      = flags | DN_MemListFlags_NoGrow | DN_MemListFlags_UserBuffer;
  mem->curr       = block;
  mem->label      = call_site.name;
  DN_MemListOnNewBlock_(mem, block);
  DN_GlobalMemListRegister_(mem);
  return mem;
}

DN_API DN_MemList* DN_MemListFromHeapCallSite(DN_U64 reserve, DN_U64 commit, DN_MemListFlags flags, DN_Heap heap, DN_CallSite call_site)
{
  DN_MemBlock *block = DN_MemBlockFromHeapFlags_(reserve, commit, flags, heap, call_site);
  if (!block)
    return NULL;
  block->prev = NULL;

  // NOTE: The memory list lives in the block header, immediately after the block
  DN_MemList *mem = DN_Cast(DN_MemList *) (DN_Cast(char *) block + DN_MEM_LIST_OFFSET);
  *mem            = DN_Literal(DN_MemList)DN_ZeroInit;
  mem->heap       = heap;
  mem->flags      = flags | DN_MemListFlags_Heap;
  mem->curr       = block;
  mem->label      = call_site.name;
  DN_MemListOnNewBlock_(mem, block);
  DN_GlobalMemListRegister_(mem);
  return mem;
}

static void DN_MemBlockDeinit_(DN_MemList *mem, DN_MemBlock *block)
{
  if (DN_ArenaHasPoison_(mem->flags))
    DN_ASanUnpoisonMemoryRegion(block, block->commit);
  // NOTE: The DN_MemBlock stays at the allocation base (the memory list is stored in the header
  // after it), so the block pointer can be freed directly.
  if (mem->flags & DN_MemListFlags_Heap)
    DN_HeapDeallocSized_(&mem->heap, block, block->reserve, block->commit);
}

DN_API void DN_MemListDeinit(DN_MemList *mem)
{
  if (!mem)
    return;

  DN_GlobalMemListUnregister_(mem);

  // NOTE: The memory list is embedded in the first block's header (see DN_MEM_LIST_OFFSET), so it
  // must not be zeroed after the blocks have been freed.
  bool mem_in_block_header = false;
  for (DN_MemBlock *block = mem->curr; block && !mem_in_block_header; block = block->prev) {
    char *begin = (char *)block;
    char *end   = begin + DN_ARENA_HEADER_SIZE;
    char *ptr   = (char *)mem;
    mem_in_block_header = ptr >= begin && ptr < end;
  }
  if (!mem_in_block_header)
    mem_in_block_header = DN_MemListOwnsPtr(mem, mem);

  for (DN_MemBlock *block = mem->curr; block;) {
    DN_MemBlock *block_to_free = block;
    block                      = block->prev;
    DN_MemBlockDeinit_(mem, block_to_free);
  }
  if (!mem_in_block_header)
    *mem = DN_Literal(DN_MemList)DN_ZeroInit;
}

DN_API bool DN_MemListCommitTo(DN_MemList *mem, DN_U64 pos)
{
  if (!mem || !mem->curr)
    return false;

  // NOTE: Early out if the position to commit to is already committed
  DN_MemBlock *curr = mem->curr;
  if (pos <= curr->commit)
    return true;

  // NOTE: Sanity check position is within the bounds of the memory block
  DN_U64 real_pos = pos;
  if (pos > curr->reserve) {
    DN_Assert(pos <= curr->reserve);
    real_pos = curr->reserve;
  }

  // NOTE: Do the commit
  DN_Assert(mem->heap.virtual_page_size);
  DN_USize end_commit  = DN_AlignUpPowerOfTwo(real_pos, mem->heap.virtual_page_size);
  DN_USize commit_size = end_commit - curr->commit;
  char    *commit_ptr  = DN_Cast(char *) curr + curr->commit;
  if (!mem->heap.virtual_commit(commit_ptr, commit_size, DN_MemPage_ReadWrite))
    return false;

  if (DN_ArenaHasPoison_(mem->flags))
    DN_ASanPoisonMemoryRegion(commit_ptr, commit_size);

  curr->commit              = end_commit;
  mem->stats.info.commit   += commit_size;
  mem->stats.hwm.commit     = DN_Max(mem->stats.hwm.commit, mem->stats.info.commit);
  DN_GlobalMemDebuggerCommitUpdate_(mem, curr, commit_size);
  return true;
}

DN_API bool DN_MemListCommit(DN_MemList *mem, DN_U64 size)
{
  if (!mem || !mem->curr)
    return false;
  DN_U64 pos    = DN_Min(mem->curr->reserve, mem->curr->commit + size);
  bool   result = DN_MemListCommitTo(mem, pos);
  return result;
}

DN_API bool DN_MemListGrowCallSite(DN_MemList *mem, DN_U64 reserve, DN_U64 commit, DN_CallSite call_site)
{
  if (mem->flags & (DN_MemListFlags_NoGrow | DN_MemListFlags_UserBuffer))
    return false;

  bool result            = false;
  DN_MemBlock *new_block = DN_MemBlockFromHeapFlags_(reserve, commit, mem->flags, mem->heap, call_site);
  if (new_block) {
    result                 = true;
    new_block->prev        = mem->curr;
    mem->curr              = new_block;
    new_block->reserve_sum = new_block->prev->reserve_sum + new_block->prev->reserve;
    DN_MemListOnNewBlock_(mem, mem->curr);
  }
  return result;
}

DN_API void *DN_MemListAllocCallSite(DN_MemList *mem, DN_U64 size, DN_U8 align, DN_ZMem z_mem, DN_CallSite call_site)
{
  if (!mem)
    return NULL;

  if (!mem->curr) {
    mem->curr = DN_MemBlockFromHeapFlags_(DN_ARENA_RESERVE_SIZE, DN_ARENA_COMMIT_SIZE, mem->flags, mem->heap, call_site);
    if (mem->curr)
      mem->curr->prev = NULL;
    DN_MemListOnNewBlock_(mem, mem->curr);
  }

  if (!mem->curr)
    return NULL;

  try_alloc_again:
  DN_MemBlock *curr       = mem->curr;
  bool         poison     = DN_ArenaHasPoison_(mem->flags);
  DN_U8        real_align = poison ? DN_Max(align, DN_ASAN_POISON_ALIGNMENT) : align;
  DN_U64       offset_pos = DN_AlignUpPowerOfTwo(curr->used, real_align) + (poison ? DN_ASAN_POISON_GUARD_SIZE : 0);
  if (!DN_VerifyWarningF(size <= (UINT64_MAX - offset_pos),
                         "DN_MemList allocation size overflow: size=%llu offset=%llu",
                         (unsigned long long)size,
                         (unsigned long long)offset_pos))
    return NULL;
  DN_U64       end_pos    = offset_pos + size;
  DN_U64       alloc_size = end_pos - curr->used;

  if (end_pos > curr->reserve) {
    if (mem->flags & (DN_MemListFlags_NoGrow | DN_MemListFlags_UserBuffer))
      return NULL;
    if (!DN_VerifyWarningF(alloc_size <= (UINT64_MAX - DN_ARENA_HEADER_SIZE), "DN_MemList block growth size overflow: alloc_size=%llu", (unsigned long long)alloc_size))
      return NULL;
    DN_USize new_reserve = DN_Max(DN_ARENA_HEADER_SIZE + alloc_size, DN_ARENA_RESERVE_SIZE);
    DN_USize new_commit  = DN_Max(DN_ARENA_HEADER_SIZE + alloc_size, DN_ARENA_COMMIT_SIZE);
    if (!DN_MemListGrowCallSite(mem, new_reserve, new_commit, call_site))
      return NULL;
    goto try_alloc_again;
  }

  if (end_pos > curr->commit) {
    DN_Assert(mem->heap.virtual_page_size);
    DN_Assert(mem->heap.type == DN_HeapType_Virtual);
    DN_Assert((mem->flags & DN_MemListFlags_UserBuffer) == 0);
    DN_USize end_commit  = DN_AlignUpPowerOfTwo(end_pos, mem->heap.virtual_page_size);
    DN_USize commit_size = end_commit - curr->commit;
    char    *commit_ptr  = DN_Cast(char *) curr + curr->commit;
    if (!mem->heap.virtual_commit(commit_ptr, commit_size, DN_MemPage_ReadWrite))
      return NULL;
    if (poison && DN_BitIsNotSet(mem->flags, DN_MemListFlags_SimAlloc))
      DN_ASanPoisonMemoryRegion(commit_ptr, commit_size);
    curr->commit              = end_commit;
    mem->stats.info.commit   += commit_size;
    mem->stats.hwm.commit     = DN_Max(mem->stats.hwm.commit, mem->stats.info.commit);
    DN_GlobalMemDebuggerCommitUpdate_(mem, curr, commit_size);
  }

  void *result          = DN_Cast(char *) curr + offset_pos;
  curr->used           += alloc_size;
  mem->stats.info.used += alloc_size;
  mem->stats.hwm.used   = DN_Max(mem->stats.hwm.used, mem->stats.info.used);
  DN_GlobalMemListAllocTrack_(mem, result, size, alloc_size, call_site);

  if (poison && DN_BitIsNotSet(mem->flags, DN_MemListFlags_SimAlloc))
    DN_ASanUnpoisonMemoryRegion(result, size);

  if (z_mem == DN_ZMem_Yes && DN_BitIsNotSet(mem->flags, DN_MemListFlags_SimAlloc))
    DN_Memset(result, 0, size);

  DN_Assert(mem->stats.hwm.used    >= mem->stats.info.used);
  DN_Assert(mem->stats.hwm.commit  >= mem->stats.info.commit);
  DN_Assert(mem->stats.hwm.reserve >= mem->stats.info.reserve);
  DN_Assert(mem->stats.hwm.blocks  >= mem->stats.info.blocks);
  return result;
}

DN_API void *DN_MemListAllocContiguousCallSite(DN_MemList *mem, DN_U64 size, DN_U8 align, DN_ZMem z_mem, DN_CallSite call_site)
{
  DN_MemListFlags prev_flags = mem->flags;
  mem->flags |= (DN_MemListFlags_NoGrow | DN_MemListFlags_NoPoison);
  void *memory = DN_MemListAllocCallSite(mem, size, align, z_mem, call_site);
  mem->flags = prev_flags;
  return memory;
}

DN_API void *DN_MemListCopyCallSite(DN_MemList *mem, void const *data, DN_U64 size, DN_U8 align, DN_CallSite call_site)
{
  if (!mem || !data || size == 0)
    return NULL;
  void *result = DN_MemListAllocCallSite(mem, size, align, DN_ZMem_No, call_site);
  if (result)
    DN_Memcpy(result, data, size);
  return result;
}

DN_API void DN_MemListPopTo(DN_MemList *mem, DN_U64 init_used)
{
  if (!mem || !mem->curr)
    return;

  DN_MemListInfo old_info   = mem->stats.info;
  DN_U64         old_wasted = DN_MemListWasted_(mem);

  // NOTE: Free any memory blocks until we get back to the starting block. The floor is always the
  // header: the DN_MemList itself lives inside the block header (see DN_MEM_LIST_OFFSET) so it is
  // never scrubbed by a reset.
  DN_U64       used = DN_Max(DN_ARENA_HEADER_SIZE, init_used);
  DN_MemBlock *curr = mem->curr;
  while (curr->reserve_sum >= used) {
    DN_MemBlock *block_to_free = curr;
    mem->stats.info.used    -= block_to_free->used;
    mem->stats.info.commit  -= block_to_free->commit;
    mem->stats.info.reserve -= block_to_free->reserve;
    mem->stats.info.blocks  -= 1;
    if (mem->flags & DN_MemListFlags_UserBuffer)
      break;
    curr = curr->prev;
    DN_MemBlockDeinit_(mem, block_to_free);
  }

  // NOTE: Revert the memory block we returned to
  DN_U64 old_used = curr->used;
  mem->curr       = curr;

  // NOTE: Undo the used amount on the cumulative used count in the stats. This reverts the used
  // number to how much memory has been used, not including this block.
  mem->stats.info.used -= old_used;

  // NOTE: Calculate the new correct used amount for this block after reversion and then apply it
  curr->used            = used - curr->reserve_sum;
  mem->stats.info.used += curr->used;

  // NOTE: Scrub memory that we used previously in the block but no longer after reverting
  DN_MSVC_WARNING_PUSH
  DN_MSVC_WARNING_DISABLE(4127) // conditional expression is constant
  if (DN_SCRUB_UNINIT_MEM_BYTE) {
    if (old_used > curr->used) {
      char *discarded = (char *)curr + curr->used;
      DN_USize scrub_size = old_used - curr->used;

      // NOTE: If we allocated memory unaligned then the pointer given to the user was aligned up
      // and unpoisoned. If the user snapped a memory list position before that allocation then
      // attempts to revert it, scrubbing from the memory position (which is before alignment was
      // applied!) will cause this code to accidentally scrub the our poison guard bytes. So we
      // unpoison the region unconditionally to ensure that is cleaned up before scrubbing. Since
      // scrubbing is a debug feature and, you have it turned on _with_ ASAN then we let that
      // performance penalty slide.
      if (DN_ArenaHasPoison_(mem->flags))
        DN_ASanUnpoisonMemoryRegion(discarded, scrub_size);

      DN_Memset(discarded, DN_SCRUB_UNINIT_MEM_BYTE, scrub_size);
    }
  }
  DN_MSVC_WARNING_POP

  // NOTE: ASAN Poison
  if (DN_ArenaHasPoison_(mem->flags)) {
    char    *poison_ptr  = (char *)curr + DN_AlignUpPowerOfTwo(curr->used, DN_ASAN_POISON_ALIGNMENT);
    DN_USize poison_size = ((char *)curr + curr->commit) - poison_ptr;
    DN_ASanPoisonMemoryRegion(poison_ptr, poison_size);
  }

  DN_GlobalMemListAllocsSync_(mem, &old_info, old_wasted);
}

DN_API void DN_MemListPop(DN_MemList *mem, DN_U64 amount)
{
  DN_MemBlock *curr     = mem->curr;
  DN_USize     used_sum = curr->reserve_sum + curr->used;
  amount                = DN_Min(amount, used_sum);
  DN_USize pop_to       = used_sum - amount;
  DN_MemListPopTo(mem, pop_to);
}

DN_API DN_U64 DN_MemListPos(DN_MemList const *mem)
{
  DN_U64 result = (mem && mem->curr) ? mem->curr->reserve_sum + mem->curr->used : 0;
  return result;
}

DN_API void DN_MemListClear(DN_MemList *mem)
{
  DN_MemListPopTo(mem, 0);
}

DN_API bool DN_MemListOwnsPtr(DN_MemList const *mem, void const *ptr)
{
  bool      result = false;
  DN_UPtr uint_ptr = DN_Cast(DN_UPtr) ptr;
  for (DN_MemBlock const *block = mem ? mem->curr : NULL; !result && block; block = block->prev) {
    DN_UPtr begin = DN_Cast(DN_UPtr) block + DN_ARENA_HEADER_SIZE;
    DN_UPtr end   = begin + block->reserve;
    result        = uint_ptr >= begin && uint_ptr <= end;
  }
  return result;
}

DN_API DN_Str8x64 DN_MemListInfoStr8x64(DN_MemListInfo info)
{
  DN_Str8x64 result  = DN_ZeroInit;
  DN_Str8x32 used    = DN_Str8x32FromByteCountU64Auto(info.used);
  DN_Str8x32 commit  = DN_Str8x32FromByteCountU64Auto(info.commit);
  DN_Str8x32 reserve = DN_Str8x32FromByteCountU64Auto(info.reserve);
  // NOTE: Blocks, Used, Commit, Reserve
  result             = DN_Str8x64FromFmt("B=%u U=%.*s C=%.*s R=%.*s", DN_Cast(DN_U32)info.blocks, DN_Str8PrintFmt(used), DN_Str8PrintFmt(commit), DN_Str8PrintFmt(reserve));
  return result;
}

DN_API DN_MemListTemp DN_MemListTempBegin(DN_MemList *mem)
{
  DN_MemListTemp result = DN_ZeroInit;
  if (mem) {
    result.mem      = mem;
    result.used_sum = mem->curr ? mem->curr->reserve_sum + mem->curr->used : 0;
  }
  return result;
};

DN_API void DN_MemListTempEnd(DN_MemListTemp temp)
{
  DN_MemListPopTo(temp.mem, temp.used_sum);
};

DN_Str8 const DN_MEM_LIST_UAF_TRACING_DISABLED_MORE_INFO_STR8_ = {
  (char *)"\n\nSet `DN_MemListFlags_TempMemUAFTrace` on the affected arenas or "
          "`#define DN_ARENA_TEMP_MEM_UAF_TRACE_ON_BY_DEFAULT 1` for more information",
  sizeof("\n\nSet `DN_MemListFlags_TempMemUAFTrace` on the affected arenas or "
         "`#define DN_ARENA_TEMP_MEM_UAF_TRACE_ON_BY_DEFAULT 1` for more information") - 1
};

#if defined(DN_ARENA_TEMP_MEM_UAF_GUARD)
static bool DN_MemListUAFTracingEnabled_(DN_MemList *mem)
{
  bool result = DN_ARENA_TEMP_MEM_UAF_TRACE_ON_BY_DEFAULT;
  if (!result)
    result = mem->flags & DN_MemListFlags_TempMemUAFTrace;
  if (mem->flags & DN_MemListFlags_TempMemUAFTraceDisable)
    result = false;
  return result;
}
#endif

static void DN_ArenaUAFCheck_(DN_Arena *arena, DN_ArenaUAFCheckReportType_ type)
{
  (void)arena;
  (void)type;
  #if DN_ARENA_TEMP_MEM_UAF_GUARD
  DN_MemList *mem = arena->mem;
  if (!arena || !mem)
    return;

  if ((arena->uaf_guard_temp_mem || mem->uaf_guard_active_temp_mem) && !arena->uaf_guard_is_being_checked) {
    // NOTE: The following functions below allocate memory which might trigger an additional UAF
    // check which would cause infinite recursion so we set a flag here to prevent that.
    arena->uaf_guard_is_being_checked = true;
    if (mem->uaf_guard_active_id != arena->uaf_guard_id) {
      // NOTE: We use the MemList on the arena directly to bypass any potential recursive UAF (if the
      // current arena is triggering the UAF check then it's already violating so we use the
      // underlying primitive to allocate memory).
      DN_Allocator allocator = DN_AllocatorFromMemList(mem);

      // NOTE: MSVC does not recognise %'u which is a STB extension which causes a lot of incorrect
      // format arguments warnings that we mute here.
      DN_MSVC_WARNING_PUSH
      DN_MSVC_WARNING_DISABLE(6271) // Extra argument passed to 'DN_Str8FmtArena'
      DN_MSVC_WARNING_DISABLE(6067) // _Param_(10) in call to 'DN_LogPrint' must be the address of a string. Actual type: 'int'.
      DN_MSVC_WARNING_DISABLE(6273) // Non-integer passed as _Param_(11) when an integer is required in call to 'DN_LogPrint' Actual type: 'char *'.
      DN_Str8 error_msg = DN_ZeroInit;
      if (type == DN_ArenaUAFCheckReportType_AllocViolation) {
        error_msg = DN_Str8FmtAllocator(allocator,
                                            "\n\nArena use-after-free (UAF) detected in temporary memory usage! This allocation (trace "
                                            "shown above) is attempting to allocate memory inside the active temporary region (id: %'u) "
                                            "but belongs to a different region (id: %'u). This means when the active temporary region is "
                                            "released, this allocation will be released and scrubbed causing a potential UAF.\n\nEnsure "
                                            "that scratch memory is deconflicting correctly, scratch and or temporary memory regions have "
                                            "matching begin and end pairs and only the arena view with the active temporary memory region "
                                            "is being allocated from.",
                                            mem->uaf_guard_active_id,
                                            arena->uaf_guard_id);
      } else {
        error_msg = DN_Str8Lit("The active temporary memory region recorded on the arena is "
                               "different from the current temporary memory region recorded on "
                               "the memory list allocator. This means that a temporary region "
                               "began but was not ended after the region was completed. Temporary "
                               "memory regions are enforced in a first-in-last-out manner (FILO) "
                               "to ensure the developer's intent of what the temporary region "
                               "spans is logically consistent and always strictly ends and begins "
                               "within a known lifetime.");
      }

      DN_Str8 prefix = DN_Str8LineBreakAllocator(error_msg, 100, DN_Str8Lit("\n"), DN_Str8LineBreakMode_AtWord, allocator);
      if (DN_MemListUAFTracingEnabled_(mem)) {
        DN_Str8 curr_stack_trace = DN_Str8Lit("<Unknown: Arena is not using temporary memory>");
        if (arena->uaf_guard_temp_mem)
          curr_stack_trace = DN_Str8FromStackTraceAllocator(allocator, &arena->uaf_guard_temp_mem->trace, 1);
        curr_stack_trace = DN_Str8PadNewLinesAllocator(curr_stack_trace, DN_Str8Lit("  "), allocator);

        DN_Str8 active_stack_trace = DN_Str8Lit("<Unknown: MemList does not have an active temporary memory>");
        if (mem->uaf_guard_active_temp_mem)
          active_stack_trace = DN_Str8FromStackTraceAllocator(allocator, &mem->uaf_guard_active_temp_mem->trace, 1);
        active_stack_trace = DN_Str8PadNewLinesAllocator(active_stack_trace, DN_Str8Lit("  "), allocator);

        DN_AssertF(mem->uaf_guard_active_id == arena->uaf_guard_id,
                   "%.*s\n\nThe originating temporary memory region (id: %'u) was created at:"
                   "\n\n  %.*s\n\nThe active temporary memory region (id: %'u) was created at:\n\n  %.*s\n",
                   DN_Str8PrintFmt(prefix),
                   arena->uaf_guard_id,
                   DN_Str8PrintFmt(curr_stack_trace),
                   mem->uaf_guard_active_id,
                   DN_Str8PrintFmt(active_stack_trace));
      } else {
        DN_Str8 suffix = DN_Str8LineBreakAllocator(DN_MEM_LIST_UAF_TRACING_DISABLED_MORE_INFO_STR8_, 100, DN_Str8Lit("\n"), DN_Str8LineBreakMode_AtWord, allocator);
        DN_AssertF(mem->uaf_guard_active_id == arena->uaf_guard_id, "%.*s%.*s", DN_Str8PrintFmt(prefix), DN_Str8PrintFmt(suffix));
      }
      DN_MSVC_WARNING_POP
    }
    arena->uaf_guard_is_being_checked = false;
  }
  #endif
}

DN_API DN_Arena DN_ArenaFromMemList(DN_MemList *mem)
{
  DN_Arena result = DN_ZeroInit;
  result.mem      = mem;
  return result;
}

DN_API DN_Arena DN_ArenaFromHeapCallSite(DN_U64 reserve, DN_U64 commit, DN_MemListFlags flags, DN_Heap heap, DN_CallSite call_site)
{
  DN_Arena result = DN_ZeroInit;
  result.flags   |= DN_ArenaFlags_OwnsMemList;
  result.mem      = DN_MemListFromHeapCallSite(reserve, commit, flags, heap, call_site);
  return result;
}

DN_API DN_Arena DN_ArenaTempBeginFromMemList(DN_MemList* mem)
{
  DN_Arena       result   = DN_ArenaFromMemList(mem);
  DN_MemListTemp temp_mem = DN_MemListTempBegin(mem);

#if DN_ARENA_TEMP_MEM_UAF_GUARD
  // NOTE: Below we use the `MemList` and bypass the UAF checks which could cause infinite recursion
  // depending on how, say, stack-traces are implemented.
  if (DN_MemListUAFTracingEnabled_(mem))
    temp_mem.trace = DN_StackTraceNowAllocator(DN_AllocatorFromMemList(mem), 256);

  // NOTE: Create persistent temp mem and set it on the mem list
  result.uaf_guard_temp_mem      = DN_MemListNewCopy(mem, DN_MemListTemp, &temp_mem);
  result.uaf_guard_prev_temp_mem = mem->uaf_guard_active_temp_mem;
  mem->uaf_guard_active_temp_mem = result.uaf_guard_temp_mem;

  // NOTE: Update IDs
  result.uaf_guard_id            = ++mem->uaf_guard_next_id;
  result.uaf_guard_prev_id       = mem->uaf_guard_active_id;
  mem->uaf_guard_active_id       = result.uaf_guard_id;
#else
  result.temp_mem = temp_mem;
#endif
  return result;
}


DN_API DN_Arena DN_ArenaTempBeginFromArena(DN_Arena *arena)
{
  DN_Arena result = DN_ArenaTempBeginFromMemList(arena->mem);
  return result;
}

DN_API void DN_ArenaTempEnd(DN_Arena *arena, DN_ArenaReset reset)
{
  // NOTE: Do the UAF check
#if DN_ARENA_TEMP_MEM_UAF_GUARD
  DN_AssertF(arena->uaf_guard_temp_mem, "Arena was not created with temp memory");
  DN_ArenaUAFCheck_(arena, DN_ArenaUAFCheckReportType_TempEndOutOfOrder);
#else
  DN_AssertF(arena->temp_mem.mem, "Arena was not created with temp memory");
#endif

  // NOTE: Reset the arena
  if (reset == DN_ArenaReset_Yes) {
#if DN_ARENA_TEMP_MEM_UAF_GUARD
    DN_MemListTempEnd(*arena->uaf_guard_temp_mem);
#else
    DN_MemListTempEnd(arena->temp_mem);
#endif
  }

  // NOTE: Pop the UAF guard off (note the UAF was allocated on the temp arena itself, so when we
  // reset the arena, the old UAF guard has been deallocated).
#if DN_ARENA_TEMP_MEM_UAF_GUARD
  DN_MemList *mem                = arena->mem;
  mem->uaf_guard_active_id       = arena->uaf_guard_prev_id;
  mem->uaf_guard_active_temp_mem = arena->uaf_guard_prev_temp_mem;

  arena->uaf_guard_prev_temp_mem = NULL;
  arena->uaf_guard_prev_id       = 0;
  arena->uaf_guard_temp_mem      = NULL;
#endif
}

DN_API void *DN_ArenaAllocCallSite(DN_Arena *arena, DN_U64 size, DN_U8 align, DN_ZMem z_mem, DN_CallSite call_site)
{
  DN_ArenaUAFCheck_(arena, DN_ArenaUAFCheckReportType_AllocViolation);
  void *result = DN_MemListAllocCallSite(arena->mem, size, align, z_mem, call_site);
  return result;
}

DN_API void *DN_ArenaAllocContiguousCallSite(DN_Arena *arena, DN_U64 size, DN_U8 align, DN_ZMem z_mem, DN_CallSite call_site)
{
  DN_ArenaUAFCheck_(arena, DN_ArenaUAFCheckReportType_AllocViolation);
  void *result = DN_MemListAllocContiguousCallSite(arena->mem, size, align, z_mem, call_site);
  return result;
}

DN_API void *DN_ArenaCopyCallSite(DN_Arena *arena, void const *data, DN_U64 size, DN_U8 align, DN_CallSite call_site)
{
  DN_ArenaUAFCheck_(arena, DN_ArenaUAFCheckReportType_AllocViolation);
  void *result = DN_MemListCopyCallSite(arena->mem, data, size, align, call_site);
  return result;
}

DN_API void DN_ArenaClear(DN_Arena *arena)
{
  DN_ArenaUAFCheck_(arena, DN_ArenaUAFCheckReportType_AllocViolation);
  DN_MemListPopTo(arena->mem, 0);
}

DN_API void DN_ArenaDeinit(DN_Arena *arena)
{
  if (arena->flags & DN_ArenaFlags_OwnsMemList)
    DN_MemListDeinit(arena->mem);
}

DN_API bool DN_ArenaOwnsPtr(DN_Arena const *arena, void *ptr)
{
  bool result = DN_MemListOwnsPtr(arena->mem, ptr);
  return result;
}

DN_API DN_Pool DN_PoolFromArena(DN_Arena *arena, DN_U8 align)
{
  DN_Pool result = DN_ZeroInit;
  if (arena) {
    DN_U8 real_align = align ? align : DN_POOL_DEFAULT_ALIGN;
    DN_AssertF(DN_IsPowerOfTwo(real_align), "Pool alignment must be a power-of-two: %u", real_align);
    result.arena = arena;
    result.align = real_align;
  }
  return result;
}

DN_API bool DN_PoolIsValid(DN_Pool const *pool)
{
  bool result = pool && pool->arena && pool->align;
  return result;
}

#define DN_PoolHeaderSize(align) DN_AlignUpPowerOfTwo(sizeof(DN_PoolSlot), (align))

DN_API void *DN_PoolAllocCallSite(DN_Pool *pool, DN_USize size, DN_CallSite call_site)
{
  void *result = NULL;
  if (!DN_PoolIsValid(pool))
    return result;

  DN_USize const header_size = DN_PoolHeaderSize(pool->align);
  if (!DN_VerifyWarningF(size <= (DN_USIZE_MAX - header_size), "Pool allocation size overflow: size=%zu header=%zu", size, header_size))
    return result;

  DN_USize const required_size = header_size + size;
  DN_USize const slot_offset   = 5; // __lzcnt64(32) e.g. DN_PoolSlotSize_32B
  DN_USize       slot_index    = 0;
  if (required_size > 32) {
    // NOTE: Round up if not PoT as the low bits are set.
    DN_USize dist_to_next_msb = DN_CountLeadingZerosUSize(required_size) + 1;
    dist_to_next_msb -= DN_Cast(DN_USize)(!DN_IsPowerOfTwo(required_size));

    DN_USize const register_size = sizeof(DN_USize) * 8;
    DN_AssertF(register_size >= (dist_to_next_msb - slot_offset), "lhs=%zu, rhs=%zu", register_size, (dist_to_next_msb - slot_offset));
    slot_index = register_size - dist_to_next_msb - slot_offset;
  }

  if (slot_index >= DN_PoolSlotSize_Count) {
    DN_AssertF(slot_index < DN_PoolSlotSize_Count, "Chunk pool does not support the requested allocation size");
    return result;
  }

  DN_USize slot_size_in_bytes = 1ULL << (slot_index + slot_offset);
  DN_AssertF(required_size <= (slot_size_in_bytes << 0), "slot_index=%zu, lhs=%zu, rhs=%zu", slot_index, required_size, (slot_size_in_bytes << 0));
  DN_PoolSlot *slot = NULL;
  if (pool->slots[slot_index]) {
    slot                    = pool->slots[slot_index];
    pool->slots[slot_index] = slot->next;
    void *data              = DN_Cast(void *) (DN_Cast(char *) slot + header_size);
    DN_Memset(data, 0, size);
    DN_Assert(DN_IsPowerOfTwoAligned(data, pool->align));
  } else {
    // NOTE: Allocate the slot itself aligned to the pool's alignment. The header is a multiple of
    // the alignment, so `slot + header_size` is aligned without any per-allocation slack.
    void *bytes = DN_ArenaAllocCallSite(pool->arena, slot_size_in_bytes, pool->align, DN_ZMem_Yes, call_site);
    slot        = DN_Cast(DN_PoolSlot *) bytes;
    if (!slot)
      return result;
  }

  // NOTE: Smuggle the slot type in the next pointer so that we know, when the
  // pointer gets returned which free list to return the pointer to.
  result     = DN_Cast(void *) (DN_Cast(char *) slot + header_size);
  slot->next = DN_Cast(DN_PoolSlot *) slot_index;
  return result;
}

DN_API void DN_PoolDealloc(DN_Pool *pool, void *ptr)
{
  if (!DN_PoolIsValid(pool) || !ptr)
    return;

  DN_Assert(DN_MemListOwnsPtr(pool->arena->mem, ptr));

  DN_USize const header_size = DN_PoolHeaderSize(pool->align);

  DN_PoolSlot    *slot       = DN_Cast(DN_PoolSlot *) (DN_Cast(char *) ptr - header_size);
  DN_PoolSlotSize slot_index = DN_Cast(DN_PoolSlotSize)(DN_Cast(uintptr_t) slot->next);
  DN_Assert(slot_index < DN_PoolSlotSize_Count);

  // NOTE: Scrub memory before returning to the pool
  DN_MSVC_WARNING_PUSH
  DN_MSVC_WARNING_DISABLE(4127) // conditional expression is constant
  if (DN_SCRUB_UNINIT_MEM_BYTE) {
    DN_USize slot_size_in_bytes = 1ULL << (slot_index + 5);
    DN_Memset(DN_Cast(char *) slot + header_size, DN_SCRUB_UNINIT_MEM_BYTE,
              slot_size_in_bytes - header_size);
  }
  DN_MSVC_WARNING_POP

  slot->next              = pool->slots[slot_index];
  pool->slots[slot_index] = slot;
}

static void DN_ErrSinkCheck_(DN_ErrSink const *err)
{
  DN_Assert(err->arena->mem);
  if (err->stack_size == 0)
    return;

  DN_ErrSinkNode const *node = err->stack + (err->stack_size - 1);
  DN_Assert(node->mode >= DN_ErrSinkMode_Nil && node->mode <= DN_ErrSinkMode_ExitOnError);
  DN_Assert(node->msg_sentinel);

  // NOTE: Walk the list ensuring we eventually terminate at the sentinel (e.g. we have a
  // well formed doubly-linked-list terminated by a sentinel, or otherwise we will hit the
  // walk limit or dereference a null pointer and assert)
  DN_USize WALK_LIMIT = 99999;
  DN_USize walk       = 0;
  for (DN_ErrSinkMsg *it = node->msg_sentinel->next; it != node->msg_sentinel; it = it->next, walk++) {
    DN_AssertF(it, "Encountered null pointer which should not happen in a sentinel DLL");
    DN_Assert(walk < WALK_LIMIT);
  }
}

DN_API DN_ErrSink* DN_ErrSinkBegin_(DN_ErrSink *err, DN_ErrSinkMode mode, DN_CallSite call_site)
{
  // NOTE: OOM error
  if (err->stack_size == DN_ArrayCountU(err->stack)) {
    DN_Str8Builder builder = DN_Str8BuilderFromArena(err->arena);
    for (DN_ForItSize(it, DN_ErrSinkNode, err->stack, err->stack_size))
      DN_Str8BuilderAppendF(&builder, "  [%04zu] %.*s:%u %.*s\n", it.index, DN_Str8PrintFmt(it.data->call_site.file), it.data->call_site.line, DN_Str8PrintFmt(it.data->call_site.function));
    DN_Str8 msg = DN_Str8FromStr8BuilderArena(&builder, err->arena);
    DN_AssertF(err->stack_size < DN_ArrayCountU(err->stack), "Error sink has run out of error scopes, potential leak. Scopes were\n%.*s", DN_Str8PrintFmt(msg));
  }

  // NOTE: Allocate the node
  DN_ErrSinkNode *node = err->stack + err->stack_size++;
  node->arena_pos      = DN_MemListPos(err->arena->mem);
  node->mode           = mode;
  node->call_site      = call_site;
  DN_SentinelDoublyLLInitArena(node->msg_sentinel, DN_ErrSinkMsg, err->arena);

  // NOTE: Handle allocation error
  if (!node->msg_sentinel) {
    DN_MemListPopTo(err->arena->mem, node->arena_pos);
    err->stack_size--;
  }

  DN_ErrSink *result = err;
  return result;
}

DN_API bool DN_ErrSinkHasError(DN_ErrSink *err)
{
  bool result = false;
  if (err && err->stack_size) {
    DN_ErrSinkNode *node = err->stack + (err->stack_size - 1);
    result               = DN_SentinelDoublyLLHasItems(node->msg_sentinel);
  }
  return result;
}

DN_API DN_ErrSinkMsg *DN_ErrSinkEnd(DN_Arena *arena, DN_ErrSink *err)
{
  DN_ErrSinkMsg *result = NULL;
  DN_AssertF(err && err->stack_size, "End called without a matching Begin");
  DN_ErrSinkCheck_(err);
  DN_AssertF(arena != err->arena, "You are not allowed to reuse the arena for ending the error sink because the memory would get popped and lost");

  // NOTE: Walk the list and allocate it onto the user's arena
  DN_ErrSinkNode *node = err->stack + (err->stack_size - 1);
  DN_ErrSinkMsg  *prev = NULL;
  for (DN_ErrSinkMsg *it = node->msg_sentinel->next; it != node->msg_sentinel; it = it->next) {
    DN_ErrSinkMsg *entry = DN_ArenaNew(arena, DN_ErrSinkMsg, DN_ZMem_Yes);
    entry->msg           = DN_Str8FromStr8Arena(it->msg, arena);
    entry->call_site     = it->call_site;
    entry->error_code    = it->error_code;
    if (!result)
      result = entry; // Assign first entry if we haven't yet
    if (prev)
      prev->next = entry; // Link the prev message to the current one
    prev = entry;         // Update prev to latest
  }

  // NOTE: Deallocate all the memory for this scope
  err->stack_size--;
  DN_MemListPopTo(err->arena->mem, node->arena_pos);
  return result;
}

static void DN_ErrSinkAddMsgToStr8Builder_(DN_Str8Builder *builder, DN_ErrSinkMsg *msg, DN_ErrSinkMsg *end)
{
  if (msg == end) // NOTE: No error messages to add
    return;

  if (msg->next == end) {
    DN_ErrSinkMsg *it        = msg;
    DN_Str8        file_name = DN_Str8FileNameFromPath(it->call_site.file);
    DN_Str8BuilderAppendF(builder,
                           "%.*s:%05I32u:%.*s %.*s",
                           DN_Str8PrintFmt(file_name),
                           it->call_site.line,
                           DN_Str8PrintFmt(it->call_site.function),
                           DN_Str8PrintFmt(it->msg));
  } else {
    // NOTE: More than one message
    for (DN_ErrSinkMsg *it = msg; it != end; it = it->next) {
      DN_Str8 file_name = DN_Str8FileNameFromPath(it->call_site.file);
      DN_Str8BuilderAppendF(builder,
                             "%s  - %.*s:%05I32u:%.*s%s%.*s",
                             it == msg ? "" : "\n",
                             DN_Str8PrintFmt(file_name),
                             it->call_site.line,
                             DN_Str8PrintFmt(it->call_site.function),
                             it->msg.count ? " " : "",
                             DN_Str8PrintFmt(it->msg));
    }
  }
}

DN_API DN_Str8 DN_ErrSinkEndStr8(DN_Arena *arena, DN_ErrSink *err)
{
  DN_Str8 result = DN_ZeroInit;
  DN_ErrSinkCheck_(err);
  if (err->stack_size == 0)
    return result;

  DN_AssertF(arena != err->arena, "You are not allowed to reuse the arena for ending the error sink because the memory would get popped and lost");

  // NOTE: Walk the list and allocate it onto the user's arena
  DN_Str8Builder  builder = DN_Str8BuilderFromArena(err->arena);
  DN_ErrSinkNode *node    = err->stack + (err->stack_size - 1);
  DN_ErrSinkAddMsgToStr8Builder_(&builder, node->msg_sentinel->next, node->msg_sentinel);

  // NOTE: Render the string before popping the scope. The builder links live in `err->arena` and
  // are freed by the pop below.
  result = DN_Str8FromStr8BuilderArena(&builder, arena);

  // NOTE: Deallocate all the memory for this scope
  err->stack_size--;
  DN_MemListPopTo(err->arena->mem, node->arena_pos);
  return result;
}

DN_API void DN_ErrSinkEndIgnore(DN_ErrSink *err)
{
  DN_AssertF(err && err->stack_size, "EndIgnore called without a matching Begin");
  DN_ErrSinkNode *node = err->stack + (err->stack_size - 1);
  err->stack_size--;
  DN_MemListPopTo(err->arena->mem, node->arena_pos);
}

DN_API bool DN_ErrSinkEndLogError_(DN_ErrSink *err, DN_CallSite call_site, DN_Str8 err_msg)
{
  DN_AssertF(err && err->stack_size, "Begin must be called before calling end");
  DN_ErrSinkNode *node = err->stack + (err->stack_size - 1);
  DN_AssertF(node->msg_sentinel, "Begin must be called before calling end");
  err->stack_size--;

  bool result = false;
  if (node->msg_sentinel != node->msg_sentinel->next) {
    result = true;
    // NOTE: Build the error string
    DN_Str8Builder builder = DN_Str8BuilderFromArena(err->arena);
    {
      if (err_msg.count) {
        DN_Str8BuilderAppendRef(&builder, err_msg);
        DN_Str8BuilderAppendRef(&builder, DN_Str8Lit(":"));
      } else {
        DN_Str8BuilderAppendRef(&builder, DN_Str8Lit("Error(s) encountered:"));
      }
      if (node->msg_sentinel->next->next != node->msg_sentinel) // NOTE: More than 1 message
        DN_Str8BuilderAppendRef(&builder, DN_Str8Lit("\n"));
      DN_ErrSinkAddMsgToStr8Builder_(&builder, node->msg_sentinel->next, node->msg_sentinel);
    }

    // NOTE: Log the error
    DN_Str8 log = DN_Str8FromStr8BuilderArena(&builder, err->arena);
    DN_LogPrintF(DN_LogTypeParamFromType(DN_LogType_Error), call_site, DN_LogFlags_Nil, "%.*s", DN_Str8PrintFmt(log));

    if (node->mode == DN_ErrSinkMode_DebugBreakOnErrorLog)
      DN_DebugBreak;

    // NOTE: Deallocate the error node's memory and pop it from the stack
    DN_MemListPopTo(err->arena->mem, node->arena_pos);
  }
  return result;
}

DN_API bool DN_ErrSinkEndLogErrorFV_(DN_ErrSink *err, DN_CallSite call_site, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  if (!err)
    return false;
  DN_Str8 log    = DN_Str8FmtVArena(err->arena, fmt, args);
  bool    result = DN_ErrSinkEndLogError_(err, call_site, log);
  return result;
}

DN_API bool DN_ErrSinkEndLogErrorF_(DN_ErrSink *err, DN_CallSite call_site, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8    log    = DN_Str8FmtVArena(err->arena, fmt, args);
  bool       result = DN_ErrSinkEndLogError_(err, call_site, log);
  va_end(args);
  return result;
}

DN_API void DN_ErrSinkEndExitIfErrorFV_(DN_ErrSink *err, DN_CallSite call_site, DN_U32 exit_val, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  if (DN_ErrSinkEndLogErrorFV_(err, call_site, fmt, args)) {
    DN_DebugBreak;
    #if DN_WITH_OS
    DN_Os_Exit(exit_val);
    #else
    DN_AssertInvalidCodePathF("Exiting with exit code: %u", exit_val);
    #endif
  }
}

DN_API void DN_ErrSinkEndExitIfErrorF_(DN_ErrSink *err, DN_CallSite call_site, DN_U32 exit_val, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_ErrSinkEndExitIfErrorFV_(err, call_site, exit_val, fmt, args);
  va_end(args);
}

DN_API void DN_ErrSinkAppendFV_(DN_ErrSink *err, DN_U32 error_code, DN_CallSite call_site, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  if (!err)
    return;

  DN_Assert(err->stack_size);
  DN_ErrSinkNode *node = err->stack + (err->stack_size - 1);
  DN_AssertF(node, "Error sink must be begun by calling 'Begin' before using this function.");

  DN_ErrSinkMsg *msg = DN_ArenaNew(err->arena, DN_ErrSinkMsg, DN_ZMem_Yes);
  DN_Assert(msg);
  msg->msg        = DN_Str8FmtVArena(err->arena, fmt, args);
  msg->error_code = error_code;
  msg->call_site  = call_site;
  DN_SentinelDoublyLLPrepend(node->msg_sentinel, msg);
  if (node->mode == DN_ErrSinkMode_ExitOnError)
    DN_ErrSinkEndExitIfErrorF_(err, msg->call_site, error_code, "Fatal error %u", error_code);
}

DN_API void DN_ErrSinkAppendF_(DN_ErrSink *err, DN_U32 error_code, DN_CallSite call_site, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_ErrSinkAppendFV_(err, error_code, call_site, fmt, args);
  va_end(args);
}

DN_API void DN_TcInit(DN_TcCore *tc, DN_U64 thread_id, DN_Arena *main_arena, DN_Arena *temp_arenas, DN_USize temp_arenas_count, DN_Arena *err_sink_arena)
{
  tc->thread_id      = thread_id;
  tc->main_arena     = main_arena;
  tc->main_pool      = DN_PoolFromArena(tc->main_arena, 0);
  tc->err_sink.arena = err_sink_arena;
  DN_Assert(temp_arenas_count < DN_ArrayCountU(tc->temp_arenas));
  for (DN_ForIndexU(index, temp_arenas_count))
    tc->temp_arenas[tc->temp_arenas_count++] = temp_arenas + index;
}

DN_API DN_TcInitArgs DN_TcInitArgsDefault()
{
  DN_TcInitArgs result    = DN_ZeroInit;
  result.main_reserve     = DN_Kilobytes(64);
  result.main_commit      = DN_Kilobytes(4);
  result.temp_reserve     = DN_Kilobytes(64);
  result.temp_commit      = DN_Kilobytes(4);
  result.temp_count       = 2;
  result.err_sink_reserve = DN_Kilobytes(64);
  result.err_sink_commit  = DN_Kilobytes(4);
  return result;
}

DN_API void DN_TcInitFromHeap(DN_TcCore *tc, DN_U64 thread_id, DN_TcInitArgs args, DN_Heap heap)
{
  DN_Assert(args.temp_count <= DN_ArrayCountU(tc->temp_arenas));
  DN_MemList *main_mem   = DN_MemListFromHeap(args.main_reserve, args.main_commit, DN_MemListFlags_Nil, heap, "DN Thread Context Main MemList");
  DN_Arena   *main_arena = DN_MemListNewZ(main_mem, DN_Arena);
  *main_arena            = DN_ArenaFromMemList(main_mem);

  DN_Arena *temp_arenas = DN_MemListNewArrayZ(main_mem, DN_Arena, args.temp_count);
  for (DN_ForIndexU(index, args.temp_count)) {
    DN_MemList *temp_mem = DN_MemListFromHeap(args.temp_reserve, args.temp_commit, DN_MemListFlags_Nil, heap, "DN Thread Context Temp MemList");
    temp_arenas[index]   = DN_ArenaFromMemList(temp_mem);
  }

  DN_MemList *err_sink_mem   = DN_MemListFromHeap(args.err_sink_reserve, args.err_sink_commit, DN_MemListFlags_Nil, heap, "DN ThreadContext Err MemList");
  DN_Arena   *err_sink_arena = DN_MemListNewZ(main_mem, DN_Arena);
  *err_sink_arena            = DN_ArenaFromMemList(err_sink_mem);

  DN_TcInit(tc, thread_id, main_arena, temp_arenas, args.temp_count, err_sink_arena);
}

DN_API void DN_TcDeinit(DN_TcCore *tc, DN_TcDeinitArenas deinit_arenas)
{
  // NOTE: That we deallocate the main memory last as TC might be allocated in that arena.
  if (deinit_arenas == DN_TcDeinitArenas_Yes) {
    for (DN_ForIndexU(index, tc->temp_arenas_count))
      DN_MemListDeinit(tc->temp_arenas[index]->mem);
    DN_MemListDeinit(tc->err_sink.arena->mem);
    DN_MemListDeinit(tc->main_arena->mem);
  }
}

DN_API void DN_TcEquip(DN_TcCore *tc)
{
  g_dn_tc_globals.tc = tc;
}

DN_API DN_TcCore *DN_TcGet()
{
  DN_AssertRaw(g_dn_tc_globals.tc &&
               "This thread's thread context has not been equipped yet. Ensure that DN_TcInit(...) "
               "has been called to create a thread context and call DN_TcEquip(...) in the current "
               "thread to make it retrievable via this function");
  return g_dn_tc_globals.tc;
}

DN_API DN_Arena *DN_TcMainArena()
{
  DN_TcCore *tc     = DN_TcGet();
  DN_Arena  *result = tc->main_arena;
  return result;
}

DN_API DN_Pool *DN_TcMainPool()
{
  DN_TcCore *tc     = DN_TcGet();
  DN_Pool   *result = &tc->main_pool;
  return result;
}

DN_API DN_Arena DN_TcTempArenaAllocator(DN_Allocator *conflicts, DN_USize count)
{
  DN_MemList *conflict_mem_lists[8];
  DN_USize    conflict_mem_lists_count = 0;
  for (DN_ForItSize(it, DN_Allocator, conflicts, count)) {
    DN_Allocator *allocator = it.data;
    if (!allocator->context)
      continue;

    DN_MemList *mem_list = NULL;
    switch (allocator->type) {
      case DN_AllocatorType_MemList: mem_list = DN_Cast(DN_MemList *)allocator->context; break;

      case DN_AllocatorType_Arena: {
        DN_Arena *arena = DN_Cast(DN_Arena *) allocator->context;
        mem_list        = arena->mem;
      } break;

      case DN_AllocatorType_Heap:
      case DN_AllocatorType_MemAlloc: break;

      case DN_AllocatorType_Pool: {
        DN_Pool *pool = DN_Cast(DN_Pool *) allocator->context;
        mem_list      = pool->arena ? pool->arena->mem : NULL;
      } break;
    }

    if (!mem_list)
      continue;

    void *added = DN_LArrayAppend(conflict_mem_lists, &conflict_mem_lists_count, mem_list);
    DN_Assert(added);
  }

  DN_TcCore  *tc     = DN_TcGet();
  DN_Arena    result = DN_ZeroInit;
  for (DN_ForItSize(it, DN_Arena *, tc->temp_arenas, tc->temp_arenas_count)) {
    bool        is_usable = true;
    DN_Arena   *rhs_arena = *it.data;
    DN_MemList *rhs_mem   = rhs_arena->mem;
    for (DN_ForItSize(conflict_it, DN_MemList*, conflict_mem_lists, conflict_mem_lists_count)) {
      DN_MemList *lhs_mem = *conflict_it.data;
      if (lhs_mem == rhs_mem) {
        is_usable = false;
        break;
      }
    }

    if (is_usable) {
      result = DN_ArenaTempBeginFromMemList(rhs_mem);
      break;
    }
  }

  DN_AssertF(result.mem, "All temp arenas are being used, there are none left to return to the caller");
  return result;
}

DN_API DN_Arena DN_TcTempArenaFromArena(DN_Arena **conflicts, DN_USize count)
{
  DN_TcCore  *tc           = DN_TcGet();
  DN_Arena    result       = DN_ZeroInit;
  for (DN_ForItSize(it, DN_Arena *, tc->temp_arenas, tc->temp_arenas_count)) {
    bool        is_usable = true;
    DN_Arena   *rhs_arena = *it.data;
    DN_MemList *rhs_mem   = rhs_arena->mem;
    for (DN_ForItSize(conflict_it, DN_Arena *, conflicts, count)) {
      DN_Arena   *lhs_arena = *conflict_it.data;
      DN_MemList *lhs_mem   = lhs_arena->mem;
      if (lhs_mem == rhs_mem) {
        is_usable = false;
        break;
      }
    }

    if (is_usable) {
      result = DN_ArenaTempBeginFromMemList(rhs_mem);
      break;
    }
  }

  DN_AssertF(result.mem, "All temp arenas are being used, there are none left to return to the caller");
  return result;
}

DN_API DN_TcScratch DN_TcScratchBeginAllocator(DN_Allocator *conflicts, DN_USize count)
{
  DN_TcScratch result = DN_ZeroInit;
  result.arena        = DN_TcTempArenaAllocator(conflicts, count);
  return result;
}

DN_API DN_TcScratch DN_TcScratchBeginArena(DN_Arena **conflicts, DN_USize count)
{
  DN_TcScratch result = DN_ZeroInit;
  result.arena        = DN_TcTempArenaFromArena(conflicts, count);
  return result;
}

DN_API void DN_TcScratchEnd(DN_TcScratch *scratch)
{
  DN_Assert(scratch->destructed == false);
  DN_ArenaTempEnd(&scratch->arena, DN_ArenaReset_Yes);
  *scratch            = DN_Literal(DN_TcScratch)DN_ZeroInit;
  scratch->destructed = true;
}

DN_API void DN_TcSetFrameArena(DN_Arena *arena)
{
  DN_TcCore *tc   = DN_TcGet();
  tc->frame_arena = arena;
}

DN_API DN_Arena *DN_TcFrameArena()
{
  DN_TcCore *tc     = DN_TcGet();
  DN_Arena  *result = tc->frame_arena;
  return result;
}

DN_API DN_ErrSink *DN_TcErrSink()
{
  DN_TcCore  *tc     = DN_TcGet();
  DN_ErrSink *result = &tc->err_sink;
  return result;
}

DN_API void *DN_PoolCopyCallSite(DN_Pool *pool, void const *data, DN_U64 size, DN_U8 align, DN_CallSite call_site)
{
  if (!pool || !data || size == 0)
    return NULL;

  // TODO: Hmm should align be part of the alloc interface in general? I'm not going to worry
  // about this until we crash because of misalignment.
  DN_Assert(pool->align >= align);

  void *result = DN_PoolAllocCallSite(pool, size, call_site);
  if (result)
    DN_Memcpy(result, data, size);
  return result;
}

DN_API bool DN_CharIsAlphabet(char ch)
{
  bool result = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
  return result;
}

DN_API bool DN_CharIsDigit(char ch)
{
  bool result = (ch >= '0' && ch <= '9');
  return result;
}

DN_API bool DN_CharIsAlphaNum(char ch)
{
  bool result = DN_CharIsAlphabet(ch) || DN_CharIsDigit(ch);
  return result;
}

DN_API bool DN_CharIsWhitespace(char ch)
{
  bool result = (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r');
  return result;
}

DN_API bool DN_CharIsHex(char ch)
{
  bool result = ((ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F') || (ch >= '0' && ch <= '9'));
  return result;
}

DN_API char DN_CharToLower(char ch)
{
  char result = ch;
  if (result >= 'A' && result <= 'Z')
    result += 'a' - 'A';
  return result;
}

DN_API char DN_CharToUpper(char ch)
{
  char result = ch;
  if (result >= 'a' && result <= 'z')
    result -= 'a' - 'A';
  return result;
}

DN_API DN_U64FromResult DN_U64FromStr8Delimiters(DN_Str8 string, DN_Str8 const *delimiters, DN_USize delimiters_count)
{
  // NOTE: Argument check
  DN_U64FromResult result = DN_ZeroInit;
  if (string.count == 0) {
    result.success = true;
    return result;
  }

  // NOTE: Sanitize input/output
  DN_Str8 trim_string = DN_Str8TrimWhitespaceAround(string);
  if (trim_string.count == 0) {
    result.success = true;
    return result;
  }

  // NOTE: Handle prefix '+'
  DN_USize start_index = 0;
  if (!DN_CharIsDigit(trim_string.data[0])) {
    if (trim_string.data[0] != '+')
      return result;
    start_index++;
  }

  // NOTE: Convert the string number to the binary number
  for (DN_USize index = start_index; index < trim_string.count; index++) {

    // NOTE: Check for presence of the delimiter, we skip the first character as a U64 string
    // prefixed with a delimiter is not considered valid.
    if (index) {
      DN_USize max_delimiter_match = 0;
      for (DN_ForItSize(it, DN_Str8 const, delimiters, delimiters_count)) {
        DN_Str8 delimiter   = *it.data;
        DN_Str8 check_slice = DN_Str8Subset(trim_string, index, delimiter.count);
        if (DN_Str8EqSensitive(check_slice, delimiter))
          max_delimiter_match = DN_Max(max_delimiter_match, delimiter.count); // Take length, there might be multiple so we keep going
      }

      if (max_delimiter_match) {
        index += max_delimiter_match - 1;
        continue;
      }
    }

    char ch = trim_string.data[index];
    if (!DN_CharIsDigit(ch))
      return result;

    result.value   = DN_SafeMulU64(result.value, 10);
    DN_U64 digit = ch - '0';
    result.value   = DN_SafeAddU64(result.value, digit);
  }

  result.success = true;
  return result;
}

DN_API DN_U64FromResult DN_U64FromStr8Delimiter(DN_Str8 string, DN_Str8 delimiter)
{
  DN_U64FromResult result = DN_U64FromStr8Delimiters(string, &delimiter, 1);
  return result;
}

DN_API DN_U64FromResult DN_U64FromStr8(DN_Str8 string)
{
  DN_U64FromResult result = DN_U64FromStr8Delimiters(string, NULL, 0);
  return result;
}

DN_API DN_U64FromResult DN_U64FromPtrDelimiter(void const *data, DN_USize size, DN_Str8 delimiter)
{
  DN_Str8          str8   = DN_Str8FromPtr((char *)data, size);
  DN_U64FromResult result = DN_U64FromStr8Delimiter(str8, delimiter);
  return result;
}


DN_API DN_U64FromResult DN_U64FromPtr(void const *data, DN_USize size)
{
  DN_Str8          str8   = DN_Str8FromPtr((char *)data, size);
  DN_U64FromResult result = DN_U64FromStr8Delimiters(str8, NULL, 0);
  return result;
}

DN_API DN_U64 DN_U64FromPtrUnsafeDelimiter(void const *data, DN_USize size, DN_Str8 delimiter)
{
  DN_U64FromResult from   = DN_U64FromPtrDelimiter(data, size, delimiter);
  DN_U64           result = from.value;
  DN_VerifyWarning(from.success);
  return result;
}


DN_API DN_U64 DN_U64FromPtrUnsafe(void const *data, DN_USize size)
{
  DN_Str8 str8            = DN_Str8FromPtr(data, size);
  DN_U64FromResult from   = DN_U64FromStr8Delimiters(str8, NULL, 0);
  DN_U64           result = from.value;
  DN_VerifyWarning(from.success);
  return result;
}

DN_API DN_U64FromResult DN_U64FromHexPtr(void const *hex, DN_USize hex_count)
{
  char *hex_ptr = DN_Cast(char *) hex;
  if (hex_count >= 2 && hex_ptr[0] == '0' && (hex_ptr[1] == 'x' || hex_ptr[1] == 'X')) {
      hex_ptr += 2;
      hex_count -= 2;
  }

  DN_U64FromResult result        = DN_ZeroInit;
  DN_USize         max_hex_count = sizeof(DN_U64) * 2;
  DN_USize         count         = DN_Min(max_hex_count, hex_count);
  DN_Assert(hex_count <= max_hex_count);
  for (DN_USize index = 0; index < count; index++) {
    char  ch  = hex_ptr[index];
    DN_U8 val = DN_U8FromHexNibble(ch);
    if (val == 0xFF)
      return result;
    result.value = (result.value << 4) | val;
  }
  result.success = true;
  return result;
}

DN_API DN_U64 DN_U64FromHexPtrUnsafe(void const *hex, DN_USize hex_count)
{
  DN_U64FromResult from   = DN_U64FromHexPtr(hex, hex_count);
  DN_U64           result = from.value;
  DN_Assert(from.success);
  return result;
}

DN_API DN_U64FromResult DN_U64FromHexStr8(DN_Str8 hex)
{
  DN_U64FromResult result = DN_U64FromHexPtr(hex.data, hex.count);
  return result;
}

DN_API DN_U64 DN_U64FromHexStr8Unsafe(DN_Str8 hex)
{
  DN_U64 result = DN_U64FromHexPtrUnsafe(hex.data, hex.count);
  return result;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
// NOTE: Base64
//
// Adapted from pico_b64.h / b64.c (MIT, Copyright (c) 2022 James McLean, 2014 Little Star Media).
// Changes: integer-only size maths, strict validation, counted DN_Str8 inputs, and an allocator
// convenience API.

static DN_I32 DN_Base64Value_(char ch)
{
  if (ch >= 'A' && ch <= 'Z')
    return ch - 'A';
  if (ch >= 'a' && ch <= 'z')
    return ch - 'a' + 26;
  if (ch >= '0' && ch <= '9')
    return ch - '0' + 52;
  if (ch == '+')
    return 62;
  if (ch == '/')
    return 63;
  return -1;
}

// NOTE: Validates the alphabet and padding, and returns the exact decoded byte count.
static bool DN_Base64Validate_(DN_Str8 encoded, DN_USize *out_size)
{
  *out_size = 0;

  if (encoded.count == 0 || (encoded.count % 4) != 0)
    return false;

  DN_USize padding = 0;
  for (DN_USize index = 0; index < encoded.count; index++) {
    char ch = encoded.data[index];
    if (ch == '=') {
      if (index < encoded.count - 4)
        return false;
      DN_USize pos = index % 4;
      if (pos < 2)
        return false;
      if (pos == 2 && encoded.data[index + 1] != '=')
        return false;
      padding++;
    } else if (DN_Base64Value_(ch) < 0) {
      return false;
    }
  }

  if (padding > 2)
    return false;

  *out_size = (encoded.count / 4) * 3 - padding;
  return true;
}

DN_API DN_USize DN_Base64EncodedSize(DN_USize raw_count)
{
  DN_USize result = ((raw_count + 2) / 3) * 4;
  return result;
}

DN_API DN_USize DN_Base64DecodedSize(DN_Str8 encoded)
{
  DN_USize result = 0;
  if (!DN_Base64Validate_(encoded, &result))
    return 0;
  return result;
}

DN_API DN_USize DN_Base64Encode(void *dst, DN_USize dst_capacity, DN_Str8 raw)
{
  static char const alphabet[64] = {
    'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P',
    'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z', 'a', 'b', 'c', 'd', 'e', 'f',
    'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v',
    'w', 'x', 'y', 'z', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '+', '/',
  };

  DN_USize result = 0;
  DN_USize needed = DN_Base64EncodedSize(raw.count);
  if (needed == 0 || !dst || dst_capacity < needed)
    return result;

  char    *out    = DN_Cast(char *) dst;
  DN_USize i      = 0;
  for (; i + 3 <= raw.count; i += 3) {
    DN_U8 a = DN_Cast(DN_U8) raw.data[i + 0];
    DN_U8 b = DN_Cast(DN_U8) raw.data[i + 1];
    DN_U8 c = DN_Cast(DN_U8) raw.data[i + 2];
    out[result++] = alphabet[a >> 2];
    out[result++] = alphabet[((a & 0x03) << 4) | (b >> 4)];
    out[result++] = alphabet[((b & 0x0F) << 2) | (c >> 6)];
    out[result++] = alphabet[c & 0x3F];
  }

  DN_USize remainder = raw.count - i;
  if (remainder == 1) {
    DN_U8 a  = DN_Cast(DN_U8) raw.data[i];
    out[result++] = alphabet[a >> 2];
    out[result++] = alphabet[(a & 0x03) << 4];
    out[result++] = '=';
    out[result++] = '=';
  } else if (remainder == 2) {
    DN_U8 a   = DN_Cast(DN_U8) raw.data[i];
    DN_U8 b   = DN_Cast(DN_U8) raw.data[i + 1];
    out[result++] = alphabet[a >> 2];
    out[result++] = alphabet[((a & 0x03) << 4) | (b >> 4)];
    out[result++] = alphabet[(b & 0x0F) << 2];
    out[result++] = '=';
  }

  return result;
}

DN_API DN_USize DN_Base64Decode(void *dst, DN_USize dst_capacity, DN_Str8 encoded)
{
  DN_USize needed = 0;
  if (!DN_Base64Validate_(encoded, &needed))
    return 0;
  if (needed > dst_capacity || (needed && !dst))
    return 0;

  DN_U8   *out    = DN_Cast(DN_U8 *) dst;
  DN_USize result = 0;
  for (DN_USize i = 0; i < encoded.count; i += 4) {
    DN_I32 v0 = DN_Base64Value_(encoded.data[i + 0]);
    DN_I32 v1 = DN_Base64Value_(encoded.data[i + 1]);
    DN_I32 v2 = DN_Base64Value_(encoded.data[i + 2]);
    DN_I32 v3 = DN_Base64Value_(encoded.data[i + 3]);
    if (v0 < 0 || v1 < 0)
      return 0;

    if (v2 < 0) {
      // NOTE: "xx=="
      out[result++] = DN_Cast(DN_U8)((v0 << 2) | (v1 >> 4));
      continue;
    }

    out[result++] = DN_Cast(DN_U8)((v0 << 2) | (v1 >> 4));
    if (v3 < 0) {
      // NOTE: "xxx="
      out[result++] = DN_Cast(DN_U8)(((v1 & 0x0F) << 4) | (v2 >> 2));
      continue;
    }

    out[result++] = DN_Cast(DN_U8)(((v1 & 0x0F) << 4) | (v2 >> 2));
    out[result++] = DN_Cast(DN_U8)(((v2 & 0x03) << 6) | v3);
  }

  if (result != needed)
    return 0;
  return result;
}

DN_API DN_Str8 DN_Base64EncodeAlloc(DN_Allocator allocator, DN_Str8 raw)
{
  DN_Str8  result = {};
  DN_USize needed = DN_Base64EncodedSize(raw.count);
  if (needed == 0)
    return result;

  char *data = DN_Cast(char *) DN_AllocatorAlloc(allocator, needed, 1, DN_ZMem_No);
  if (!data)
    return result;

  DN_USize written = DN_Base64Encode(data, needed, raw);
  DN_Assert(written == needed);
  result = DN_Str8FromPtr(data, written);
  return result;
}

DN_API DN_Base64DecodeResult DN_Base64DecodeAlloc(DN_Allocator allocator, DN_Str8 encoded)
{
  DN_Base64DecodeResult result = {};
  DN_USize             needed = 0;
  if (!DN_Base64Validate_(encoded, &needed))
    return result;

  if (needed == 0) {
    result.success = true;
    return result;
  }

  void *data = DN_AllocatorAlloc(allocator, needed, 1, DN_ZMem_No);
  if (!data)
    return result;

  DN_USize written = DN_Base64Decode(data, needed, encoded);
  if (written != needed)
    return result;

  result.success = true;
  result.value   = DN_Str8FromPtr(data, written);
  return result;
}

DN_API DN_U64 DN_U64FromU8x32HiBEUnsafe(DN_U8x32 const *val)
{
  DN_U64 result_be = 0; // Last 8 bytes of 32-byte slot (big-endian)
  DN_Memcpy(&result_be, val->data + sizeof(val->data) - sizeof(result_be), sizeof(result_be));
  DN_U64 result = DN_ByteSwap64(result_be);
  return result;
}

DN_API DN_U64FromResult DN_U64FromU8x32HiBE(DN_U8x32 const *val)
{
  DN_U64FromResult result = DN_ZeroInit;
  if (val) {
    // NOTE: Check that the high bits are not set
    DN_U8x32 zero_mask     = DN_ZeroInit;
    bool     high_bits_set = DN_Memcmp(val->data, zero_mask.data, sizeof(zero_mask.data) - sizeof(result)) != 0;
    result.success         = !high_bits_set;
    result.value           = DN_U64FromU8x32HiBEUnsafe(val);
  }
  return result;
}

DN_API DN_USize DN_USizeFromU8x32HiBEUnsafe(DN_U8x32 const *val)
{
  DN_USize result_be = 0;
  DN_Memcpy(&result_be, val->data + sizeof(val->data) - sizeof(result_be), sizeof(result_be));
  DN_USize result = DN_ByteSwapUSize(result_be);
  return result;
}

DN_API DN_USizeFromResult DN_USizeFromU8x32HiBE(DN_U8x32 const *val)
{
  DN_USizeFromResult result = DN_ZeroInit;
  if (val) {
    // NOTE: Check that the high bits are not set
    DN_U8x32 mask = DN_ZeroInit;
    DN_Memset(mask.data, 1, sizeof(mask.data) - sizeof(result));
    bool high_bits_set = DN_Memcmp(val->data, mask.data, 24) != 0;
    result.success     = !high_bits_set;
    result.value       = DN_USizeFromU8x32HiBEUnsafe(val);
  }
  return result;
}

static DN_U32FromResult DN_U32FromU64FromResult_(DN_U64FromResult u64)
{
  DN_U32FromResult result = DN_ZeroInit;
  result.value            = DN_Cast(DN_U32)DN_Min(u64.value, UINT32_MAX);
  result.success          = u64.value <= UINT32_MAX;
  return result;
}

DN_API DN_U32FromResult DN_U32FromHexStr8(DN_Str8 hex)
{
  DN_U64FromResult u64    = DN_U64FromHexPtr(hex.data, hex.count);
  DN_U32FromResult result = DN_U32FromU64FromResult_(u64);
  return result;
}

DN_API DN_U32FromResult DN_U32FromStr8Delimiters(DN_Str8 string, DN_Str8 const *delimiters, DN_USize delimiters_count)
{
  DN_U64FromResult u64    = DN_U64FromStr8Delimiters(string, delimiters, delimiters_count);
  DN_U32FromResult result = DN_U32FromU64FromResult_(u64);
  return result;
}

DN_API DN_U32FromResult DN_U32FromStr8Delimiter(DN_Str8 string, DN_Str8 delimiter)
{
  DN_U32FromResult result = DN_U32FromStr8Delimiters(string, &delimiter, 1);
  return result;
}

DN_API DN_U32FromResult DN_U32FromStr8(DN_Str8 string)
{
  DN_U64FromResult u64    = DN_U64FromStr8(string);
  DN_U32FromResult result = DN_U32FromU64FromResult_(u64);
  return result;
}

DN_API DN_U32FromResult DN_U32FromPtr(void const *data, DN_USize size)
{
  DN_U32FromResult result = DN_U32FromStr8(DN_Str8FromPtr(data, size));
  return result;
}

DN_API DN_I64FromResult DN_I64FromStr8Delimiters(DN_Str8 string, DN_Str8 const *delimiters, DN_USize delimiters_count)
{
  // NOTE: Argument check
  DN_I64FromResult result = DN_ZeroInit;
  if (string.count == 0) {
    result.success = true;
    return result;
  }

  // NOTE: Sanitize input/output
  DN_Str8 trim_string = DN_Str8TrimWhitespaceAround(string);
  if (trim_string.count == 0) {
    result.success = true;
    return result;
  }

  // NOTE: Handle negation
  bool     negative    = false;
  DN_USize start_index = 0;
  if (!DN_CharIsDigit(trim_string.data[0])) {
    negative = (trim_string.data[start_index] == '-');
    if (!negative && trim_string.data[0] != '+')
      return result;
    start_index++;
  }

  // NOTE: Convert the string number to the binary number
  for (DN_USize index = start_index; index < trim_string.count; index++) {

    // NOTE: Check for presence of the delimiter, we skip the first character as a U64 string
    // prefixed with a delimiter is not considered valid.
    if (index) {
      DN_USize max_delimiter_match = 0;
      for (DN_ForItSize(it, DN_Str8 const, delimiters, delimiters_count)) {
        DN_Str8 delimiter   = *it.data;
        DN_Str8 check_slice = DN_Str8Subset(trim_string, index, delimiter.count);
        if (DN_Str8EqSensitive(check_slice, delimiter))
          max_delimiter_match = DN_Max(max_delimiter_match, delimiter.count); // Take length, there might be multiple so we keep going
      }

      if (max_delimiter_match) {
        index += max_delimiter_match - 1;
        continue;
      }
    }

    char ch = trim_string.data[index];
    if (!DN_CharIsDigit(ch))
      return result;

    result.value = DN_SafeMulU64(result.value, 10);
    DN_U64 digit = ch - '0';
    result.value = DN_SafeAddU64(result.value, digit);
  }

  if (negative)
    result.value *= -1;

  result.success = true;
  return result;
}

DN_API DN_I64FromResult DN_I64FromStr8Delimiter(DN_Str8 string, DN_Str8 delimiter)
{
  DN_I64FromResult result = DN_I64FromStr8Delimiters(string, &delimiter, 1);
  return result;
}

DN_API DN_I64FromResult DN_I64FromStr8(DN_Str8 string)
{
  DN_I64FromResult result = DN_I64FromStr8Delimiters(string, NULL, 0);
  return result;
}

DN_API DN_I64FromResult DN_I64FromPtr(void const *data, DN_USize size)
{
  DN_Str8          str8   = DN_Str8FromPtr((char *)data, size);
  DN_I64FromResult result = DN_I64FromStr8Delimiters(str8, NULL, 0);
  return result;
}

DN_API DN_I64 DN_I64FromPtrUnsafe(void const *data, DN_USize size)
{
  DN_I64FromResult from   = DN_I64FromPtr(data, size);
  DN_I64           result = from.value;
  DN_Assert(from.success);
  return result;
}

DN_API bool DN_U8x32Eq(DN_U8x32 const *lhs, DN_U8x32 const *rhs)
{
  bool result = DN_MemEqUnsafe(lhs->data, rhs->data, sizeof(lhs->data));
  return result;
}

DN_API DN_U8x32 DN_U8x32FromBytesLeftPadZ(DN_U8 const *ptr, DN_USize size)
{
  DN_U8x32 result = DN_ZeroInit;
  DN_Assert(size <= sizeof(result.data));
  DN_Memcpy(result.data + sizeof(result.data) - size, ptr, size);
  return result;
}

DN_API DN_U8x32 DN_U8x32FromHexUnsafe(DN_Str8 hex_32b)
{
  DN_U8x32 result = DN_ZeroInit;
  hex_32b         = DN_Str8TrimHexPrefix(hex_32b);
  DN_Assert(hex_32b.count <= sizeof(result.data) * 2);
  DN_PtrBytesFromPtrHex(hex_32b.data, hex_32b.count, result.data, sizeof(result.data));
  return result;
}

DN_API DN_U8x32FromResult DN_U8x32FromHex(DN_Str8 hex_32b)
{
  DN_U8x32FromResult result        = DN_ZeroInit;
  DN_USize           bytes_written = DN_PtrBytesFromPtrHex(hex_32b.data, hex_32b.count, result.value.data, sizeof(result.value.data));
  if (bytes_written == sizeof(result.value.data))
    result.success = true;
  return result;
}

DN_API DN_U8x32FromResult DN_U8x32FromDecimalStr8(DN_Str8 decimal)
{
  DN_U8x32FromResult result = DN_ZeroInit;
  result.success            = true;
  for (DN_USize i = 0; i < decimal.count; i++) {
    DN_U8 digit = decimal.data[i];
    if (!DN_CharIsDigit(digit)) {
      result.success = false;
      break;
    }

    DN_U8 digit_val = digit - '0';

    // NOTE: Goal is to do => (result = result * 10 + digit_val)
    // Multiply current result by 10
    DN_U16 carry = 0;
    for (int j = 31; j >= 0; j--) {
      DN_U16 prod          = DN_Cast(DN_U16)result.value.data[j] * 10 + carry;
      result.value.data[j] = DN_Cast(DN_U8)(prod & 0xFF);
      carry                = prod >> 8;
    }

    // Add the digit
    carry = digit_val;
    for (int j = 31; j >= 0 && carry > 0; j--) {
      DN_U16 sum           = DN_Cast(DN_U16)result.value.data[j] + carry;
      result.value.data[j] = DN_Cast(DN_U8)(sum & 0xFF);
      carry                = sum >> 8;
    }
  }

  return result;
}

DN_API DN_Allocator DN_AllocatorFromMemList(DN_MemList *mem)
{
  DN_Allocator result = DN_ZeroInit;
  result.type         = DN_AllocatorType_MemList;
  result.context      = mem;
  return result;
}

DN_API DN_Allocator DN_AllocatorFromArena(DN_Arena *arena)
{
  DN_Allocator result = DN_ZeroInit;
  result.type         = DN_AllocatorType_Arena;
  result.context      = arena;
  return result;
}

DN_API DN_Allocator DN_AllocatorFromPool(DN_Pool *pool)
{
  DN_Allocator result = DN_ZeroInit;
  result.type         = DN_AllocatorType_Pool;
  result.context      = pool;
  return result;
}

DN_API DN_Allocator DN_AllocatorFromHeap(DN_Heap *heap)
{
  DN_Allocator result = DN_ZeroInit;
  result.type         = DN_AllocatorType_Heap;
  result.context      = heap;
  return result;
}

DN_API DN_Allocator DN_AllocatorFromOsMemAlloc(void)
{
  DN_Allocator result = DN_ZeroInit;
  result.type         = DN_AllocatorType_MemAlloc;
  return result;
}

DN_API void *DN_AllocatorAllocCallSite(DN_Allocator allocator, DN_USize size, DN_U8 align, DN_ZMem z_mem, DN_CallSite call_site)
{
  void *result = NULL;
  if (allocator.context || allocator.type == DN_AllocatorType_MemAlloc) {
    switch (allocator.type) {
      case DN_AllocatorType_Nil:      break;
      case DN_AllocatorType_Heap:     result = DN_HeapAllocCallSite    (DN_Cast(DN_Heap *)    allocator.context, size, size, DN_HeapAllocFlag_Nil, call_site); break;
      case DN_AllocatorType_Arena:    result = DN_ArenaAllocCallSite   (DN_Cast(DN_Arena *)   allocator.context, size, align, z_mem, call_site);               break;
      case DN_AllocatorType_Pool:     result = DN_PoolAllocCallSite    (DN_Cast(DN_Pool *)    allocator.context, size, call_site);                             break;
      case DN_AllocatorType_MemList:  result = DN_MemListAllocCallSite (DN_Cast(DN_MemList *) allocator.context, size, align, z_mem, call_site);               break;
      #if DN_WITH_OS
      case DN_AllocatorType_MemAlloc: result = DN_Os_MemAlloc(size, z_mem);                                                                                    break;
      #else
      case DN_AllocatorType_MemAlloc: break; // NOTE: No OS memory allocator without DN_WITH_OS
      #endif
    }
  }
  return result;
}

DN_API void DN_AllocatorDealloc(DN_Allocator allocator, void *ptr, DN_USize size)
{
  if (!ptr) {
    DN_Assert(size == 0);
    return;
  }

  if (allocator.context || allocator.type == DN_AllocatorType_MemAlloc) {
    switch (allocator.type) {
      case DN_AllocatorType_Nil:      break;
      case DN_AllocatorType_Heap:     DN_HeapDealloc(DN_Cast(DN_Heap *)allocator.context, ptr, size); break;
      case DN_AllocatorType_Arena:    break;
      case DN_AllocatorType_Pool:     DN_PoolDealloc(DN_Cast(DN_Pool *)allocator.context, ptr); break;
      case DN_AllocatorType_MemList:  break;
      #if DN_WITH_OS
      case DN_AllocatorType_MemAlloc: DN_Os_MemDealloc(ptr, size); break;
      #else
      case DN_AllocatorType_MemAlloc: break; // NOTE: No OS memory allocator without DN_WITH_OS
      #endif
    }
  }
}

DN_API DN_FmtAppendResult DN_FmtVAppend(char *buf, DN_USize *buf_size, DN_USize buf_max, char const *fmt, va_list args)
{
  DN_FmtAppendResult result         = DN_ZeroInit;
  DN_USize           starting_size  = *buf_size;
  result.size_req                   = DN_Vsnprintf(buf + *buf_size, DN_Cast(int)(buf_max - *buf_size), fmt, args);
  *buf_size                        += result.size_req;
  if (*buf_size >= (buf_max - 1))
    *buf_size = buf_max - 1;
  DN_Assert(*buf_size <= (buf_max - 1));
  result.str8      = DN_Str8FromPtr(buf, *buf_size);
  result.truncated = result.str8.count != (starting_size + result.size_req);
  return result;
}

DN_API DN_FmtAppendResult DN_FmtAppend(char *buf, DN_USize *buf_size, DN_USize buf_max, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_FmtAppendResult result = DN_FmtVAppend(buf, buf_size, buf_max, fmt, args);
  va_end(args);
  return result;
}

DN_API DN_FmtAppendResult DN_FmtAppendTruncate(char *buf, DN_USize *buf_size, DN_USize buf_max, DN_Str8 truncator, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_FmtAppendResult result = DN_FmtVAppend(buf, buf_size, buf_max, fmt, args);
  if (result.truncated) {
    DN_USize truncate_size = DN_Min(truncator.count, result.str8.count);
    DN_Memcpy(result.str8.data + result.str8.count - truncate_size, truncator.data, truncate_size);
  }
  va_end(args);
  return result;
}

DN_API DN_USize DN_FmtCount(DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_USize result = DN_Vsnprintf(NULL, 0, fmt, args);
  va_end(args);
  return result;
}

DN_API DN_USize DN_FmtVCount(DN_FMT_ATTRIB char const *fmt, va_list args)
{
  va_list args_copy;
  va_copy(args_copy, args);
  DN_USize result = DN_Vsnprintf(NULL, 0, fmt, args_copy);
  va_end(args_copy);
  return result;
}

DN_API DN_USize DN_CStr8Count(char const *src)
{
  DN_USize result = 0;
  for (; src && src[0] != 0; src++, result++)
    ;
  return result;
}

DN_API DN_USize DN_CStr16Count(wchar_t const *src)
{
  DN_USize result = 0;
  for (; src && src[0] != 0; src++, result++)
    ;
  return result;
}

DN_API DN_Str8 DN_Str8AllocAllocatorCallSite(DN_USize count, DN_ZMem z_mem, DN_Allocator allocator, DN_CallSite call_site)
{
  DN_Str8 result = DN_ZeroInit;
  result.data    = DN_Cast(char *) DN_AllocatorAllocCallSite(allocator, count + 1, DN_AlignOf(char), z_mem, call_site);
  if (result.data) {
    result.count              = count;
    result.data[result.count] = 0;
  }
  return result;
}

DN_API DN_Str8 DN_Str8AllocArenaCallSite(DN_USize count, DN_ZMem z_mem, DN_Arena *arena, DN_CallSite call_site)
{
  DN_Str8 result = DN_Str8AllocAllocatorCallSite(count, z_mem, DN_AllocatorFromArena(arena), call_site);
  return result;
}

DN_API DN_Str8 DN_Str8AllocPoolCallSite(DN_USize count, DN_Pool *pool, DN_CallSite call_site)
{
  DN_Str8 result = DN_Str8AllocAllocatorCallSite(count, DN_ZMem_No, DN_AllocatorFromPool(pool), call_site);
  return result;
}

DN_API DN_Str8 DN_Str8FromCStr8(char const *src)
{
  DN_USize count  = DN_CStr8Count(src);
  DN_Str8  result = DN_Str8FromPtr(src, count);
  return result;
}

DN_API DN_Str8 DN_Str8FromCStr8ArenaCallSite(char const *src, DN_Arena *arena, DN_CallSite call_site)
{
  DN_Str8 shallow = DN_Str8FromCStr8(src);
  DN_Str8 result  = DN_Str8FromStr8ArenaCallSite(shallow, arena, call_site);
  return result;
}

DN_API DN_Str8 DN_Str8FromPtrArenaCallSite(void const *data, DN_USize count, DN_Arena *arena, DN_CallSite call_site)
{
  DN_Str8 result = DN_Str8AllocArenaCallSite(count, DN_ZMem_No, arena, call_site);
  if (result.count)
    DN_Memcpy(result.data, data, count);
  return result;
}

DN_API DN_Str8 DN_Str8FromPtrPoolCallSite(void const *data, DN_USize count, DN_Pool *pool, DN_CallSite call_site)
{
  DN_Str8 result = DN_Str8AllocPoolCallSite(count, pool, call_site);
  if (result.count)
    DN_Memcpy(result.data, data, count);
  return result;
}

DN_API DN_Str8 DN_Str8FromStr8AllocatorCallSite(DN_Str8 string, DN_Allocator allocator, DN_CallSite call_site)
{
  DN_Str8 result = DN_ZeroInit;
  result.data    = DN_Cast(char *) DN_AllocatorAllocCallSite(allocator, string.count + 1, DN_AlignOf(char), DN_ZMem_No, call_site);
  if (result.data) {
    DN_Memcpy(result.data, string.data, string.count);
    result.data[string.count] = 0;
    result.count              = string.count;
  }
  return result;
}

DN_API DN_Str8 DN_Str8FromStr8ArenaCallSite(DN_Str8 string, DN_Arena *arena, DN_CallSite call_site)
{
  DN_Str8 result = DN_Str8FromStr8AllocatorCallSite(string, DN_AllocatorFromArena(arena), call_site);
  return result;
}

DN_API DN_Str8 DN_Str8FromStr8PoolCallSite(DN_Str8 string, DN_Pool *pool, DN_CallSite call_site)
{
  DN_Str8 result = DN_Str8FromStr8AllocatorCallSite(string, DN_AllocatorFromPool(pool), call_site);
  return result;
}

DN_API DN_Str8 DN_Str8FmtVAllocatorCallSite(DN_Allocator allocator, DN_FMT_ATTRIB char const *fmt, va_list args, DN_CallSite call_site)
{
  DN_USize count  = DN_FmtVCount(fmt, args);
  DN_Str8  result = DN_Str8AllocAllocatorCallSite(count, DN_ZMem_No, allocator, call_site);
  if (result.data) {
    DN_USize written = 0;
    DN_FmtVAppend(result.data, &written, result.count + 1, fmt, args);
    DN_Assert(written == result.count);
  }
  return result;
}

DN_API DN_Str8 DN_Str8FmtVArenaCallSite(DN_Arena *arena, DN_FMT_ATTRIB char const *fmt, va_list args, DN_CallSite call_site)
{
  DN_Str8 result = DN_Str8FmtVAllocatorCallSite(DN_AllocatorFromArena(arena), fmt, args, call_site);
  return result;
}

DN_API DN_Str8 DN_Str8FmtAllocatorCallSite(DN_Allocator allocator, DN_CallSite call_site, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list va;
  va_start(va, fmt);
  DN_Str8 result = DN_Str8FmtVAllocatorCallSite(allocator, fmt, va, call_site);
  va_end(va);
  return result;
}

DN_API DN_Str8 DN_Str8FmtArenaCallSite(DN_Arena *arena, DN_CallSite call_site, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list va;
  va_start(va, fmt);
  DN_Str8 result = DN_Str8FmtVArenaCallSite(arena, fmt, va, call_site);
  va_end(va);
  return result;
}

DN_API DN_Str8 DN_Str8FmtVPoolCallSite(DN_Pool *pool, DN_FMT_ATTRIB char const *fmt, va_list args, DN_CallSite call_site)
{
  DN_Str8 result = DN_Str8FmtVAllocatorCallSite(DN_AllocatorFromPool(pool), fmt, args, call_site);
  return result;
}

DN_API DN_Str8 DN_Str8FmtPoolCallSite(DN_Pool *pool, DN_CallSite call_site, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8 result = DN_Str8FmtVPoolCallSite(pool, fmt, args, call_site);
  va_end(args);
  return result;
}

DN_API DN_Str8IsResult DN_Str8Is(DN_Str8 string, DN_Str8IsFlags flags)
{
  DN_Str8IsResult result = DN_ZeroInit;
  if (string.count == 0)
    return result;

  result.success = true;
  if (result.success && (flags & DN_Str8IsFlags_Digits)) {
    for (DN_USize index = 0; result.success && index < string.count; index++)
      result.success = string.data[index] >= '0' && string.data[index] <= '9';
  }

  if (result.success && (flags & DN_Str8IsFlags_Hex)) {
    DN_Str8 trimmed = DN_Str8TrimPrefix(string, DN_Str8Lit("0x"), DN_Str8EqCase_Insensitive);
    for (DN_USize index = 0; result.success && index < trimmed.count; index++) {
      char ch        = trimmed.data[index];
      result.success = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
    }
    if (result.success)
      result.hex = trimmed;
  }

  if (result.success && (flags & DN_Str8IsFlags_Lowercase)) {
    for (DN_USize index = 0; result.success && index < string.count; index++) {
      if (string.data[index] >= 'A' && string.data[index] <= 'Z')
        result.success = false;
    }
  }

  if (result.success && (flags & DN_Str8IsFlags_Uppercase)) {
    for (DN_USize index = 0; result.success && index < string.count; index++) {
      if (string.data[index] >= 'a' && string.data[index] <= 'z')
        result.success = false;
    }
  }
  return result;
}

DN_API char *DN_Str8End(DN_Str8 string)
{
  char *result = string.data + string.count;
  return result;
}

DN_API DN_Str8 DN_Str8Subset(DN_Str8 string, DN_USize offset, DN_USize count)
{
  DN_Str8 result = DN_Str8FromPtr(string.data, 0);
  if (string.count == 0)
    return result;

  DN_USize capped_offset = DN_Min(offset, string.count);
  DN_USize max_size      = string.count - capped_offset;
  DN_USize capped_size   = DN_Min(count, max_size);
  result                 = DN_Str8FromPtr(string.data + capped_offset, capped_size);
  return result;
}

DN_API DN_Str8 DN_Str8Advance(DN_Str8 string, DN_USize amount)
{
  DN_Str8 result = DN_Str8Subset(string, amount, DN_USIZE_MAX);
  return result;
}

DN_API DN_Str8 DN_Str8NextLine(DN_Str8 string)
{
  DN_Str8 result = DN_Str8BSplit(string, DN_Str8Lit("\n")).rhs;
  return result;
}

DN_API DN_Str8BSplitResult DN_Str8BSplitArray(DN_Str8 string, DN_Str8 const *find, DN_USize find_size)
{
  DN_Str8BSplitResult result = DN_ZeroInit;
  if (string.count == 0 || !find || find_size == 0)
    return result;

  result.lhs = string;
  for (DN_USize index = 0; !result.rhs.data && index < string.count; index++) {
    for (DN_USize find_index = 0; find_index < find_size; find_index++) {
      DN_Str8 find_item    = find[find_index];
      DN_Str8 string_slice = DN_Str8Subset(string, index, find_item.count);
      if (DN_Str8EqSensitive(string_slice, find_item)) {
        result.input_index = find_index;
        result.lhs.count   = index;
        result.rhs.data    = string_slice.data + find_item.count;
        result.rhs.count   = string.count - (index + find_item.count);
        break;
      }
    }
  }

  return result;
}

DN_API DN_Str8BSplitResult DN_Str8BSplit(DN_Str8 string, DN_Str8 find)
{
  DN_Str8BSplitResult result = DN_Str8BSplitArray(string, &find, 1);
  return result;
}

DN_API DN_Str8BSplitResult DN_Str8BSplitLastArray(DN_Str8 string, DN_Str8 const *find, DN_USize find_size)
{
  DN_Str8BSplitResult result = DN_ZeroInit;
  if (string.count == 0 || !find || find_size == 0)
    return result;

  result.lhs = string;
  for (DN_USize index = string.count - 1; !result.rhs.data && index < string.count; index--) {
    for (DN_USize find_index = 0; find_index < find_size; find_index++) {
      DN_Str8 find_item    = find[find_index];
      DN_Str8 string_slice = DN_Str8Subset(string, index, find_item.count);
      if (DN_Str8EqSensitive(string_slice, find_item)) {
        result.input_index = find_index;
        result.lhs.count   = index;
        result.rhs.data    = string_slice.data + find_item.count;
        result.rhs.count   = string.count - (index + find_item.count);
        break;
      }
    }
  }

  return result;
}

DN_API DN_Str8BSplitResult DN_Str8BSplitLast(DN_Str8 string, DN_Str8 find)
{
  DN_Str8BSplitResult result = DN_Str8BSplitLastArray(string, &find, 1);
  return result;
}

DN_API DN_USize DN_Str8Split(DN_Str8 string, DN_Str8 delimiter, DN_Str8 *splits, DN_USize splits_count, DN_Str8SplitFlags flags)
{
  DN_USize result = 0; // The number of splits in the actual string.
  if (string.count == 0 || delimiter.count == 0 || delimiter.count <= 0)
    return result;

  DN_Str8 it                  = string;
  bool    allow_empty_strings = DN_BitIsNotSet(flags, DN_Str8SplitFlags_ExcludeEmptyStrings);
  bool    handle_quotes       = DN_BitIsSet(flags, DN_Str8SplitFlags_HandleQuotedStrings);
  do {
    DN_Str8 item = DN_ZeroInit;
    if (handle_quotes && DN_Str8StartsWithSensitive(it, DN_Str8Lit("\""))) {
      DN_Str8FindResult find = DN_Str8FindStr8(DN_Str8Advance(it, 1), DN_Str8Lit("\""), DN_Str8EqCase_Sensitive);
      DN_Assert(find.found);
      item = find.start_to_before_match;
      it   = DN_Str8BSplit(find.after_match_to_end_of_buffer, delimiter).rhs;
    } else {
      DN_Str8BSplitResult sub_split = DN_Str8BSplit(it, delimiter);
      item                          = sub_split.lhs;
      it                            = sub_split.rhs;
    }

    if (item.count || allow_empty_strings) {
      if (splits && result < splits_count)
        splits[result] = item;
      result++;
    }
  } while (it.count);

  return result;
}

DN_API DN_Str8SplitResult DN_Str8SplitArena(DN_Str8 string, DN_Str8 delimiter, DN_Str8SplitFlags mode, DN_Arena *arena)
{
  DN_Str8SplitResult result = DN_ZeroInit;
  DN_USize           count  = DN_Str8Split(string, delimiter, /*splits*/ NULL, /*count*/ 0, mode);
  result.data               = DN_ArenaNewArray(arena, DN_Str8, count, DN_ZMem_No);
  if (result.data) {
    result.count = DN_Str8Split(string, delimiter, result.data, count, mode);
    DN_Assert(count == result.count);
  }
  return result;
}

DN_API DN_Str8FindResult DN_Str8FindStr8Array(DN_Str8 string, DN_Str8 const *find, DN_USize find_size, DN_Str8EqCase eq_case)
{
  DN_Str8FindResult result = DN_ZeroInit;
  for (DN_USize index = 0; !result.found && index < string.count; index++) {
    for (DN_USize find_index = 0; find_index < find_size; find_index++) {
      DN_Str8 find_item    = find[find_index];
      DN_Str8 string_slice = DN_Str8Subset(string, index, find_item.count);
      if (DN_Str8Eq(string_slice, find_item, eq_case)) {
        result.found                        = true;
        result.index                        = index;
        result.start_to_before_match        = DN_Str8FromPtr(string.data, index);
        result.match                        = DN_Str8FromPtr(string.data + index, find_item.count);
        result.match_to_end_of_buffer       = DN_Str8FromPtr(result.match.data, string.count - index);
        result.after_match_to_end_of_buffer = DN_Str8Advance(result.match_to_end_of_buffer, find_item.count);
        break;
      }
    }
  }
  return result;
}

DN_API DN_Str8FindResult DN_Str8FindStr8(DN_Str8 string, DN_Str8 find, DN_Str8EqCase eq_case)
{
  DN_Str8FindResult result = DN_Str8FindStr8Array(string, &find, 1, eq_case);
  return result;
}

DN_API DN_Str8FindResult DN_Str8Find(DN_Str8 string, DN_Str8FindFlag flags)
{
  DN_Str8FindResult result = DN_ZeroInit;
  for (DN_USize index = 0; !result.found && index < string.count; index++) {
    result.found |= ((flags & DN_Str8FindFlag_Digit) && DN_CharIsDigit(string.data[index]));
    result.found |= ((flags & DN_Str8FindFlag_Alphabet) && DN_CharIsAlphabet(string.data[index]));
    result.found |= ((flags & DN_Str8FindFlag_Whitespace) && DN_CharIsWhitespace(string.data[index]));
    result.found |= ((flags & DN_Str8FindFlag_Plus) && string.data[index] == '+');
    result.found |= ((flags & DN_Str8FindFlag_Minus) && string.data[index] == '-');
    if (result.found) {
      result.index                        = index;
      result.match                        = DN_Str8FromPtr(string.data + index, 1);
      result.match_to_end_of_buffer       = DN_Str8FromPtr(result.match.data, string.count - index);
      result.after_match_to_end_of_buffer = DN_Str8Advance(result.match_to_end_of_buffer, 1);
    }
  }
  return result;
}

DN_API DN_Str8 DN_Str8Segment(DN_Arena *arena, DN_Str8 src, DN_USize segment_size, char segment_char)
{
  if (!segment_size || src.count == 0) {
    DN_Str8 result = DN_Str8FromStr8Arena(src, arena);
    return result;
  }

  DN_USize segments = src.count / segment_size;
  if (src.count % segment_size == 0)
    segments--;

  DN_USize segment_counter = 0;
  DN_Str8  result          = DN_Str8AllocArena(src.count + segments, DN_ZMem_Yes, arena);
  DN_USize write_index     = 0;
  for (DN_ForIndexU(src_index, src.count)) {
    result.data[write_index++] = src.data[src_index];
    if ((src_index + 1) % segment_size == 0 && segment_counter < segments) {
      result.data[write_index++] = segment_char;
      segment_counter++;
    }
    DN_AssertF(write_index <= result.count, "result.count=%zu, write_index=%zu", result.count, write_index);
  }

  DN_AssertF(write_index == result.count, "result.count=%zu, write_index=%zu", result.count, write_index);
  return result;
}

DN_API DN_Str8 DN_Str8ReverseSegment(DN_Arena *arena, DN_Str8 src, DN_USize segment_size, char segment_char)
{
  if (!segment_size || src.count == 0) {
    DN_Str8 result = DN_Str8FromStr8Arena(src, arena);
    return result;
  }

  DN_USize segments = src.count / segment_size;
  if (src.count % segment_size == 0)
    segments--;

  DN_USize write_counter   = 0;
  DN_USize segment_counter = 0;
  DN_Str8  result          = DN_Str8AllocArena(src.count + segments, DN_ZMem_Yes, arena);
  DN_USize write_index     = result.count - 1;

  DN_MSVC_WARNING_PUSH
  DN_MSVC_WARNING_DISABLE(6293) // NOTE: Ill-defined loop
  for (DN_USize src_index = src.count - 1; src_index < src.count; src_index--) {
    DN_MSVC_WARNING_POP
    result.data[write_index--] = src.data[src_index];
    if (++write_counter % segment_size == 0 && segment_counter < segments) {
      result.data[write_index--] = segment_char;
      segment_counter++;
    }
  }

  DN_Assert(write_index == SIZE_MAX);
  return result;
}

DN_API bool DN_Str8Eq(DN_Str8 lhs, DN_Str8 rhs, DN_Str8EqCase eq_case)
{
  if (lhs.count != rhs.count)
    return false;
  bool result = true;
  switch (eq_case) {
    case DN_Str8EqCase_Sensitive: {
      result = DN_MemEqUnsafe(lhs.data, rhs.data, lhs.count);
    } break;

    case DN_Str8EqCase_Insensitive: {
      for (DN_USize index = 0; index < lhs.count && result; index++)
        result = (DN_CharToLower(lhs.data[index]) == DN_CharToLower(rhs.data[index]));
    } break;
  }
  return result;
}

DN_API bool DN_Str8EqSensitive(DN_Str8 lhs, DN_Str8 rhs)
{
  bool result = DN_Str8Eq(lhs, rhs, DN_Str8EqCase_Sensitive);
  return result;
}

DN_API bool DN_Str8EqInsensitive(DN_Str8 lhs, DN_Str8 rhs)
{
  bool result = DN_Str8Eq(lhs, rhs, DN_Str8EqCase_Insensitive);
  return result;
}

DN_API bool DN_Str8StartsWith(DN_Str8 string, DN_Str8 prefix, DN_Str8EqCase eq_case)
{
  DN_Str8 substring = {string.data, DN_Min(prefix.count, string.count)};
  bool    result    = DN_Str8Eq(substring, prefix, eq_case);
  return result;
}

DN_API bool DN_Str8StartsWithSensitive(DN_Str8 string, DN_Str8 prefix)
{
  bool result = DN_Str8StartsWith(string, prefix, DN_Str8EqCase_Sensitive);
  return result;
}


DN_API bool DN_Str8StartsWithInsensitive(DN_Str8 string, DN_Str8 prefix)
{
  bool result = DN_Str8StartsWith(string, prefix, DN_Str8EqCase_Insensitive);
  return result;
}

DN_API bool DN_Str8EndsWith(DN_Str8 string, DN_Str8 suffix, DN_Str8EqCase eq_case)
{
  bool result = false;
  if (suffix.count <= string.count) {
    DN_Str8 substring = DN_Str8FromPtr(string.data + string.count - suffix.count, suffix.count);
    result            = DN_Str8Eq(substring, suffix, eq_case);
  }
  return result;
}

DN_API bool DN_Str8EndsWithSensitive(DN_Str8 string, DN_Str8 suffix)
{
  bool result = DN_Str8EndsWith(string, suffix, DN_Str8EqCase_Sensitive);
  return result;
}

DN_API bool DN_Str8EndsWithInsensitive(DN_Str8 string, DN_Str8 suffix)
{
  bool result = DN_Str8EndsWith(string, suffix, DN_Str8EqCase_Insensitive);
  return result;
}

DN_API bool DN_Str8HasChar(DN_Str8 string, char ch)
{
  bool result = false;
  for (DN_USize index = 0; !result && index < string.count; index++)
    result = string.data[index] == ch;
  return result;
}

DN_API DN_Str8 DN_Str8TrimPrefix(DN_Str8 string, DN_Str8 prefix, DN_Str8EqCase eq_case)
{
  DN_Str8 result = string;
  if (DN_Str8StartsWith(string, prefix, eq_case)) {
    result.data += prefix.count;
    result.count -= prefix.count;
  }
  return result;
}

DN_API DN_Str8 DN_Str8TrimPrefixSensitive(DN_Str8 string, DN_Str8 prefix)
{
  DN_Str8 result = DN_Str8TrimPrefix(string, prefix, DN_Str8EqCase_Sensitive);
  return result;
}

DN_API DN_Str8 DN_Str8TrimPrefixInsensitive(DN_Str8 string, DN_Str8 prefix)
{
  DN_Str8 result = DN_Str8TrimPrefix(string, prefix, DN_Str8EqCase_Insensitive);
  return result;
}

DN_API DN_Str8 DN_Str8TrimHexPrefix(DN_Str8 string)
{
  DN_Str8 result = DN_Str8TrimPrefix(string, DN_Str8Lit("0x"), DN_Str8EqCase_Insensitive);
  return result;
}

DN_API DN_Str8 DN_Str8TrimSuffix(DN_Str8 string, DN_Str8 suffix, DN_Str8EqCase eq_case)
{
  DN_Str8 result = string;
  if (DN_Str8EndsWith(string, suffix, eq_case))
    result.count -= suffix.count;
  return result;
}

DN_API DN_Str8 DN_Str8TrimSuffixSensitive(DN_Str8 string, DN_Str8 prefix)
{
  DN_Str8 result = DN_Str8TrimSuffix(string, prefix, DN_Str8EqCase_Sensitive);
  return result;
}

DN_API DN_Str8 DN_Str8TrimSuffixInsensitive(DN_Str8 string, DN_Str8 prefix)
{
  DN_Str8 result = DN_Str8TrimSuffix(string, prefix, DN_Str8EqCase_Insensitive);
  return result;
}

DN_API DN_Str8 DN_Str8TrimAround(DN_Str8 string, DN_Str8 trim_string, DN_Str8EqCase eq_case)
{
  DN_Str8 result = DN_Str8TrimPrefix(string, trim_string, eq_case);
  result         = DN_Str8TrimSuffix(result, trim_string, eq_case);
  return result;
}

DN_API DN_Str8 DN_Str8TrimAroundSensitive(DN_Str8 string, DN_Str8 trim_string)
{
  DN_Str8 result = DN_Str8TrimAround(string, trim_string, DN_Str8EqCase_Sensitive);
  return result;
}

DN_API DN_Str8 DN_Str8TrimAroundInsensitive(DN_Str8 string, DN_Str8 trim_string)
{
  DN_Str8 result = DN_Str8TrimAround(string, trim_string, DN_Str8EqCase_Insensitive);
  return result;
}

DN_API DN_Str8 DN_Str8TrimHeadWhitespace(DN_Str8 string)
{
  DN_Str8 result = string;
  if (string.count == 0)
    return result;

  char const *start = string.data;
  char const *end   = string.data + string.count;
  while (start < end && DN_CharIsWhitespace(start[0]))
    start++;

  result = DN_Str8FromPtr(start, end - start);
  return result;
}

DN_API DN_Str8 DN_Str8TrimTailWhitespace(DN_Str8 string)
{
  DN_Str8 result = string;
  if (string.count == 0)
    return result;

  char const *start = string.data;
  char const *end   = string.data + string.count;
  while (end > start && DN_CharIsWhitespace(end[-1]))
    end--;

  result = DN_Str8FromPtr(start, end - start);
  return result;
}

DN_API DN_Str8 DN_Str8TrimWhitespaceAround(DN_Str8 string)
{
  DN_Str8 result = DN_Str8TrimHeadWhitespace(string);
  result         = DN_Str8TrimTailWhitespace(result);
  return result;
}

DN_API DN_Str8 DN_Str8TrimByteOrderMark(DN_Str8 string)
{
  DN_Str8 result = string;
  if (result.count == 0)
    return result;

  // TODO(dn): This is little endian
  DN_Str8 UTF8_BOM     = DN_Str8Lit("\xEF\xBB\xBF");
  DN_Str8 UTF16_BOM_BE = DN_Str8Lit("\xFE\xFF");
  DN_Str8 UTF16_BOM_LE = DN_Str8Lit("\xFF\xFE");
  DN_Str8 UTF32_BOM_BE = DN_Str8Lit("\x00\x00\xFE\xFF");
  DN_Str8 UTF32_BOM_LE = DN_Str8Lit("\xFF\xFE\x00\x00");

  result = DN_Str8TrimPrefix(result, UTF8_BOM, DN_Str8EqCase_Sensitive);
  result = DN_Str8TrimPrefix(result, UTF16_BOM_BE, DN_Str8EqCase_Sensitive);
  result = DN_Str8TrimPrefix(result, UTF16_BOM_LE, DN_Str8EqCase_Sensitive);
  result = DN_Str8TrimPrefix(result, UTF32_BOM_BE, DN_Str8EqCase_Sensitive);
  result = DN_Str8TrimPrefix(result, UTF32_BOM_LE, DN_Str8EqCase_Sensitive);
  return result;
}

DN_API DN_Str8 DN_Str8FileNameFromPath(DN_Str8 path)
{
  DN_Str8             seperators[] = {DN_Str8Lit("/"), DN_Str8Lit("\\")};
  DN_Str8BSplitResult split        = DN_Str8BSplitLastArray(path, seperators, DN_ArrayCountU(seperators));
  DN_Str8             result       = split.rhs.count ? split.rhs : split.lhs;
  return result;
}

DN_API DN_Str8 DN_Str8FileNameNoExtension(DN_Str8 path)
{
  DN_Str8 file_name = DN_Str8FileNameFromPath(path);
  DN_Str8 result    = DN_Str8FilePathNoExtension(file_name);
  return result;
}

DN_API DN_Str8 DN_Str8FilePathNoExtension(DN_Str8 path)
{
  DN_Str8BSplitResult split  = DN_Str8BSplitLast(path, DN_Str8Lit("."));
  DN_Str8             result = split.lhs;
  return result;
}

DN_API DN_Str8 DN_Str8FileExtension(DN_Str8 path)
{
  DN_Str8BSplitResult split  = DN_Str8BSplitLast(path, DN_Str8Lit("."));
  DN_Str8             result = split.rhs;
  return result;
}

DN_API DN_Str8 DN_Str8FileDirectoryFromPath(DN_Str8 path)
{
  DN_Str8             seperators[] = {DN_Str8Lit("/"), DN_Str8Lit("\\")};
  DN_Str8BSplitResult split        = DN_Str8BSplitLastArray(path, seperators, DN_ArrayCountU(seperators));
  DN_Str8 result                   = DN_Str8Lit(".");
  if (split.rhs.count) {
    DN_Str8BSplitResult dot_split = DN_Str8BSplitLast(split.rhs, DN_Str8Lit("."));
    if (dot_split.rhs.count == 0) // E.g. no dot file extension, assume `path` just specifies a path
      result = path;
    else
      result = split.lhs;
  }
  return result;
}

DN_API DN_Str8 DN_Str8AppendF(DN_Arena *arena, DN_Str8 string, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8 result = DN_Str8AppendFV(arena, string, fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8 DN_Str8AppendFV(DN_Arena *arena, DN_Str8 string, char const *fmt, va_list args)
{
  // TODO: Calculate size and write into one buffer instead of 2 appends
  DN_Str8 append = DN_Str8FmtVArena(arena, fmt, args);
  DN_Str8 result = DN_Str8AllocArena(string.count + append.count, DN_ZMem_No, arena);
  DN_Memcpy(result.data, string.data, string.count);
  DN_Memcpy(result.data + string.count, append.data, append.count);
  return result;
}

DN_API DN_Str8 DN_Str8FillF(DN_Arena *arena, DN_USize count, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8 result = DN_Str8FillFV(arena, count, fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8 DN_Str8FillFV(DN_Arena *arena, DN_USize count, char const *fmt, va_list args)
{
  DN_Str8 fill = DN_Str8FmtVArena(arena, fmt, args);
  DN_Str8 result = DN_Str8AllocArena(count * fill.count, DN_ZMem_No, arena);
  for (DN_USize index = 0; index < count; index++) {
    void *dest = result.data + (index * fill.count);
    DN_Memcpy(dest, fill.data, fill.count);
  }
  return result;
}

DN_API void DN_Str8Remove(DN_Str8 *string, DN_USize offset, DN_USize count)
{
  if (!string || string->count)
    return;

  char    *end           = string->data + string->count;
  char    *dest          = DN_Min(string->data + offset, end);
  char    *src           = DN_Min(string->data + offset + count, end);
  DN_USize bytes_to_move = end - src;
  DN_Memmove(dest, src, bytes_to_move);
  string->count -= bytes_to_move;
}

DN_API DN_Str8 DN_Str8TruncArena(DN_Str8 string, DN_USize max_count, DN_Str8 truncator, DN_Arena *arena)
{
  DN_Str8 result = DN_ZeroInit;
  if (string.count > max_count) {
    DN_Str8 string_trunc = DN_Str8Subset(string, 0, max_count);
    result               = DN_Str8FmtArena(arena, "%.*s%.*s", DN_Str8PrintFmt(string_trunc), DN_Str8PrintFmt(truncator));
  } else {
    result = DN_Str8FromStr8Arena(string, arena);
  }
  return result;
}

DN_API DN_Str8TruncResult DN_Str8TruncMiddlePtr(DN_Str8 str8, DN_USize side_size, DN_Str8 truncator, char *dest, DN_USize dest_max)
{
  DN_Assert(side_size <= DN_USIZE_MAX / 2);
  if (dest) {
    // NOTE: If the user passes the dest buffer, we expect it to be sized correctly.
    if ((side_size * 2) >= str8.count) {
      DN_Assert(dest_max >= str8.count + 1 /*null*/);
    } else {
      DN_Assert(dest_max >= (2 * side_size + truncator.count) + 1 /*null*/);
    }
  }

  DN_Str8TruncResult result = DN_ZeroInit;
  if (str8.count <= (side_size * 2)) {
    result.count_req = str8.count;
    if (dest) {
      DN_Memcpy(dest, str8.data, str8.count);
      dest[str8.count] = 0;
      result.str8     = DN_Str8FromPtr(dest, result.count_req);
    }
    return result;
  }

  DN_Str8            head          = DN_Str8Subset(str8, 0, side_size);
  DN_Str8            tail          = DN_Str8Subset(str8, str8.count - side_size, side_size);
  DN_USize           dest_size     = 0;
  if (dest) {
    DN_FmtAppendResult append_result = DN_FmtAppend(dest, &dest_size, dest_max, "%.*s%.*s%.*s", DN_Str8PrintFmt(head), DN_Str8PrintFmt(truncator), DN_Str8PrintFmt(tail));
    result.str8                      = append_result.str8;
    result.truncated                 = true;
    result.count_req                 = result.str8.count;
  } else {
    result.count_req  = DN_FmtCount("%.*s%.*s%.*s", DN_Str8PrintFmt(head), DN_Str8PrintFmt(truncator), DN_Str8PrintFmt(tail));
    result.truncated = true;
  }

  return result;
}

DN_API DN_Str8TruncResult DN_Str8TruncMiddle(DN_Str8 str8, DN_USize side_size, DN_Str8 truncator, DN_Arena *arena)
{
  DN_Str8TruncResult trunc  = DN_Str8TruncMiddlePtr(str8, side_size, truncator, NULL, 0);
  DN_Str8            dest   = DN_Str8AllocArena(trunc.count_req, DN_ZMem_No, arena);
  DN_Str8TruncResult result = DN_Str8TruncMiddlePtr(str8, side_size, truncator, dest.data, dest.count + 1);
  return result;
}

DN_API DN_Str8 DN_Str8Lower(DN_Str8 string, DN_Arena *arena)
{
  DN_Str8 result = DN_Str8FromStr8Arena(string, arena);
  for (DN_ForIndexU(index, result.count))
    result.data[index] = DN_CharToLower(result.data[index]);
  return result;
}

DN_API DN_Str8 DN_Str8Upper(DN_Str8 string, DN_Arena *arena)
{
  DN_Str8 result = DN_Str8FromStr8Arena(string, arena);
  for (DN_ForIndexU(index, result.count))
    result.data[index] = DN_CharToUpper(result.data[index]);
  return result;
}

DN_API DN_Str8 DN_Str8Replace(DN_Str8       string,
                              DN_Str8       find,
                              DN_Str8       replace,
                              DN_USize      start_index,
                              DN_Arena     *arena,
                              DN_Str8EqCase eq_case)
{
  DN_Str8 result = DN_ZeroInit;
  if (string.count == 0 || find.count == 0 || find.count > string.count || find.count == 0 || string.count == 0) {
    result = DN_Str8FromStr8Arena(string, arena);
    return result;
  }

  DN_TcScratch   scratch        = DN_TcScratchBeginArena(&arena, 1);
  DN_Str8Builder string_builder = DN_Str8BuilderFromArena(&scratch.arena);
  DN_USize       max            = string.count - find.count;
  DN_USize       head           = start_index;

  for (DN_USize tail = head; tail <= max; tail++) {
    DN_Str8 check = DN_Str8Subset(string, tail, find.count);
    if (!DN_Str8Eq(check, find, eq_case))
      continue;

    if (start_index > 0 && string_builder.string_size == 0) {
      // User provided a hint in the string to start searching from, we
      // need to add the string up to the hint. We only do this if there's
      // a replacement action, otherwise we have a special case for no
      // replacements, where the entire string gets copied.
      DN_Str8 slice = DN_Str8FromPtr(string.data, head);
      DN_Str8BuilderAppendRef(&string_builder, slice);
    }

    DN_Str8 range = DN_Str8Subset(string, head, (tail - head));
    DN_Str8BuilderAppendRef(&string_builder, range);
    DN_Str8BuilderAppendRef(&string_builder, replace);
    head = tail + find.count;
    tail += find.count - 1; // NOTE: -1 since the for loop will post increment us past the end of the find string
  }

  if (string_builder.string_size == 0) {
    // NOTE: No replacement possible, so we just do a full-copy
    result = DN_Str8FromStr8Arena(string, arena);
  } else {
    DN_Str8 remainder = DN_Str8FromPtr(string.data + head, string.count - head);
    DN_Str8BuilderAppendRef(&string_builder, remainder);
    result = DN_Str8FromStr8BuilderArena(&string_builder, arena);
  }
  DN_TcScratchEnd(&scratch);
  return result;
}

DN_API DN_Str8 DN_Str8ReplaceSensitive(DN_Str8 string, DN_Str8 find, DN_Str8 replace, DN_USize start_index, DN_Arena *arena)
{
  DN_Str8 result = DN_Str8Replace(string, find, replace, start_index, arena, DN_Str8EqCase_Sensitive);
  return result;
}

DN_API DN_Str8 DN_Str8ReplaceInsensitive(DN_Str8 string, DN_Str8 find, DN_Str8 replace, DN_USize start_index, DN_Arena *arena)
{
  DN_Str8 result = DN_Str8Replace(string, find, replace, start_index, arena, DN_Str8EqCase_Insensitive);
  return result;
}

DN_API DN_Str8 DN_Str8PadNewLinesAllocator(DN_Str8 string, DN_Str8 pad_string, DN_Allocator allocator)
{
  DN_TcScratch   scratch = DN_TcScratchBeginAllocator(&allocator, 1);
  DN_Str8Builder builder = DN_Str8BuilderFromArena(&scratch.arena);
  DN_Str8        it      = string;
  while (it.count) {
    DN_Str8BSplitResult split = DN_Str8BSplit(it, DN_Str8Lit("\n"));
    DN_Str8BuilderAppendRef(&builder, DN_Str8FromPtr(split.lhs.data, split.lhs.count + 1));
    it = split.rhs;
  }

  DN_Str8 result = DN_Str8FromStr8BuilderDelimitAllocator(&builder, pad_string, allocator);
  DN_TcScratchEnd(&scratch);
  return result;
}

DN_API DN_Str8 DN_Str8PadNewLinesArena(DN_Str8 string, DN_Str8 pad_string, DN_Arena *arena)
{
  DN_Str8 result = DN_Str8PadNewLinesAllocator(string, pad_string, DN_AllocatorFromArena(arena));
  return result;
}

DN_API bool DN_Utf32IsAlphabet(DN_U32 codepoint)
{
  bool result = (codepoint >= 'A' && codepoint <= 'Z') || (codepoint >= 'a' && codepoint <= 'z');
  return result;
}

DN_API bool DN_Utf32IsDigit(DN_U32 codepoint)
{
  bool result = (codepoint >= '0' && codepoint <= '9');
  return result;
}

DN_API bool DN_Utf32IsAlphaNum(DN_U32 codepoint)
{
  bool result = DN_Utf32IsAlphabet(codepoint) || DN_Utf32IsDigit(codepoint);
  return result;
}

DN_API bool DN_Utf32IsWhitespace(DN_U32 codepoint)
{
  bool result = (codepoint == ' ' || codepoint == '\t' || codepoint == '\n' || codepoint == '\r');
  return result;
}

DN_API bool DN_Utf32IsHex(DN_U32 codepoint)
{
  bool result = ((codepoint >= 'a' && codepoint <= 'f') || (codepoint >= 'A' && codepoint <= 'F') || (codepoint >= '0' && codepoint <= '9'));
  return result;
}

DN_API bool DN_Utf32IsWordCharacter(DN_U32 codepoint)
{
  bool result = DN_Utf32IsAlphaNum(codepoint) || codepoint == '_';
  return result;
}

DN_API DN_U32 DN_Utf32ToLower(DN_U32 codepoint)
{
  DN_U32 result = codepoint;
  if (result >= 'A' && result <= 'Z')
    result += 'a' - 'A';
  return result;
}

DN_API DN_U32 DN_Utf32ToUpper(DN_U32 codepoint)
{
  DN_U32 result = codepoint;
  if (result >= 'a' && result <= 'z')
    result -= 'a' - 'A';
  return result;
}

DN_API DN_USize DN_Utf32CodepointCountFromUtf8(DN_Str8 str, DN_CodepointCountFlags flags)
{
  DN_USize result = 0;

  if (DN_BitIsNotSet(flags, DN_CodepointCountFlags_SkipAnsiCode)) {
    DN_Utf32FromUtf8Iterator it = DN_ZeroInit;
    while (DN_Utf32FromUtf8Iterate(&it, DN_Utf32IterateDir_Forwards, str))
      ;
    result = it.codepoint_index;
  } else {
    // NOTE: Ansi SGR (Select Graphic Rendition) sequence handling
    // Format:             ESC [ parameter_bytes intermediate_bytes final_byte
    // Common examples:    \x1b[31m (red), \x1b[1;31m (bold red), \x1b[0m (reset)
    // Parameter bytes:    0x30-0x3F (digits and :;<=>?)
    // Intermediate bytes: 0x20-0x2F (space and !"#$%&'()*+,-./)
    // Final byte:         0x40-0x7E (@A-Z[\]^_`a-z{|}~)
    char const *p   = str.data;
    char const *end = DN_Str8End(str);
    while (p < end) {
      if (*p == '\x1b' && p + 1 < end && *(p + 1) == '[') { // Detect CSI sequence: ESC [
        p += 2;
        while (p < end && *p >= 0x30 && *p <= 0x3F)         // Skip parameter bytes (0x30-0x3F)
          p++;
        while (p < end && *p >= 0x20 && *p <= 0x2F)         // Skip intermediate bytes (0x20-0x2F)
          p++;
        if (p < end && *p >= 0x40 && *p <= 0x7E)            // Skip final byte (0x40-0x7E)
          p++;
        continue;
      }

      DN_Utf32FromResult decode = DN_Utf32FromUtf8Stream(DN_Str8FromPtr(p, end - p));
      if (!decode.success)
        break;
      p = decode.remaining.data;
      result++;
    }
  }

  return result;
}

DN_API DN_Str8 DN_Str8LineBreakAllocator(DN_Str8 src, DN_USize desired_width, DN_Str8 delimiter, DN_Str8LineBreakMode mode, DN_Allocator allocator)
{
  DN_TcScratch   scratch = DN_TcScratchBeginAllocator(&allocator, 1);
  DN_Str8Builder builder = DN_Str8BuilderFromArena(&scratch.arena);

  if (mode == DN_Str8LineBreakMode_AtWord) {
    char*   start = src.data;
    char*   end   = src.data;
    DN_Str8 it    = src;
    while (it.count) {
      DN_Str8             splitters[]      = {DN_Str8Lit(" "), DN_Str8Lit("\n")};
      DN_Str8BSplitResult split            = DN_Str8BSplitArray(it, splitters, DN_ArrayCountU(splitters));
      DN_USize            curr_line_length = end - start;

      // Handle explicit newlines in input
      if (split.input_index == 1 /*the newline*/) {
        if (curr_line_length == 0 && split.lhs.count)
          start = split.lhs.data;
        if (split.lhs.count)
          end = DN_Str8End(split.lhs);
        DN_Str8BuilderAppendRef(&builder, DN_Str8FromPtr(start, end - start));
        start = split.rhs.data;
        end   = split.rhs.data;
        it    = split.rhs;
        continue;
      }

      // Skip empty segments (multiple spaces, leading/trailing spaces)
      if (split.lhs.count == 0) {
        it = split.rhs;
        continue;
      }

      // First word on this line
      if (curr_line_length == 0) {
        start = split.lhs.data;
        end   = DN_Str8End(split.lhs);
        it    = split.rhs;
        continue;
      }

      // Check if adding this word (plus seperator space) would overflow
      DN_USize combined_length = curr_line_length + 1 + split.lhs.count;
      if (combined_length > desired_width) {
        // Commit current line, start new line with current word
        DN_Str8BuilderAppendRef(&builder, DN_Str8FromPtr(start, end - start));
        start = split.lhs.data;
        end   = DN_Str8End(split.lhs);
        it    = split.rhs;
      } else {
        // Add word to current line
        end = DN_Str8End(split.lhs);
        it  = split.rhs;
      }
    }

    // Append final line
    if (end > start)
      DN_Str8BuilderAppendRef(&builder, DN_Str8FromPtr(start, end - start));
  } else {
    DN_Str8 it = src;
    while (it.count) {
      DN_Str8 chunk = DN_Str8Subset(it, 0, desired_width);
      DN_Str8BuilderAppendRef(&builder, chunk);
      it = DN_Str8Advance(it, desired_width);
    }
  }

  DN_Str8 result = DN_Str8FromStr8BuilderDelimitAllocator(&builder, delimiter, allocator);
  DN_TcScratchEnd(&scratch);
  return result;
}

DN_API DN_Str8 DN_Str8LineBreakArena(DN_Str8 src, DN_USize desired_width, DN_Str8 delimiter, DN_Str8LineBreakMode mode,  DN_Arena *arena)
{
  DN_Str8 result = DN_Str8LineBreakAllocator(src, desired_width, delimiter, mode, DN_AllocatorFromArena(arena));
  return result;
}

DN_API DN_Str8 DN_Str8Table(DN_Str8 const *rows, DN_USize num_rows, DN_USize num_cols, DN_Str8TableFlags flags, DN_Arena *arena)
{
  DN_TcScratch scratch         = DN_TcScratchBeginArena(&arena, 1);
  DN_U16       col_widths[128] = DN_ZeroInit;
  for (DN_USize i = 0; i < num_cols; i++) {
    for (DN_USize j = 0; j < num_rows; j++) {
      DN_USize index = j * num_cols + i;
      col_widths[i]  = DN_Max(col_widths[i], (DN_U16)DN_Utf32CodepointCountFromUtf8(rows[index], DN_CodepointCountFlags_SkipAnsiCode));
    }
  }

  DN_Str8Builder builder = DN_Str8BuilderFromArena(&scratch.arena);
  DN_Str8BuilderAppendF(&builder, "+");
  for (DN_USize i = 0; i < num_cols; i++) {
    for (DN_USize j = 0; j < col_widths[i] + 2; j++)
      DN_Str8BuilderAppendF(&builder, "-");
    DN_Str8BuilderAppendF(&builder, "+");
  }
  DN_Str8BuilderAppendF(&builder, "\n");

  for (DN_USize i = 0; i < num_rows; i++) {
    DN_Str8BuilderAppendF(&builder, "|");
    for (DN_USize j = 0; j < num_cols; j++) {
      DN_USize index = (i * num_cols) + j;
      DN_Str8  item  = rows[index];
      DN_Str8BuilderAppendF(&builder, " %.*s", DN_Str8PrintFmt(item));
      DN_USize item_width = DN_Utf32CodepointCountFromUtf8(item, DN_CodepointCountFlags_SkipAnsiCode);
      for (DN_USize k = 0; k < col_widths[j] - item_width; k++)
        DN_Str8BuilderAppendF(&builder, " ");
      DN_Str8BuilderAppendF(&builder, " |");
    }
    DN_Str8BuilderAppendF(&builder, "\n");

    bool print_row_line = i == 0 && DN_BitIsSet(flags, DN_Str8TableFlags_HasHeader);
    if (!print_row_line)
      print_row_line = DN_BitIsSet(flags, DN_Str8TableFlags_RowLines);

    if (print_row_line && (i != num_rows - 1)) {
      DN_Str8BuilderAppendF(&builder, "+");
      for (DN_USize sub_i = 0; sub_i < num_cols; sub_i++) {
        for (DN_USize sub_j = 0; sub_j < col_widths[sub_i] + 2; sub_j++)
          DN_Str8BuilderAppendF(&builder, "-");
        DN_Str8BuilderAppendF(&builder, "+");
      }
      DN_Str8BuilderAppendF(&builder, "\n");
    }
  }

  DN_Str8BuilderAppendF(&builder, "+");
  for (DN_USize i = 0; i < num_cols; i++) {
    for (DN_USize j = 0; j < col_widths[i] + 2; j++)
      DN_Str8BuilderAppendF(&builder, "-");
    DN_Str8BuilderAppendF(&builder, "+");
  }

  DN_Str8 result = DN_Str8FromStr8BuilderArena(&builder, arena);
  DN_TcScratchEnd(&scratch);
  return result;
}

#if DN_WITH_STR8_AVX512F
DN_API DN_Str8FindResult DN_Str8FindStr8AVX512F(DN_Str8 string, DN_Str8 find)
{
  // NOTE: Algorithm as described in http://0x80.pl/articles/simd-strfind.html
  DN_Str8FindResult result = DN_ZeroInit;
  if (string.count == 0 || find.count == 0 || find.count > string.count)
    return result;

  __m512i const find_first_ch = _mm512_set1_epi8(find.data[0]);
  __m512i const find_last_ch  = _mm512_set1_epi8(find.data[find.count - 1]);

  DN_USize const search_size     = string.count - find.count;
  DN_USize       simd_iterations = search_size / sizeof(__m512i);
  char const    *ptr             = string.data;

  while (simd_iterations--) {
    __m512i find_first_ch_block = _mm512_loadu_si512(ptr);
    __m512i find_last_ch_block  = _mm512_loadu_si512(ptr + find.count - 1);

    // NOTE: AVX512F does not have a cmpeq so we use XOR to place a 0 bit
    // where matches are found.
    __m512i first_ch_matches = _mm512_xor_si512(find_first_ch_block, find_first_ch);

    // NOTE: We can combine the 2nd XOR and merge the 2 XOR results into one
    // operation using the ternarylogic intrinsic.
    //
    // A = first_ch_matches (find_first_ch_block ^ find_first_ch)
    // B = find_last_ch_block
    // C = find_last_ch
    //
    // ternarylogic op => A | (B ^ C) => 0b11110110 => 0xf6
    //
    // / A / B / C / B ^ C / A | (B ^ C) /
    // | 0 | 0 | 0 | 0     | 0           |
    // | 0 | 0 | 1 | 1     | 1           |
    // | 0 | 1 | 0 | 1     | 1           |
    // | 0 | 1 | 1 | 0     | 0           |
    // | 1 | 0 | 0 | 0     | 1           |
    // | 1 | 0 | 1 | 1     | 1           |
    // | 1 | 1 | 0 | 1     | 1           |
    // | 1 | 1 | 1 | 0     | 1           |

    __m512i ch_matches = _mm512_ternarylogic_epi32(first_ch_matches, find_last_ch_block, find_last_ch, 0xf6);

    // NOTE: Matches were XOR-ed and are hence indicated as zero so we mask
    // out which 32 bit elements in the vector had zero bytes. This uses a
    // bit twiddling trick
    // https://graphics.stanford.edu/~seander/bithacks.html#ZeroInWord
    __mmask16 zero_byte_mask = DN_ZeroInit;
    {
      const __m512i v01  = _mm512_set1_epi32(0x01010101u);
      const __m512i v80  = _mm512_set1_epi32(0x80808080u);
      const __m512i v1   = _mm512_sub_epi32(ch_matches, v01);
      const __m512i tmp1 = _mm512_ternarylogic_epi32(v1, ch_matches, v80, 0x20);
      zero_byte_mask     = _mm512_test_epi32_mask(tmp1, tmp1);
    }

    while (zero_byte_mask) {
      uint64_t const lsb_zero_pos = _tzcnt_u64(zero_byte_mask);
      char const    *base_ptr     = ptr + (4 * lsb_zero_pos);

      if (DN_Memcmp(base_ptr + 0, find.data, find.count) == 0) {
        result.found = true;
        result.index = base_ptr - string.data;
      } else if (DN_Memcmp(base_ptr + 1, find.data, find.count) == 0) {
        result.found = true;
        result.index = base_ptr - string.data + 1;
      } else if (DN_Memcmp(base_ptr + 2, find.data, find.count) == 0) {
        result.found = true;
        result.index = base_ptr - string.data + 2;
      } else if (DN_Memcmp(base_ptr + 3, find.data, find.count) == 0) {
        result.found = true;
        result.index = base_ptr - string.data + 3;
      }

      if (result.found) {
        result.start_to_before_match        = DN_Str8FromPtr(string.data, result.index);
        result.match                        = DN_Str8FromPtr(string.data + result.index, find.count);
        result.match_to_end_of_buffer       = DN_Str8FromPtr(result.match.data, string.count - result.index);
        result.after_match_to_end_of_buffer = DN_Str8Advance(result.match_to_end_of_buffer, find.count);
        return result;
      }

      zero_byte_mask = DN_BitClearNextLsb(zero_byte_mask);
    }

    ptr += sizeof(__m512i);
  }

  for (DN_USize index = ptr - string.data; index < string.count; index++) {
    DN_Str8 string_slice = DN_Str8Subset(string, index, find.count);
    if (DN_Str8Eq(string_slice, find)) {
      result.found                        = true;
      result.index                        = index;
      result.start_to_before_match        = DN_Str8FromPtr(string.data, index);
      result.match                        = DN_Str8FromPtr(string.data + index, find.count);
      result.match_to_end_of_buffer       = DN_Str8FromPtr(result.match.data, string.count - index);
      result.after_match_to_end_of_buffer = DN_Str8Advance(result.match_to_end_of_buffer, find.count);
      return result;
    }
  }

  return result;
}

DN_API DN_Str8FindResult DN_Str8FindLastStr8AVX512F(DN_Str8 string, DN_Str8 find)
{
  // NOTE: Algorithm as described in http://0x80.pl/articles/simd-strfind.html
  DN_Str8FindResult result = DN_ZeroInit;
  if (string.count == 0 || find.count == 0 || find.count > string.count)
    return result;

  __m512i const find_first_ch = _mm512_set1_epi8(find.data[0]);
  __m512i const find_last_ch  = _mm512_set1_epi8(find.data[find.count - 1]);

  DN_USize const search_size     = string.count - find.count;
  DN_USize       simd_iterations = search_size / sizeof(__m512i);
  char const    *ptr             = string.data + search_size + 1;

  while (simd_iterations--) {
    ptr -= sizeof(__m512i);
    __m512i find_first_ch_block = _mm512_loadu_si512(ptr);
    __m512i find_last_ch_block  = _mm512_loadu_si512(ptr + find.count - 1);

    // NOTE: AVX512F does not have a cmpeq so we use XOR to place a 0 bit
    // where matches are found.
    __m512i first_ch_matches = _mm512_xor_si512(find_first_ch_block, find_first_ch);

    // NOTE: We can combine the 2nd XOR and merge the 2 XOR results into one
    // operation using the ternarylogic intrinsic.
    //
    // A = first_ch_matches (find_first_ch_block ^ find_first_ch)
    // B = find_last_ch_block
    // C = find_last_ch
    //
    // ternarylogic op => A | (B ^ C) => 0b11110110 => 0xf6
    //
    // / A / B / C / B ^ C / A | (B ^ C) /
    // | 0 | 0 | 0 | 0     | 0           |
    // | 0 | 0 | 1 | 1     | 1           |
    // | 0 | 1 | 0 | 1     | 1           |
    // | 0 | 1 | 1 | 0     | 0           |
    // | 1 | 0 | 0 | 0     | 1           |
    // | 1 | 0 | 1 | 1     | 1           |
    // | 1 | 1 | 0 | 1     | 1           |
    // | 1 | 1 | 1 | 0     | 1           |

    __m512i ch_matches = _mm512_ternarylogic_epi32(first_ch_matches, find_last_ch_block, find_last_ch, 0xf6);

    // NOTE: Matches were XOR-ed and are hence indicated as zero so we mask
    // out which 32 bit elements in the vector had zero bytes. This uses a
    // bit twiddling trick
    // https://graphics.stanford.edu/~seander/bithacks.html#ZeroInWord
    __mmask16 zero_byte_mask = DN_ZeroInit;
    {
      const __m512i v01  = _mm512_set1_epi32(0x01010101u);
      const __m512i v80  = _mm512_set1_epi32(0x80808080u);
      const __m512i v1   = _mm512_sub_epi32(ch_matches, v01);
      const __m512i tmp1 = _mm512_ternarylogic_epi32(v1, ch_matches, v80, 0x20);
      zero_byte_mask     = _mm512_test_epi32_mask(tmp1, tmp1);
    }

    while (zero_byte_mask) {
      uint64_t const lsb_zero_pos = _tzcnt_u64(zero_byte_mask);
      char const    *base_ptr     = ptr + (4 * lsb_zero_pos);

      if (DN_Memcmp(base_ptr + 0, find.data, find.count) == 0) {
        result.found = true;
        result.index = base_ptr - string.data;
      } else if (DN_Memcmp(base_ptr + 1, find.data, find.count) == 0) {
        result.found = true;
        result.index = base_ptr - string.data + 1;
      } else if (DN_Memcmp(base_ptr + 2, find.data, find.count) == 0) {
        result.found = true;
        result.index = base_ptr - string.data + 2;
      } else if (DN_Memcmp(base_ptr + 3, find.data, find.count) == 0) {
        result.found = true;
        result.index = base_ptr - string.data + 3;
      }

      if (result.found) {
        result.start_to_before_match  = DN_Str8FromPtr(string.data, result.index);
        result.match                  = DN_Str8FromPtr(string.data + result.index, find.count);
        result.match_to_end_of_buffer = DN_Str8FromPtr(result.match.data, string.count - result.index);
        return result;
      }

      zero_byte_mask = DN_BitClearNextLsb(zero_byte_mask);
    }
  }

  for (DN_USize index = ptr - string.data - 1; index < string.count; index--) {
    DN_Str8 string_slice = DN_Str8Subset(string, index, find.count);
    if (DN_Str8Eq(string_slice, find)) {
      result.found                  = true;
      result.index                  = index;
      result.start_to_before_match  = DN_Str8FromPtr(string.data, index);
      result.match                  = DN_Str8FromPtr(string.data + index, find.count);
      result.match_to_end_of_buffer = DN_Str8FromPtr(result.match.data, string.count - index);
      return result;
    }
  }

  return result;
}

DN_API DN_Str8BSplitResult DN_Str8BSplitAVX512F(DN_Str8 string, DN_Str8 find)
{
  DN_Str8BSplitResult result      = DN_ZeroInit;
  DN_Str8FindResult        find_result = DN_Str8FindAVX512F(string, find);
  if (find_result.found) {
    result.lhs.data = string.data;
    result.lhs.count = find_result.index;
    result.rhs      = DN_Str8Advance(find_result.match_to_end_of_buffer, find.count);
  } else {
    result.lhs = string;
  }

  return result;
}

DN_API DN_Str8BSplitResult DN_Str8BSplitLastAVX512F(DN_Str8 string, DN_Str8 find)
{
  DN_Str8BSplitResult result      = DN_ZeroInit;
  DN_Str8FindResult   find_result = DN_Str8FindLastAVX512F(string, find);
  if (find_result.found) {
    result.lhs.data = string.data;
    result.lhs.count = find_result.index;
    result.rhs      = DN_Str8Advance(find_result.match_to_end_of_buffer, find.count);
  } else {
    result.lhs = string;
  }

  return result;
}

DN_API DN_USize DN_Str8SplitAVX512F(DN_Str8 string, DN_Str8 delimiter, DN_Str8 *splits, DN_USize splits_count, DN_Str8SplitFlags flags)
{
  DN_USize result = 0; // The number of splits in the actual string.
  if (string.count == 0 || delimiter.count == 0 || delimiter.count <= 0)
    return result;

  DN_Str8BSplitResult split = DN_ZeroInit;
  DN_Str8             first = string;
  do {
    split = DN_Str8BSplitAVX512F(first, delimiter);
    if (split.lhs.count || DN_BitIsNotSet(flags, DN_Str8SplitFlags_ExcludeEmptyStrings)) {
      if (splits && result < splits_count)
        splits[result] = split.lhs;
      result++;
    }
    first = split.rhs;
  } while (first.count);

  return result;
}

DN_API DN_Str8Slice DN_Str8SplitAllocAVX512F(DN_Arena *arena, DN_Str8 string, DN_Str8 delimiter, DN_Str8SplitFlags flags)
{
  DN_Str8Slice result               = DN_ZeroInit;
  DN_USize     splits_required      = DN_Str8SplitAVX512F(string, delimiter, /*splits*/ NULL, /*count*/ 0, flags);
  result.data                       = DN_ArenaNewArray(arena, DN_Str8, splits_required, DN_ZMem_No);
  if (result.data) {
    result.count = DN_Str8SplitAVX512F(string, delimiter, result.data, splits_required, flags);
    DN_Assert(splits_required == result.count);
  }
  return result;
}
#endif // DN_STR8_AVX512F

DN_API DN_Str8 DN_Str8SliceRender(DN_Str8Slice slice, DN_Str8 seperator, DN_Arena *arena)
{
  DN_Str8 result = DN_ZeroInit;
  if (!arena)
    return result;

  DN_USize total_size = 0;
  for (DN_USize index = 0; index < slice.count; index++) {
    if (index)
      total_size += seperator.count;
    DN_Str8 item = slice.data[index];
    total_size += item.count;
  }

  result = DN_Str8AllocArena(total_size, DN_ZMem_No, arena);
  if (result.data) {
    DN_USize write_index = 0;
    for (DN_USize index = 0; index < slice.count; index++) {
      if (index) {
        DN_Memcpy(result.data + write_index, seperator.data, seperator.count);
        write_index += seperator.count;
      }
      DN_Str8 item = slice.data[index];
      DN_Memcpy(result.data + write_index, item.data, item.count);
      write_index += item.count;
    }
  }

  return result;
}

DN_API DN_Str8 DN_Str8RenderSpaceSep(DN_Str8Slice slice, DN_Arena *arena)
{
  DN_Str8 result = DN_Str8SliceRender(slice, DN_Str8Lit(" "), arena);
  return result;
}

DN_API int DN_Str8CompareNatural(DN_Str8 lhs, DN_Str8 rhs, DN_Str8EqCase eq_case)
{
  const char *lhs_it = lhs.data;
  const char *rhs_it = rhs.data;
  const char *lhs_end = lhs.data + lhs.count;
  const char *rhs_end = rhs.data + rhs.count;

  while (lhs_it < lhs_end && rhs_it < rhs_end) {
    // NOTE: Skip leading spaces
    while (lhs_it < lhs_end && DN_CharIsWhitespace(*lhs_it))
      lhs_it++;
    while (rhs_it < rhs_end && DN_CharIsWhitespace(*rhs_it))
      rhs_it++;

    if (lhs_it >= lhs_end || rhs_it >= rhs_end)
      break;

    // NOTE: Check if current positions are digits
    if (DN_CharIsDigit(*lhs_it) && DN_CharIsDigit(*rhs_it)) {
      // NOTE: Extract full number from lhs
      DN_U64 lhs_num = 0;
      while (lhs_it < lhs_end && DN_CharIsDigit(*lhs_it)) {
        lhs_num = lhs_num * 10 + (*lhs_it - '0');
        lhs_it++;
      }

      // NOTE: Extract full number from rhs
      DN_U64 rhs_num = 0;
      while (rhs_it < rhs_end && DN_CharIsDigit(*rhs_it)) {
        rhs_num = rhs_num * 10 + (*rhs_it - '0');
        rhs_it++;
      }

      if (lhs_num != rhs_num)
        return (lhs_num < rhs_num) ? -1 : 1;
    } else {
      // NOTE: Compare non-digit characters
      char lhs_ch = *lhs_it;
      char rhs_ch = *rhs_it;

      if (eq_case == DN_Str8EqCase_Insensitive) {
        if (DN_CharIsAlphabet(lhs_ch))
          lhs_ch = DN_CharToLower(lhs_ch);
        if (DN_CharIsAlphabet(rhs_ch))
          rhs_ch = DN_CharToLower(rhs_ch);
      }

      if (lhs_ch != rhs_ch)
        return (lhs_ch < rhs_ch) ? -1 : 1;
      lhs_it++;
      rhs_it++;
    }
  }

  // NOTE: One string is prefix of other; shorter comes first
  if (lhs_it < lhs_end)
    return 1;
  if (rhs_it < rhs_end)
    return -1;
  return 0;
}

DN_API int DN_Str8CompareLexicographic(DN_Str8 lhs, DN_Str8 rhs, DN_Str8EqCase eq_case)
{
  const char *lhs_it  = lhs.data;
  const char *rhs_it  = rhs.data;
  const char *lhs_end = lhs.data + lhs.count;
  const char *rhs_end = rhs.data + rhs.count;

  while (lhs_it < lhs_end && rhs_it < rhs_end) {
      char lhs_ch = *lhs_it;
      char rhs_ch = *rhs_it;
      if (eq_case == DN_Str8EqCase_Insensitive) {
        if (DN_CharIsAlphabet(lhs_ch))
          lhs_ch = DN_CharToLower(lhs_ch);
        if (DN_CharIsAlphabet(rhs_ch))
          rhs_ch = DN_CharToLower(rhs_ch);
      }
      if (lhs_ch != rhs_ch)
        return (lhs_ch < rhs_ch) ? -1 : 1;
      lhs_it++;
      rhs_it++;
  }

  // NOTE: One string is prefix of other; shorter comes first
  if (lhs.count < rhs.count)
    return -1;
  if (rhs.count < lhs.count)
    return 1;
  return 0;
}

DN_API DN_Str8x16 DN_Str8x16FromFmt(DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x16 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8x16 DN_Str8x16FromFmtVArena(DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_Str8x16 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  return result;
}

DN_API DN_Str8x32 DN_Str8x32FromFmt(DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x32 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8x32 DN_Str8x32FromFmtVArena(DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_Str8x32 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  return result;
}

DN_API DN_Str8x64 DN_Str8x64FromFmt(DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x64 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8x64 DN_Str8x64FromFmtV(DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_Str8x64 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  return result;
}

DN_API DN_Str8x128 DN_Str8x128FromFmt(DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x128 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8x128 DN_Str8x128FromFmtVArena(DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_Str8x128 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  return result;
}

DN_API DN_Str8x256 DN_Str8x256FromFmt(DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x256 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8x256 DN_Str8x256FromFmtVArena(DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_Str8x256 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  return result;
}

DN_API DN_Str8x512 DN_Str8x512FromFmt(DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x512 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8x512 DN_Str8x512FromFmtVArena(DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_Str8x512 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  return result;
}

DN_API DN_Str8x1024 DN_Str8x1024FromFmt(DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x1024 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8x1024 DN_Str8x1024FromFmtVArena(DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_Str8x1024 result = DN_ZeroInit;
  DN_FmtVAppend(result.data, &result.count, sizeof(result.data), fmt, args);
  return result;
}

DN_API void DN_Str8x16AppendFmt(DN_Str8x16 *str, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x16AppendFmtV(str, fmt, args);
  va_end(args);
}

DN_API void DN_Str8x16AppendFmtV(DN_Str8x16 *str, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_FmtVAppend(str->data, &str->count, sizeof(str->data), fmt, args);
}

DN_API void DN_Str8x32AppendFmt(DN_Str8x32 *str, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x32AppendFmtV(str, fmt, args);
  va_end(args);
}

DN_API void DN_Str8x32AppendFmtV(DN_Str8x32 *str, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_FmtVAppend(str->data, &str->count, sizeof(str->data), fmt, args);
}

DN_API void DN_Str8x64AppendFmt(DN_Str8x64 *str, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x64AppendFmtV(str, fmt, args);
  va_end(args);
}

DN_API void DN_Str8x64AppendFmtV(DN_Str8x64 *str, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_FmtVAppend(str->data, &str->count, sizeof(str->data), fmt, args);
}

DN_API void DN_Str8x128AppendFmt(DN_Str8x128 *str, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x128AppendFmtV(str, fmt, args);
  va_end(args);
}

DN_API void DN_Str8x128AppendFmtV(DN_Str8x128 *str, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_FmtVAppend(str->data, &str->count, sizeof(str->data), fmt, args);
}

DN_API void DN_Str8x256AppendFmt(DN_Str8x256 *str, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x256AppendFmtV(str, fmt, args);
  va_end(args);
}

DN_API void DN_Str8x256AppendFmtV(DN_Str8x256 *str, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_FmtVAppend(str->data, &str->count, sizeof(str->data), fmt, args);
}

DN_API void DN_Str8x512AppendFmt(DN_Str8x512 *str, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x512AppendFmtV(str, fmt, args);
  va_end(args);
}

DN_API void DN_Str8x512AppendFmtV(DN_Str8x512 *str, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_FmtVAppend(str->data, &str->count, sizeof(str->data), fmt, args);
}

DN_API void DN_Str8x1024AppendFmt(DN_Str8x1024 *str, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8x1024AppendFmtV(str, fmt, args);
  va_end(args);
}

DN_API void DN_Str8x1024AppendFmtV(DN_Str8x1024 *str, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_FmtVAppend(str->data, &str->count, sizeof(str->data), fmt, args);
}

DN_API DN_Str8x32 DN_Str8x32FromU64(DN_U64 val, char seperator)
{
  DN_Str8x32 result     = DN_ZeroInit;
  DN_Str8x32 temp       = DN_Str8x32FromFmt("%" PRIu64, val);
  DN_USize   temp_index = 0;

  // NOTE: Write the digits the first, up to [0, 2] digits that do not need a thousandth seperator
  DN_USize   range_without_seperator = temp.count % 3;
  for (; temp_index < range_without_seperator; temp_index++)
    result.data[result.count++] = temp.data[temp_index];

  // NOTE: Write the subsequent digits and every 3rd digit, add the seperator
  DN_USize   digit_counter = 0;
  for (; temp_index < temp.count; temp_index++, digit_counter++) {
    if (seperator && temp_index && (digit_counter % 3 == 0))
      result.data[result.count++] = seperator;
    result.data[result.count++] = temp.data[temp_index];
  }
  return result;
}



DN_API bool DN_Str16Eq(DN_Str16 lhs, DN_Str16 rhs)
{
  if (lhs.count != rhs.count)
      return false;
  bool result = (DN_Memcmp(lhs.data, rhs.data, lhs.count) == 0);
  return result;
}


DN_API DN_Str16 DN_Str16SliceRender(DN_Str16Slice slice, DN_Str16 seperator, DN_Arena *arena)
{
  DN_Str16 result = DN_ZeroInit;
  if (!arena)
    return result;

  DN_USize total_size = 0;
  for (DN_USize index = 0; index < slice.count; index++) {
    if (index)
      total_size += seperator.count;
    DN_Str16 item = slice.data[index];
    total_size += item.count;
  }

  result = DN_Literal(DN_Str16){DN_ArenaNewArray(arena, wchar_t, total_size + 1, DN_ZMem_No), total_size};
  if (result.data) {
    DN_USize write_index = 0;
    for (DN_USize index = 0; index < slice.count; index++) {
      if (index) {
        DN_Memcpy(result.data + write_index, seperator.data, seperator.count * sizeof(result.data[0]));
        write_index += seperator.count;
      }
      DN_Str16 item = slice.data[index];
      DN_Memcpy(result.data + write_index, item.data, item.count * sizeof(result.data[0]));
      write_index += item.count;
    }
  }

  result.data[total_size] = 0;
  return result;
}

DN_API DN_Str16 DN_Str16RenderSpaceSep(DN_Str16Slice slice, DN_Arena *arena)
{
  DN_Str16 result = DN_Str16SliceRender(slice, DN_Str16Lit(L" "), arena);
  return result;
}

DN_API DN_Str8Builder DN_Str8BuilderFromArena(DN_Arena *arena)
{
  DN_Str8Builder result = DN_ZeroInit;
  result.arena          = arena;
  return result;
}

DN_API DN_Str8Builder DN_Str8BuilderFromStr8PtrRef(DN_Arena *arena, DN_Str8 const *strings, DN_USize count)
{
  DN_Str8Builder result = DN_Str8BuilderFromArena(arena);
  DN_Str8BuilderAppendArrayRef(&result, strings, count);
  return result;
}

DN_API DN_Str8Builder DN_Str8BuilderFromStr8PtrCopy(DN_Arena *arena, DN_Str8 const *strings, DN_USize count)
{
  DN_Str8Builder result = DN_Str8BuilderFromArena(arena);
  DN_Str8BuilderAppendArrayCopy(&result, strings, count);
  return result;
}

DN_API DN_Str8Builder DN_Str8BuilderFromBuilder(DN_Arena *arena, DN_Str8Builder const *builder)
{
  DN_Str8Builder result = DN_Str8BuilderFromArena(arena);
  DN_Str8BuilderAppendBuilderCopy(&result, builder);
  return result;
}

DN_API bool DN_Str8BuilderAddArrayRef(DN_Str8Builder *builder, DN_Str8 const *strings, DN_USize count, DN_AddType add)
{
  if (!builder)
    return false;

  if (!strings || count <= 0)
    return true;

  // NOTE: Allocate the links
  DN_Str8Link *links = DN_ArenaNewArrayNoZ(builder->arena, DN_Str8Link, count);
  if (!links)
    return false;

  if (add == DN_AddType_Prepend) {
    for (DN_USize index = count; index; index--) {
      DN_Str8      string = strings[index - 1];
      DN_Str8Link *link   = links + (index - 1);
      link->string        = string;
      DN_ListLinkedAdd(DN_Str8Link, builder->head, builder->tail, next, prev, link, add);
      builder->string_size += string.count;
    }
  } else {
    for (DN_ForIndexU(index, count)) {
      DN_Str8      string = strings[index];
      DN_Str8Link *link   = links + index;
      link->string        = string;
      DN_ListLinkedAdd(DN_Str8Link, builder->head, builder->tail, next, prev, link, add);
      builder->string_size += string.count;
    }
  }

  builder->count += count;
  return true;
}

DN_API bool DN_Str8BuilderAddArrayCopy(DN_Str8Builder *builder, DN_Str8 const *strings, DN_USize count, DN_AddType add)
{
  if (!builder)
    return false;

  if (!strings || count <= 0)
    return true;

  bool     result       = true;
  DN_U64   arena_p      = DN_MemListPos(builder->arena->mem);
  DN_Str8 *strings_copy = DN_ArenaNewArrayNoZ(builder->arena, DN_Str8, count);
  if (strings_copy) {
    for (DN_ForIndexU(index, count)) {
      strings_copy[index] = DN_Str8FromStr8Arena(strings[index], builder->arena);
      if (!strings_copy[index].data) {
        result = false;
        break;
      }

      if (strings_copy[index].count != strings[index].count) {
        result = false;
        break;
      }
    }
  } else {
    result = false;
  }

  if (result)
    result = DN_Str8BuilderAddArrayRef(builder, strings_copy, count, add);
  else
    DN_MemListPopTo(builder->arena->mem, arena_p);
  return result;
}

DN_API bool DN_Str8BuilderAddFV(DN_Str8Builder *builder, DN_AddType add, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_U64  arena_p = DN_MemListPos(builder->arena->mem);
  DN_Str8 string  = DN_Str8FmtVArena(builder->arena, fmt, args);
  bool    result  = DN_Str8BuilderAddArrayRef(builder, &string, 1, add);
  if (!result)
    DN_MemListPopTo(builder->arena->mem, arena_p);
  return result;
}

DN_API bool DN_Str8BuilderAppendRef(DN_Str8Builder *builder, DN_Str8 string)
{
  bool result = DN_Str8BuilderAddArrayRef(builder, &string, 1, DN_AddType_Append);
  return result;
}

DN_API bool DN_Str8BuilderAppendCopy(DN_Str8Builder *builder, DN_Str8 string)
{
  bool result = DN_Str8BuilderAddArrayCopy(builder, &string, 1, DN_AddType_Append);
  return result;
}

DN_API bool DN_Str8BuilderAppendF(DN_Str8Builder *builder, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  bool result = DN_Str8BuilderAppendFV(builder, fmt, args);
  va_end(args);
  return result;
}

DN_API bool DN_Str8BuilderAppendBytesRef(DN_Str8Builder *builder, void const *ptr, DN_USize count)
{
  DN_Str8 input  = DN_Str8FromPtr(ptr, count);
  bool    result = DN_Str8BuilderAppendRef(builder, input);
  return result;
}

DN_API bool DN_Str8BuilderAppendBytesCopy(DN_Str8Builder *builder, void const *ptr, DN_USize count)
{
  DN_Str8 input  = DN_Str8FromPtr(ptr, count);
  bool    result = DN_Str8BuilderAppendCopy(builder, input);
  return result;
}

static bool DN_Str8BuilderAppendBuilder_(DN_Str8Builder *dest, DN_Str8Builder const *src, bool copy)
{
  if (!dest)
    return false;
  if (!src || src->string_size == 0)
    return true;

  DN_Assert(dest != src);
  DN_Arena     arena  = DN_ArenaTempBeginFromArena(dest->arena);
  DN_Str8Link *links  = DN_ArenaNewArrayNoZ(&arena, DN_Str8Link, src->count);
  bool         result = true;
  if (links) {
    DN_Str8Link *first      = NULL;
    DN_Str8Link *last       = NULL;
    DN_USize     link_index = 0;
    for (DN_Str8Link const *it = src->head; it; it = it->next) {
      DN_Str8Link *link = links + link_index++;
      link->string      = it->string;
      if (copy) {
        link->string = DN_Str8FromStr8Arena(it->string, &arena);
        if (link->string.count != it->string.count) {
          result = false;
          break;
        }
      }
      DN_ListLinkedAppend(DN_Str8Link, first, last, next, prev, link);
    }

    if (result) {

      // NOTE: Our link listed append macro has various list integrity checks, we can't append a
      // link that has its next pointer set, so we manually append one by one and ensure the links
      // are NULL-ed out before using the macro.
      DN_Str8Link *ptr = first;
      while (ptr) {
        DN_Str8Link *it = ptr;
        ptr             = ptr->next;
        it->next        = it->prev = NULL;
        DN_ListLinkedAppend(DN_Str8Link, dest->head, dest->tail, next, prev, it);
      }

      dest->count       += src->count;
      dest->string_size += src->string_size;
    }
  } else {
    result = false;
  }
  DN_ArenaTempEnd(&arena, result ? DN_ArenaReset_No : DN_ArenaReset_Yes);
  return result;
}

DN_API bool DN_Str8BuilderAppendBuilderRef(DN_Str8Builder *dest, DN_Str8Builder const *src)
{
  bool result = DN_Str8BuilderAppendBuilder_(dest, src, false);
  return result;
}

DN_API bool DN_Str8BuilderAppendBuilderCopy(DN_Str8Builder *dest, DN_Str8Builder const *src)
{
  bool result = DN_Str8BuilderAppendBuilder_(dest, src, true);
  return result;
}

DN_API bool DN_Str8BuilderPrependRef(DN_Str8Builder *builder, DN_Str8 string)
{
  bool result = DN_Str8BuilderAddArrayRef(builder, &string, 1, DN_AddType_Prepend);
  return result;
}

DN_API bool DN_Str8BuilderPrependCopy(DN_Str8Builder *builder, DN_Str8 string)
{
  bool result = DN_Str8BuilderAddArrayCopy(builder, &string, 1, DN_AddType_Prepend);
  return result;
}

DN_API bool DN_Str8BuilderPrependF(DN_Str8Builder *builder, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  bool result = DN_Str8BuilderPrependFV(builder, fmt, args);
  va_end(args);
  return result;
}

DN_API bool DN_Str8BuilderErase(DN_Str8Builder *builder, DN_Str8 string)
{
  bool result = false;
  for (DN_Str8Link *it = builder->head; !result && it; it = it->next) {
    if (!DN_Str8EqSensitive(it->string, string))
      continue;
    result                = true;
    builder->string_size -= string.count;
    builder->count       -= 1;
    // NOTE: This leaks the memory but string builder only uses arena's which can't granularly
    // free links anyway so that's fine.
    DN_ListLinkedDetach(DN_Str8Link, builder->head, builder->tail, next, prev, it);
  }
  return result;
}

DN_API DN_Str8 DN_Str8FromStr8BuilderAllocator(DN_Str8Builder const *builder, DN_Allocator allocator)
{
  DN_Str8 result = DN_Str8FromStr8BuilderDelimitAllocator(builder, DN_Str8Lit(""), allocator);
  return result;
}

DN_API DN_Str8 DN_Str8FromStr8BuilderArena(DN_Str8Builder const *builder, DN_Arena *arena)
{
  DN_Str8 result = DN_Str8FromStr8BuilderAllocator(builder, DN_AllocatorFromArena(arena));
  return result;
}

DN_API DN_Str8 DN_Str8FromStr8BuilderDelimitAllocator(DN_Str8Builder const *builder, DN_Str8 delimiter, DN_Allocator allocator)
{
  DN_Str8 result = DN_ZeroInit;
  if (!builder || builder->string_size <= 0 || builder->count <= 0)
    return result;

  DN_USize count_for_delimiter = delimiter.count ? ((builder->count - 1) * delimiter.count) : 0;
  result                      = DN_Str8AllocAllocator(builder->string_size + count_for_delimiter, DN_ZMem_No, allocator);
  if (!result.data)
    return result;

  DN_USize write_count = 0;
  for (DN_Str8Link *link = builder->head; link; link = link->next) {
    DN_Memcpy(result.data + write_count, link->string.data, link->string.count);
    write_count += link->string.count;
    if (link->next && delimiter.count) {
      DN_Memcpy(result.data + write_count, delimiter.data, delimiter.count);
      write_count += delimiter.count;
    }
  }

  result.data[write_count] = 0;
  DN_Assert(write_count == builder->string_size + count_for_delimiter);
  return result;
}

DN_API DN_Str8 DN_Str8FromStr8BuilderDelimitArena(DN_Str8Builder const *builder, DN_Str8 delimiter, DN_Arena *arena)
{
  DN_Str8 result = DN_Str8FromStr8BuilderDelimitAllocator(builder, delimiter, DN_AllocatorFromArena(arena));
  return result;
}

DN_API bool DN_PathAddRef(DN_Path *path, DN_Str8 add, DN_Arena *arena)
{
  if (!arena || !path)
    return false;

  if (add.count == 0)
    return true;

  DN_Str8 const delimiter_array[] = {
      DN_Str8Lit("\\"),
      DN_Str8Lit("/")};

  if (path->links_size == 0)
    path->has_prefix_path_seperator = (add.data[0] == '/');

  for (;;) {
    DN_Str8BSplitResult delimiter = DN_Str8BSplitArray(add, delimiter_array, DN_ArrayCountU(delimiter_array));
    for (; delimiter.lhs.data; delimiter = DN_Str8BSplitArray(delimiter.rhs, delimiter_array, DN_ArrayCountU(delimiter_array))) {
      if (delimiter.lhs.count <= 0)
        continue;

      DN_Str8Link *link = DN_ArenaNew(arena, DN_Str8Link, DN_ZMem_Yes);
      if (!link)
        return false;

      DN_ListLinkedAppend(DN_Str8Link, path->head, path->tail, next, prev, link);
      link->string       = delimiter.lhs;
      path->links_size  += 1;
      path->string_size += delimiter.lhs.count;
    }

    if (!delimiter.lhs.data)
      break;
  }

  return true;
}

DN_API bool DN_PathAdd(DN_Path *path, DN_Str8 add, DN_Arena *arena)
{
  DN_Str8 copy   = DN_Str8FromStr8Arena(add, arena);
  bool    result = copy.count ? DN_PathAddRef(path, copy, arena) : true;
  return result;
}

DN_API bool DN_PathAddF(DN_Path *path, DN_Arena *arena, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8 add = DN_Str8FmtVArena(arena, fmt, args);
  va_end(args);
  bool result = DN_PathAddRef(path, add, arena);
  return result;
}

DN_API bool DN_PathPop(DN_Path *path)
{
  if (!path)
    return false;

  if (path->tail) {
    DN_Assert(path->head);
    path->links_size -= 1;
    path->string_size -= path->tail->string.count;
    path->tail = path->tail->prev;
    if (path->tail)
      path->tail->next = NULL;
    else
      path->head = NULL;
  } else {
    DN_Assert(!path->head);
  }

  return true;
}

DN_API DN_Str8Path DN_Str8PathFromPath(DN_Path const *path, DN_Str8 path_seperator, DN_Allocator allocator)
{
  DN_Str8Path result = DN_ZeroInit;
  if (!path || path->links_size <= 0)
    return result;

  // NOTE: Each link except the last one needs the path seperator appended to it, '/' or '\\'
  DN_USize string_size = (path->has_prefix_path_seperator ? path_seperator.count : 0) + path->string_size + ((path->links_size - 1) * path_seperator.count);
  result.value         = DN_Str8AllocAllocator(string_size, DN_ZMem_No, allocator);
  if (result.value.data) {
    char *dest = result.value.data;
    if (path->has_prefix_path_seperator) {
      DN_Memcpy(dest, path_seperator.data, path_seperator.count);
      dest += path_seperator.count;
    }

    for (DN_Str8Link *link = path->head; link; link = link->next) {
      DN_Str8 string = link->string;
      DN_Memcpy(dest, string.data, string.count);
      dest += string.count;

      if (link != path->tail) {
        DN_Memcpy(dest, path_seperator.data, path_seperator.count);
        dest += path_seperator.count;
      }
    }

    result.value.data[string_size] = 0;
    result.file_name               = DN_Str8FileNameFromPath(result.value);
    result.file_ext                = DN_Str8FileExtension(result.file_name);
    result.file_name_no_ext        = DN_Str8TrimSuffixSensitive(DN_Str8TrimSuffixSensitive(result.file_name, result.file_ext), DN_Str8Lit("."));
    result.directory               = DN_Str8FileDirectoryFromPath(result.value);
  }
  return result;
}

DN_API DN_Str8Path DN_Str8PathFmtVArena(DN_Str8 path_seperator, DN_Arena *arena, char const *fmt, va_list args)
{
  DN_TcScratch scratch   = DN_TcScratchBeginArena(&arena, 1);
  DN_Str8 path           = DN_Str8FmtVArena(arena, fmt, args);
  DN_Path fs_path        = DN_ZeroInit;
  DN_PathAddRef(&fs_path, path, &scratch.arena);
  DN_Allocator allocator = DN_AllocatorFromArena(arena);
  DN_Str8Path  result    = DN_Str8PathFromPath(&fs_path, path_seperator, allocator);
  DN_TcScratchEnd(&scratch);
  return result;
}

DN_API DN_Str8Path DN_Str8PathFmtArena(DN_Str8 path_seperator, DN_Arena *arena, DN_FMT_ATTRIB char const *fmt, ...)
{
  DN_TcScratch scratch = DN_TcScratchBeginArena(&arena, 1);
  va_list args;
  va_start(args, fmt);
  DN_Str8 path = DN_Str8FmtVArena(arena, fmt, args);
  va_end(args);

  DN_Path fs_path = DN_ZeroInit;
  DN_PathAddRef(&fs_path, path, &scratch.arena);

  DN_Allocator allocator = DN_AllocatorFromArena(arena);
  DN_Str8Path  result    = DN_Str8PathFromPath(&fs_path, path_seperator, allocator);
  DN_TcScratchEnd(&scratch);
  return result;
}

DN_API DN_Str8Path DN_Str8PathFmtVPool(DN_Str8 path_seperator, DN_Pool *pool, char const *fmt, va_list args)
{
  DN_TcScratch scratch = DN_TcScratchBeginArena(&pool->arena, 1);
  DN_Str8 path         = DN_Str8FmtVPool(pool, fmt, args);
  DN_Path fs_path      = DN_ZeroInit;
  DN_PathAddRef(&fs_path, path, &scratch.arena);
  DN_Allocator allocator = DN_AllocatorFromPool(pool);
  DN_Str8Path  result    = DN_Str8PathFromPath(&fs_path, path_seperator, allocator);
  DN_TcScratchEnd(&scratch);
  return result;
}

DN_API DN_Str8Path DN_Str8PathFmtPool(DN_Str8 path_seperator, DN_Pool *pool, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8Path result = DN_Str8PathFmtVPool(path_seperator, pool, fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8Path DN_Str8PathFmtOsPool(DN_Pool *pool, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8Path result = DN_Str8PathFmtVPool(DN_OsPathSeperatorStr8, pool, fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8Path DN_Str8PathFmtOsArena(DN_Arena *arena, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8Path result = DN_Str8PathFmtVArena(DN_OsPathSeperatorStr8, arena, fmt, args);
  va_end(args);
  return result;
}

DN_API DN_USize DN_Utf8FromUtf32(DN_U8 utf8[4], DN_U32 codepoint)
{
  // NOTE: Table from https://www.reedbeta.com/blog/programmers-intro-to-unicode/
  // ----------------------------------------+----------------------------+--------------------+
  // UTF-8 (binary)                          | Code point (binary)        | Range              |
  // ----------------------------------------+----------------------------+--------------------+
  // 0xxx'xxxx                               |                   xxx'xxxx | U+0000  - U+007F   |
  // 110x'xxxx 10yy'yyyy                     |              xxx'xxyy'yyyy | U+0080  - U+07FF   |
  // 1110'xxxx 10yy'yyyy 10zz'zzzz           |        xxxx'yyyy'yyzz'zzzz | U+0800  - U+FFFF   |
  // 11110xxx 10yy'yyyy 10zz'zzzz 10ww'wwww | x'xxyy'yyyy'zzzz'zzww'wwww | U+10000 - U+10FFFF |
  // ----------------------------------------+----------------------------+--------------------+

  if (codepoint >= 0xD800 && codepoint <= 0xDFFF)
    return 0; // Unicode scalar values exclude the surrogate range

  if (codepoint <= 0x7F) {
    utf8[0] = DN_Cast(DN_U8) codepoint;
    return 1;
  }

  if (codepoint <= 0b011111111111) {
    utf8[0] = (0b11000000 | ((codepoint >> 6) & 0b011111)); // x
    utf8[1] = (0b10000000 | ((codepoint >> 0) & 0b111111)); // y
    return 2;
  }

  if (codepoint <= 0b1111111111111111) {
    utf8[0] = (0b11100000 | ((codepoint >> 12) & 0b001111)); // x
    utf8[1] = (0b10000000 | ((codepoint >> 6) & 0b111111));  // y
    utf8[2] = (0b10000000 | ((codepoint >> 0) & 0b111111));  // z
    return 3;
  }

  if (codepoint <= 0x10FFFF) {
    utf8[0] = (0b11110000 | ((codepoint >> 18) & 0b000111)); // x
    utf8[1] = (0b10000000 | ((codepoint >> 12) & 0b111111)); // y
    utf8[2] = (0b10000000 | ((codepoint >> 6) & 0b111111));  // z
    utf8[3] = (0b10000000 | ((codepoint >> 0) & 0b111111));  // w
    return 4;
  }

  return 0;
}

DN_API DN_USize DN_Utf16FromUtf32(DN_U16 utf16[2], DN_U32 codepoint)
{
  // NOTE: Table from https://www.reedbeta.com/blog/programmers-intro-to-unicode/
  // ----------------------------------------+------------------------------------+------------------+
  // UTF-16 (binary)                         | Code point (binary)                | Range            |
  // ----------------------------------------+------------------------------------+------------------+
  // xxxx'xxxx'xxxx'xxxx                     | xxxx'xxxx'xxxx'xxxx                | U+0000-U+FFFF    |
  // 110110xx'xxxx'xxxx 110111yy'yyyy'yyyy   | xxxx'xxxx'xxyy'yyyy'yyyy + 0x10000 | U+10000-U+10FFFF |
  // ----------------------------------------+------------------------------------+------------------+

  if (codepoint >= 0xD800 && codepoint <= 0xDFFF)
    return 0; // Unicode scalar values exclude the surrogate range

  if (codepoint <= 0xFFFF) {
    utf16[0] = DN_Cast(DN_U16) codepoint;
    return 1;
  }

  if (codepoint <= 0x10FFFF) {
    DN_U32 surrogate_codepoint = codepoint - 0x10000;
    utf16[0]                   = 0xD800 | ((surrogate_codepoint >> 10) & 0x3FF); // high surrogate
    utf16[1]                   = 0xDC00 | ((surrogate_codepoint >> 0) & 0x3FF);  // low surrogate
    return 2;
  }

  return 0;
}

DN_API DN_Utf32FromResult DN_Utf32FromUtf8Stream(DN_Str8 stream)
{
  DN_Utf32FromResult result = DN_ZeroInit;
  result.remaining          = stream;
  if (stream.count <= 0)
    return result;

  // NOTE: Decompose stream into 4 potential utf8 bytes
  DN_U8 b0 = DN_Cast(DN_U8)stream.data[0];
  DN_U8 b1 = DN_Cast(DN_U8)(stream.count >= 2 ? stream.data[1] : 0);
  DN_U8 b2 = DN_Cast(DN_U8)(stream.count >= 3 ? stream.data[2] : 0);
  DN_U8 b3 = DN_Cast(DN_U8)(stream.count >= 4 ? stream.data[3] : 0);

  // NOTE: Decode
  if ((b0 & 0b10000000) == 0) {
    result.codepoint  = b0;
    result.success    = true;
    result.remaining  = DN_Str8FromPtr(stream.data + 1, stream.count - 1);
    result.byte_count = 1;
    return result;
  }

  if ((b0 & 0b11100000) == 0b11000000) {
    if (stream.count < 2)
      return result;
    if ((b1 & 0b11000000) != 0b10000000)
      return result;
    DN_U32 cp = ((b0 & 0b00011111) << 6) | ((b1 & 0b00111111) << 0);
    if (cp < 0x80)
      return result;
    result.codepoint  = cp;
    result.success    = true;
    result.remaining  = DN_Str8FromPtr(stream.data + 2, stream.count - 2);
    result.byte_count = 2;
    return result;
  }

  if ((b0 & 0b11110000) == 0b11100000) {
    if (stream.count < 3)
      return result;
    if ((b1 & 0b11000000) != 0b10000000)
      return result;
    if ((b2 & 0b11000000) != 0b10000000)
      return result;
    DN_U32 cp = ((b0 & 0b00001111) << 12) | ((b1 & 0b00111111) << 6) | ((b2 & 0b00111111) << 0);
    if (cp < 0x800)
      return result;
    result.codepoint  = cp;
    result.success    = true;
    result.remaining  = DN_Str8FromPtr(stream.data + 3, stream.count - 3);
    result.byte_count = 3;
    return result;
  }

  if ((b0 & 0b11111000) == 0b11110000) {
    if (stream.count < 4)
      return result;
    if ((b1 & 0b11000000) != 0b10000000)
      return result;
    if ((b2 & 0b11000000) != 0b10000000)
      return result;
    if ((b3 & 0b11000000) != 0b10000000)
      return result;
    DN_U32 cp = ((b0 & 0b00000111) << 18)  | ((b1 & 0b00111111) << 12) | ((b2 & 0b00111111) << 6)  | ((b3 & 0b00111111) << 0);
    if (cp < 0x10000 || cp > 0x10FFFF)
      return result;
    result.codepoint  = cp;
    result.success    = true;
    result.remaining  = DN_Str8FromPtr(stream.data + 4, stream.count - 4);
    result.byte_count = 4;
    return result;
  }

  return result;
}

DN_API bool DN_Utf32FromUtf8Iterate(DN_Utf32FromUtf8Iterator *it, DN_Utf32IterateDir dir, DN_Str8 utf8)
{
  // NOTE: Iterate forwards
  if (dir == DN_Utf32IterateDir_Forwards) {
    if (it->init) {
      it->codepoint_index++;
    } else {
      it->remaining = utf8;
      it->init      = true;
    }
    DN_Utf32FromResult decode  = DN_Utf32FromUtf8Stream(it->remaining);
    it->success                = decode.success;
    it->remaining              = decode.remaining;
    it->codepoint              = decode.codepoint;
    it->bytes_decoded_         = decode.byte_count;
    it->bytes_decoded_total   += decode.byte_count;
  }

  // NOTE: Or otherwise iterate backwards
  if (dir == DN_Utf32IterateDir_Reverse) {
    bool first_time = it->init == false;
    if (first_time) {
      it->remaining = utf8;
      it->init      = true;
    }

    it->success = false;
    for (DN_USize codepoint_size = 1; codepoint_size <= 4; codepoint_size++) {
      DN_Str8            utf8_stream = DN_Str8Subset(it->remaining, it->remaining.count - codepoint_size, codepoint_size);
      DN_Utf32FromResult utf32_from  = DN_Utf32FromUtf8Stream(utf8_stream);
      if (utf32_from.success) {
        DN_Assert(utf32_from.byte_count <= it->remaining.count);
        it->success              = true;
        it->remaining            = DN_Str8FromPtr(it->remaining.data, it->remaining.count - utf32_from.byte_count);
        it->bytes_decoded_       = utf32_from.byte_count;
        it->bytes_decoded_total += utf32_from.byte_count;
        it->codepoint            = utf32_from.codepoint;
        break;
      }
    }

    if (!first_time && it->success)
      it->codepoint_index++;
  }

  bool result = it->success;
  return result;
}

DN_API DN_U8 DN_U8FromHexNibble(char hex)
{
  bool digit  = hex >= '0' && hex <= '9';
  bool upper  = hex >= 'A' && hex <= 'F';
  bool lower  = hex >= 'a' && hex <= 'f';
  DN_U8  result = 0xFF;
  if (digit)
    result = hex - '0';
  if (upper)
    result = hex - 'A' + 10;
  if (lower)
    result = hex - 'a' + 10;
  return result;
}

DN_API DN_NibbleFromU8Result DN_NibbleFromU8(DN_U8 u8)
{
  static char const    *table  = "0123456789abcdef";
  DN_U8                 lhs    = (u8 >> 0) & 0xF;
  DN_U8                 rhs    = (u8 >> 4) & 0xF;
  DN_NibbleFromU8Result result = DN_ZeroInit;
  result.nibble0               = table[rhs];
  result.nibble1               = table[lhs];
  return result;
}

DN_API DN_USize DN_PtrBytesFromStr8Hex(DN_Str8 hex, void *dest, DN_USize dest_count)
{
  DN_Str8 hex_trimmed = DN_Str8TrimHexPrefix(hex);
  DN_USize result = 0;
  if (hex_trimmed.count > (dest_count * 2))
    return result;

  DN_U8   *ptr   = DN_Cast(DN_U8 *) dest;
  DN_USize index = 0;

  // NOTE: We are given an odd-sized hex string e.g.: 'F' instead of '0F', we 'left-pad' the parser
  // and support reading the single nibble as 'F'
  if (hex_trimmed.count % 2 != 0) {
    DN_U8 nibble0 = 0;
    DN_U8 nibble1 = DN_U8FromHexNibble(hex_trimmed.data[index++]);
    if (nibble1 == 0xFF)
      return result;
    *ptr++        = nibble0 << 4 | nibble1 << 0;
    result++;
  }

  // NOTE: Parse the rest of the hex which is in byte pairs
  for (; index < hex_trimmed.count; index += 2) {
    DN_U8 nibble0 = DN_U8FromHexNibble(hex_trimmed.data[index + 0]);
    DN_U8 nibble1 = DN_U8FromHexNibble(hex_trimmed.data[index + 1]);
    if (nibble0 == 0xFF || nibble1 == 0xFF)
      return result;
    *ptr++ = nibble0 << 4 | nibble1 << 0;
    result++;
  }
  return result;
}

DN_API DN_USize DN_PtrBytesFromPtrHex(char const *hex, DN_USize hex_count, void *dest, DN_USize dest_count)
{
  DN_USize result = DN_PtrBytesFromStr8Hex(DN_Str8FromPtr(hex, hex_count), dest, dest_count);
  return result;
}

DN_API DN_Str8 DN_Str8BytesFromStr8HexArena(DN_Str8 hex, DN_Arena *arena)
{
  DN_Str8 result = DN_Str8BytesFromPtrHexArena(hex.data, hex.count, arena);
  return result;
}

DN_API DN_Str8 DN_Str8BytesFromPtrHexArena(char const *hex, DN_USize hex_count, DN_Arena *arena)
{
  DN_Str8 hex_trimmed = DN_Str8TrimHexPrefix(DN_Str8FromPtr(hex, hex_count));
  DN_Assert(hex_trimmed.count % 2 == 0);
  DN_Str8 result = DN_ZeroInit;
  result.data    = DN_ArenaNewArray(arena, char, hex_trimmed.count / 2, DN_ZMem_No);
  if (result.data)
    result.count = DN_PtrBytesFromStr8Hex(hex_trimmed, result.data, hex_trimmed.count / 2);
  return result;
}

DN_API DN_Str8 DN_Str8BytesFromPtrHexPool(char const *hex, DN_USize hex_count, DN_Pool *pool)
{
  DN_Str8 hex_trimmed = DN_Str8TrimHexPrefix(DN_Str8FromPtr(hex, hex_count));
  DN_Assert(hex_trimmed.count % 2 == 0);
  DN_Str8 result = DN_ZeroInit;
  result.data    = DN_PoolNewArray(pool, char, hex_trimmed.count / 2);
  if (result.data)
    result.count = DN_PtrBytesFromStr8Hex(hex_trimmed, result.data, hex_trimmed.count / 2);
  return result;
}


DN_API DN_U8x16 DN_U8x16FromPtrHex32(char const *hex, DN_USize hex_count)
{
  DN_U8x16 result        = DN_ZeroInit;
  DN_Str8  hex_trimmed   = DN_Str8TrimHexPrefix(DN_Str8FromPtr(hex, hex_count));
  DN_USize bytes_written = DN_PtrBytesFromStr8Hex(hex_trimmed, result.data, sizeof result.data);
  DN_Assert(bytes_written == sizeof result.data);
  return result;
}

DN_API DN_U8x32 DN_U8x32FromPtrHex64(char const *hex, DN_USize hex_count)
{
  DN_U8x32 result        = DN_ZeroInit;
  DN_Str8  hex_trimmed   = DN_Str8TrimHexPrefix(DN_Str8FromPtr(hex, hex_count));
  DN_USize bytes_written = DN_PtrBytesFromStr8Hex(hex_trimmed, result.data, sizeof result.data);
  DN_Assert(bytes_written == sizeof result.data);
  return result;
}

DN_API DN_HexU64 DN_HexU64FromU64(DN_U64 value, DN_HexFromU64Type type)
{
  DN_HexU64 result = DN_ZeroInit;
  DN_USize  count  = DN_PtrHexFromPtrBytes(&value, sizeof(value), result.data, sizeof(result.data), DN_TrimLeadingZero_No);
  result.count     = DN_SaturateCastUSizeToU8(count);
  if (type == DN_HexFromU64Type_Uppercase) {
    for (DN_USize index = 0; index < result.count; index++)
      result.data[index] = DN_CharToUpper(result.data[index]);
  }
  return result;
}

DN_API DN_USize DN_PtrHexFromPtrBytes(void const *bytes, DN_USize bytes_count, void *hex, DN_USize hex_count, DN_TrimLeadingZero trim_leading_z)
{
  DN_USize result = 0;
  if ((bytes_count * 2) > hex_count)
    return result;
  DN_U8 const *src_u8        = DN_Cast(DN_U8 const *) bytes;
  DN_U8       *ptr           = DN_Cast(DN_U8 *) hex;
  bool         leading_zeros = true;

  for (DN_USize index = 0; index < bytes_count; index++) {
    char ch = src_u8[index];
    if (leading_zeros)
      leading_zeros = ch == 0;

    if (leading_zeros) {
      if (trim_leading_z == DN_TrimLeadingZero_Yes && ch == 0)
        continue;
    }

    DN_NibbleFromU8Result to_nibbles = DN_NibbleFromU8(ch);
    *ptr++                           = to_nibbles.nibble0;
    *ptr++                           = to_nibbles.nibble1;
    result += 2;
  }

  if (result == 0) {
    *ptr = '0';
    result++;
  }
  return result;
}

DN_API DN_Str8 DN_Str8HexFromPtrBytesArena(void const *bytes, DN_USize bytes_count, DN_Arena *arena, DN_TrimLeadingZero trim_leading_z)
{
  DN_Str8 result = DN_ZeroInit;
  if (bytes_count) {
    result.data = DN_ArenaNewArray(arena, char, bytes_count * 2, DN_ZMem_No);
    if (result.data)
      result.count = DN_PtrHexFromPtrBytes(bytes, bytes_count, result.data, bytes_count * 2, trim_leading_z);
  }
  return result;
}

DN_API DN_USize DN_PtrHexFromStr8Bytes(DN_Str8 bytes, void *hex, DN_USize hex_count, DN_TrimLeadingZero trim_leading_z)
{
  DN_USize result = DN_PtrHexFromPtrBytes(bytes.data, bytes.count, hex, hex_count, trim_leading_z);
  return result;
}

DN_API DN_Str8 DN_Str8HexFromStr8BytesArena(DN_Str8 bytes, DN_Arena *arena, DN_TrimLeadingZero trim_leading_z)
{
  DN_Str8 result = DN_ZeroInit;
  if (bytes.count) {
    result.data = DN_ArenaNewArray(arena, char, bytes.count * 2, DN_ZMem_No);
    if (result.data)
      result.count = DN_PtrHexFromStr8Bytes(bytes, result.data, bytes.count * 2, trim_leading_z);
  }
  return result;
}

DN_API DN_Hex32 DN_Hex32FromPtrBytes16(void const *bytes, DN_USize bytes_count, DN_TrimLeadingZero trim_leading_z)
{
  DN_Hex32 result = DN_ZeroInit;
  DN_Assert(bytes_count * 2 == sizeof result.data - 1);
  result.count = DN_PtrHexFromPtrBytes(bytes, bytes_count, result.data, sizeof result.data, trim_leading_z);
  DN_Assert(result.count <= sizeof result.data - 1);
  return result;
}

DN_API DN_Hex64 DN_Hex64FromPtrBytes32(void const *bytes, DN_USize bytes_count, DN_TrimLeadingZero trim_leading_z)
{
  DN_Hex64 result = DN_ZeroInit;
  DN_Assert(bytes_count * 2 == sizeof result.data - 1);
  result.count = DN_PtrHexFromPtrBytes(bytes, bytes_count, result.data, sizeof result.data, trim_leading_z);
  DN_Assert(result.count <= sizeof result.data - 1);
  return result;
}

DN_API DN_Hex64 DN_Hex64FromU8x32(DN_U8x32 const *value, DN_TrimLeadingZero trim_leading_z)
{
  DN_Hex64 result = DN_Hex64FromPtrBytes32(value->data, DN_ArrayCountU(value->data), trim_leading_z);
  return result;
}

DN_API DN_Hex128 DN_Hex128FromPtrBytes64(void const *bytes, DN_USize bytes_count, DN_TrimLeadingZero trim_leading_z)
{
  DN_Hex128 result = DN_ZeroInit;
  DN_Assert(bytes_count * 2 == sizeof result.data - 1);
  result.count = DN_PtrHexFromPtrBytes(bytes, bytes_count, result.data, sizeof result.data, trim_leading_z);
  DN_Assert(result.count <= sizeof result.data - 1);
  return result;
}

static DN_U64 DN_AgeUnitPerSec_(DN_AgeFlags unit)
{
  DN_U64 result = 0;
  switch (unit) {
    case DN_AgeFlags_Ns:  result = 1000000000ULL; break;
    case DN_AgeFlags_Us:  result = 1000000ULL;    break;
    case DN_AgeFlags_Ms:  result = 1000ULL;       break;
    case DN_AgeFlags_Sec: result = 1ULL;          break;
  }
  return result;
}

static DN_U64 DN_AgeUnitTicks_(DN_AgeFlags unit, DN_U64 ticks_per_sec)
{
  DN_U64 unit_per_sec = DN_AgeUnitPerSec_(unit);
  if (unit_per_sec)
    return ticks_per_sec >= unit_per_sec ? ticks_per_sec / unit_per_sec : 0;

  DN_U64 unit_secs = 0;
  switch (unit) {
    case DN_AgeFlags_Year: unit_secs = DN_SecFromYears(1); break;
    case DN_AgeFlags_Week: unit_secs = DN_SecFromWeeks(1); break;
    case DN_AgeFlags_Day:  unit_secs = DN_SecFromDays(1);  break;
    case DN_AgeFlags_Hr:   unit_secs = DN_SecFromHours(1); break;
    case DN_AgeFlags_Min:  unit_secs = DN_SecFromMins(1);  break;
  }
  return unit_secs * ticks_per_sec;
}

static DN_Str8x128 DN_AgeStr8FromTicksU64_(DN_U64 ticks, DN_U64 ticks_per_sec, DN_USize source_frac_digits, DN_AgeFlags flags, DN_USize precision)
{
  DN_Str8x128 result      = DN_ZeroInit;
  DN_U64      remaining   = ticks;
  DN_Str8     unit_suffix = DN_ZeroInit;

  DN_AgeFlags const units[] = {
      DN_AgeFlags_Year,
      DN_AgeFlags_Week,
      DN_AgeFlags_Day,
      DN_AgeFlags_Hr,
      DN_AgeFlags_Min,
      DN_AgeFlags_Sec,
      DN_AgeFlags_Ms,
      DN_AgeFlags_Us,
      DN_AgeFlags_Ns,
  };

  if (flags & DN_AgeFlags_Auto) {
    DN_Assert((flags & DN_AgeFlags_All) == 0);
    DN_AgeFlags unit = DN_AgeFlags_Ns;
    for (DN_USize index = 0; index < DN_ArrayCountU(units); index++) {
      DN_U64 unit_ticks = DN_AgeUnitTicks_(units[index], ticks_per_sec);
      if (unit_ticks && ticks >= unit_ticks) {
        unit = units[index];
        break;
      }
    }
    flags = unit | DN_AgeFlags_Fractional | (flags & DN_AgeFlags_Ascii);
  }

  bool fractional = (flags & DN_AgeFlags_Fractional) != 0;
  DN_AgeFlags last_unit  = 0;
  if (fractional) {
    for (DN_USize index = DN_ArrayCountU(units); index-- > 0;) {
      if (flags & units[index]) {
        last_unit = units[index];
        break;
      }
    }
    if (last_unit == 0) {
      flags     |= DN_AgeFlags_Sec;
      last_unit  = DN_AgeFlags_Sec;
    }
  }

  for (DN_USize index = 0; index < DN_ArrayCountU(units); index++) {
    DN_AgeFlags unit = units[index];
    if ((flags & unit) == 0)
      continue;

    switch (unit) {
      case DN_AgeFlags_Year: unit_suffix = DN_Str8Lit("y"); break;
      case DN_AgeFlags_Week: unit_suffix = DN_Str8Lit("w"); break;
      case DN_AgeFlags_Day:  unit_suffix = DN_Str8Lit("d"); break;
      case DN_AgeFlags_Hr:   unit_suffix = DN_Str8Lit("h"); break;
      case DN_AgeFlags_Min:  unit_suffix = DN_Str8Lit("m"); break;
      case DN_AgeFlags_Sec:  unit_suffix = DN_Str8Lit("s"); break;
      case DN_AgeFlags_Ms:   unit_suffix = DN_Str8Lit("ms"); break;
      case DN_AgeFlags_Us:   unit_suffix = (flags & DN_AgeFlags_Ascii) ? DN_Str8Lit("us") : DN_Str8Lit("\xC2\xB5s"); break;
      case DN_AgeFlags_Ns:   unit_suffix = DN_Str8Lit("ns"); break;
    }

    DN_U64 unit_ticks = DN_AgeUnitTicks_(unit, ticks_per_sec);
    DN_U64 value      = 0;
    if (unit_ticks) {
      value      = remaining / unit_ticks;
      remaining %= unit_ticks;
    } else {
      DN_U64 unit_per_sec = DN_AgeUnitPerSec_(unit);
      value               = remaining * (unit_per_sec / ticks_per_sec);
      remaining           = 0;
    }

    // NOTE: The last unit is the last duration that has an integer component. Output the integer
    // component and the remainder as a fraction of the integer.
    if (fractional && unit == last_unit) {
      char const *prefix = result.count ? " " : "";
      if (unit == DN_AgeFlags_Ns) {
        DN_FmtAppend(result.data, &result.count, sizeof(result.data), "%s%zu%.*s", prefix, DN_Cast(DN_USize) value, DN_Str8PrintFmt(unit_suffix));
        remaining = 0;
        break;
      }

      DN_USize digits = source_frac_digits;
      if (unit == DN_AgeFlags_Ms)
        digits = source_frac_digits > 3 ? source_frac_digits - 3 : 0;
      else if (unit == DN_AgeFlags_Us)
        digits = source_frac_digits > 6 ? source_frac_digits - 6 : 0;

      DN_U64 fraction = 0;
      if (unit_ticks) {
        DN_U64 scale = 1;
        for (DN_USize digit_index = 0; digit_index < digits; digit_index++)
          scale *= 10;
        if (unit & (DN_AgeFlags_Min | DN_AgeFlags_Hr | DN_AgeFlags_Day | DN_AgeFlags_Week | DN_AgeFlags_Year)) {
          DN_F64 scaled = ((DN_F64)remaining / DN_Cast(DN_F64) unit_ticks) * DN_Cast(DN_F64) scale;
          fraction      = DN_Cast(DN_U64)(scaled + 0.5);
          if (fraction >= scale) {
            value++;
            fraction = 0;
          }
        } else {
          fraction = (remaining * scale) / unit_ticks;
        }
      }
      remaining = 0;

      if (precision && precision < digits) {
        for (DN_USize digit_index = precision; digit_index < digits; digit_index++)
          fraction /= 10;
        digits = precision;
      }

      if (digits == 0)
        digits = 1;
      while (digits > 1 && (fraction % 10) == 0) {
        fraction /= 10;
        digits--;
      }

      DN_FmtAppend(result.data, &result.count, sizeof(result.data), "%s%zu.%0*zu%.*s", prefix, DN_Cast(DN_USize) value, DN_Cast(int) digits, DN_Cast(DN_USize) fraction, DN_Str8PrintFmt(unit_suffix));
      break;
    }

    if (value)
      DN_FmtAppend(result.data, &result.count, sizeof(result.data), "%s%zu%.*s", result.count ? " " : "", DN_Cast(DN_USize) value, DN_Str8PrintFmt(unit_suffix));
  }

  if (result.count == 0)
    DN_FmtAppend(result.data, &result.count, sizeof(result.data), "0%.*s", DN_Str8PrintFmt(unit_suffix));
  return result;
}

DN_API DN_Str8x128 DN_AgeStr8FromNsU64(DN_U64 duration_ns, DN_AgeFlags flags, DN_USize precision)
{
  DN_Str8x128 result = DN_AgeStr8FromTicksU64_(duration_ns, 1000000000ULL, 9, flags, precision);
  return result;
}

DN_API DN_Str8x128 DN_AgeStr8FromUsU64(DN_U64 duration_us, DN_AgeFlags flags, DN_USize precision)
{
  DN_Str8x128 result = DN_AgeStr8FromTicksU64_(duration_us, 1000000ULL, 6, flags, precision);
  return result;
}

DN_API DN_Str8x128 DN_AgeStr8FromMsU64(DN_U64 duration_ms, DN_AgeFlags flags, DN_USize precision)
{
  DN_Str8x128 result = DN_AgeStr8FromTicksU64_(duration_ms, 1000ULL, 3, flags, precision);
  return result;
}

DN_API DN_Str8x128 DN_AgeStr8FromSecU64(DN_U64 duration_s, DN_AgeFlags flags, DN_USize precision)
{
  DN_Str8x128 result = DN_AgeStr8FromTicksU64_(duration_s, 1ULL, 3, flags, precision);
  return result;
}

DN_API DN_Str8x128 DN_AgeStr8FromSecF64(DN_F64 duration_s, DN_AgeFlags flags, DN_USize precision)
{
  DN_U64      duration_ms = DN_Cast(DN_U64)(duration_s * 1000.0);
  DN_Str8x128 result      = DN_AgeStr8FromTicksU64_(duration_ms, 1000ULL, 3, flags, precision);
  return result;
}

DN_API int DN_IsLeapYear(int year)
{
  if (year % 4 != 0)
    return 0;
  if (year % 100 != 0)
    return 1;
  return (year % 400 == 0);
}

DN_API bool DN_DateIsValid(DN_Date date)
{
  if (date.year < 1970)
    return false;
  if (date.month <= 0 || date.month >= 13)
    return false;
  if (date.day <= 0 || date.day >= 32)
    return false;
  if (date.hour >= 24)
    return false;
  if (date.minutes >= 60)
    return false;
  if (date.seconds >= 60)
    return false;
  return true;
}

DN_API DN_Date DN_DateFromUnixTimeMs(DN_USize unix_ts_ms)
{
  DN_Date  result        = DN_ZeroInit;
  DN_USize ms            = unix_ts_ms % 1000;
  DN_USize total_seconds = unix_ts_ms / 1000;
  result.milliseconds    = (DN_U16)ms;

  DN_USize secs_in_day = total_seconds % 86400;
  DN_USize days        = total_seconds / 86400;

  result.hour    = (DN_U8)(secs_in_day / 3600);
  result.minutes = (DN_U8)((secs_in_day % 3600) / 60);
  result.seconds = (DN_U8)(secs_in_day % 60);

  DN_U16   days_in_month[13] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  DN_USize days_left         = days;
  DN_U16   year              = 1970;

  while (days_left >= (DN_IsLeapYear(year) ? 366 : 365)) {
    DN_USize days_in_year  = DN_IsLeapYear(year) ? 366 : 365;
    days_left             -= days_in_year;
    year++;
  }

  DN_U8 month = 1;
  for (;;) {
    DN_U16 day_count = days_in_month[month];
    if (month == 2 && DN_IsLeapYear(year))
      day_count = 29;
    if (days_left < day_count)
      break;
    days_left -= day_count;
    month++;
  }

  result.year  = year;
  result.month = month;
  result.day   = (DN_U8)days_left + 1;
  return result;
}

DN_API DN_U64 DN_UnixTimeMsFromDate(DN_Date date)
{
  DN_Assert(DN_DateIsValid(date));

  // Precomputed cumulative days before each month (non-leap year)
  const DN_U16 days_before_month[13] = {
      0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365};

  DN_U16 y = date.year;
  DN_U8  m = date.month;
  DN_U8  d = date.day;

  DN_U32 days  = d - 1;                    // day of month starts at 0 internally
  days        += days_before_month[m - 1]; // Add days from previous months this year

  if (m > 2 && DN_IsLeapYear(y)) // Add February 29 if leap year and month > 2
    days += 1;

  // Add full years from 1970 to y-1
  for (DN_U16 year = 1970; year < y; ++year)
    days += DN_IsLeapYear(year) ? 366 : 365;

  // Convert to seconds
  DN_U64 seconds  = DN_Cast(DN_U64)days * 86400ULL;
  seconds        += DN_Cast(DN_U64)date.hour * 3600ULL;
  seconds        += DN_Cast(DN_U64)date.minutes * 60ULL;
  seconds        += DN_Cast(DN_U64)date.seconds;
  DN_U64 result   = seconds * 1000ULL + date.milliseconds;
  return result;
}

DN_API DN_Str8 DN_Str8FromByteType(DN_ByteType type)
{
  DN_Str8 result = DN_Str8Lit("");
  switch (type) {
    case DN_ByteType_B:     result = DN_Str8Lit("B");   break;
    case DN_ByteType_KiB:   result = DN_Str8Lit("KiB"); break;
    case DN_ByteType_MiB:   result = DN_Str8Lit("MiB"); break;
    case DN_ByteType_GiB:   result = DN_Str8Lit("GiB"); break;
    case DN_ByteType_TiB:   result = DN_Str8Lit("TiB"); break;
    case DN_ByteType_Count: result = DN_Str8Lit("");    break;
    case DN_ByteType_Auto:  result = DN_Str8Lit("");    break;
  }
  return result;
}

DN_API DN_ByteCount DN_ByteCountFromU64(DN_U64 bytes, DN_ByteType type)
{
  DN_Assert(type != DN_ByteType_Count);
  DN_ByteCount result = DN_ZeroInit;
  result.bytes              = DN_Cast(DN_F64) bytes;
  if (type == DN_ByteType_Auto)
    for (; result.type < DN_ByteType_Count && result.bytes >= 1024.0; result.type = DN_Cast(DN_ByteType)(DN_Cast(DN_USize) result.type + 1))
      result.bytes /= 1024.0;
  else
    for (; result.type < type; result.type = DN_Cast(DN_ByteType)(DN_Cast(DN_USize) result.type + 1))
      result.bytes /= 1024.0;
  result.suffix = DN_Str8FromByteType(result.type);
  return result;
}

DN_API DN_Str8x32 DN_Str8x32FromByteCountU64(DN_U64 bytes, DN_ByteType type)
{
  DN_ByteCount byte_count = DN_ByteCountFromU64(bytes, type);
  DN_Str8x32   result     = DN_Str8x32FromFmt("%.2f%.*s", byte_count.bytes, DN_Str8PrintFmt(byte_count.suffix));
  return result;
}

DN_API DN_Profiler DN_ProfilerInit(DN_ProfilerAnchor *anchors, DN_USize count, DN_USize anchors_per_frame, DN_ProfilerTscNowFunc *tsc_now, DN_U64 tsc_frequency)
{
  DN_Profiler result       = DN_ZeroInit;
  result.anchors           = anchors;
  result.anchors_count     = count;
  result.anchors_per_frame = anchors_per_frame;
  result.tsc_now           = tsc_now;
  result.tsc_frequency     = tsc_frequency;

  DN_AssertF(result.tsc_frequency != 0,
             "You must set this to the frequency of the timestamp counter function (Tsc) (e.g. how "
             "many ticks occur between timestamps). We use this to determine the duration between "
             "each zone's recorded Tsc. For example if the 'tsc_now' was set to Window's "
             "QueryPerformanceCounter then 'tsc_frequency' would be set to the value of "
             "QueryPerformanceFrequency which is typically 10mhz (e.g. The duration between two "
             "consecutive Tsc's is 10mhz)."
             ""
             "Hence frequency can't be zero otherwise it's a divide by 0. If you don't have a Tsc "
             "function and pass in null, the profiler defaults to rdtsc() and you must measure the "
             "frequency of rdtsc yourself. The reason for this is that measuring rdtsc requires "
             "having some alternate timing mechanism to measure the duration between the Tscs "
             "provided by rdtsc and this profiler makes no assumption about what timing primitives "
             "that are available other than rdtsc which is a CPU builtin available on basically "
             "all platforms or have an equivalent (e.g. __builtin_readcyclecounter)"
             ""
             "This codebase provides DN_Os_EstimateTscPerSecond() as an example of how to that for "
             "convenience and is available if compiling with the OS layer. Some platforms like "
             "Emscripten don't support rdtsc() so you should use an alternative method like "
             "emscripten_get_now() or clock_gettime with CLOCK_MONOTONIC.");
  return result;
}

DN_API DN_USize DN_ProfilerFrameCount(DN_Profiler const *profiler)
{
  DN_USize result = profiler ? profiler->anchors_count / profiler->anchors_per_frame : 0;
  return result;
}

DN_API DN_ProfilerAnchorArray DN_ProfilerFrameAnchorsFromIndex(DN_Profiler *profiler, DN_USize frame_index)
{
  DN_ProfilerAnchorArray result        = DN_ZeroInit;
  DN_USize               anchor_offset = frame_index * profiler->anchors_per_frame;
  result.data                          = profiler->anchors + anchor_offset;
  result.count                         = profiler->anchors_per_frame;
  return result;
}

DN_API DN_ProfilerAnchorArray DN_ProfilerFrameAnchors(DN_Profiler *profiler)
{
  DN_ProfilerAnchorArray result = DN_ProfilerFrameAnchorsFromIndex(profiler, profiler->frame_index);
  return result;
}

DN_API DN_ProfilerZone DN_ProfilerBeginZone(DN_Profiler *profiler, DN_Str8 name, DN_U16 anchor_index)
{
  DN_ProfilerZone result = DN_ZeroInit;
  if (!profiler || profiler->paused)
    return result;

  if (anchor_index != 0) {
    DN_AssertF(profiler->frame_zone.profiler, "DN_ProfilerNewFrame() must be called before calling BeginZone");
  }
  DN_Assert(anchor_index < profiler->anchors_per_frame);
  DN_ProfilerAnchor *anchor = DN_ProfilerFrameAnchors(profiler).data + anchor_index;
  anchor->name              = name;

  // TODO: We need per-thread-local-storage profiler so that we can use these apis
  // across threads. For now, we let them overwrite each other but this is not tenable.
  #if 0
    if (anchor->name.count && anchor->name != name)
        DN_AssertF(name == anchor->name, "Potentially overwriting a zone by accident? Anchor is '%.*s', name is '%.*s'", DN_Str8PrintFmt(anchor->name), DN_Str8PrintFmt(name));
  #endif

  result.profiler                  = profiler;
  result.begin_tsc                 = profiler->tsc_now ? profiler->tsc_now() : DN_CpuTscNow();
  result.anchor_index              = anchor_index;
  result.parent_zone               = profiler->parent_zone;
  result.elapsed_tsc_at_zone_start = anchor->tsc_inclusive;
  profiler->parent_zone            = anchor_index;
  return result;
}

DN_API void DN_ProfilerEndZone(DN_ProfilerZone zone)
{
  DN_Profiler *profiler = zone.profiler;
  if (!profiler || profiler->paused)
    return;

  DN_Assert(zone.anchor_index < profiler->anchors_per_frame);
  DN_Assert(zone.parent_zone < profiler->anchors_per_frame);

  DN_ProfilerAnchorArray array       = DN_ProfilerFrameAnchors(profiler);
  DN_ProfilerAnchor     *anchor      = array.data + zone.anchor_index;
  DN_U64                 tsc_now     = profiler->tsc_now ? profiler->tsc_now() : DN_CpuTscNow();
  DN_U64                 elapsed_tsc = tsc_now - zone.begin_tsc;

  // NOTE: We snap the elapsed Tsc at the zone start and overwrite every time we end zones. If we
  // nest zones, the nested zones will clobber the inclusive timestamp with their values.
  // This is fine, as long as all the zones and begun and ended correctly, when the top-most zone
  // in the stack ends, it will overwrite the Tsc with the elapsed time overall for just that top
  // most function, unclobbering the elapsed time sitting in the anchor.
  anchor->tsc_inclusive  = zone.elapsed_tsc_at_zone_start + elapsed_tsc;
  anchor->tsc_exclusive += elapsed_tsc;
  anchor->hit_count++;

  if (zone.parent_zone != zone.anchor_index) {
    DN_ProfilerAnchor *parent_anchor  = array.data + zone.parent_zone;
    parent_anchor->tsc_exclusive     -= elapsed_tsc;
  }
  profiler->parent_zone = zone.parent_zone;
}

DN_API void DN_ProfilerNewFrame(DN_Profiler *profiler)
{
  if (!profiler || profiler->paused)
    return;

  // NOTE: End the frame's zone
  DN_ProfilerEndZone(profiler->frame_zone);
  DN_ProfilerAnchorArray old_frame_anchors = DN_ProfilerFrameAnchors(profiler);
  DN_ProfilerAnchor      old_frame_anchor  = old_frame_anchors.data[0];
  profiler->frame_avg_tsc                  = (profiler->frame_avg_tsc + old_frame_anchor.tsc_inclusive) / 2.f;

  // NOTE: Bump to the next frame
  DN_USize frame_count                = profiler->anchors_count / profiler->anchors_per_frame;
  profiler->frame_index               = (profiler->frame_index + 1) % frame_count;

  // NOTE: Zero out the anchors
  DN_ProfilerAnchorArray next_anchors = DN_ProfilerFrameAnchors(profiler);
  DN_Memset(next_anchors.data, 0, sizeof(*profiler->anchors) * next_anchors.count);

  // NOTE: Start the frame's zone
  profiler->frame_zone = DN_ProfilerBeginZone(profiler, DN_Str8Lit("Profiler Frame"), 0);
}

DN_API DN_USize DN_ProfilerFmtAnchor(DN_ProfilerAnchor anchor, DN_U64 tsc_frequency, char *buffer, DN_USize count)
{
  DN_USize result = 0;
  if (!anchor.hit_count)
    return result;

  DN_U64   tsc_exclusive              = anchor.tsc_exclusive;
  DN_U64   tsc_inclusive              = anchor.tsc_inclusive;
  DN_F64   tsc_exclusive_milliseconds = tsc_exclusive * 1000 / DN_Cast(DN_F64) tsc_frequency;
  if (tsc_exclusive == tsc_inclusive) {
    DN_FmtAppend(buffer, &result, count, "%.*s[%u]: %.1fms", DN_Str8PrintFmt(anchor.name), anchor.hit_count, tsc_exclusive_milliseconds);
  } else {
    DN_F64 tsc_inclusive_milliseconds = tsc_inclusive * 1000 / DN_Cast(DN_F64) tsc_frequency;
    DN_FmtAppend(buffer, &result, count, "%.*s[%u]: %.1f/%.1fms", DN_Str8PrintFmt(anchor.name), anchor.hit_count, tsc_exclusive_milliseconds, tsc_inclusive_milliseconds);
  }
  return result;
}

DN_API DN_Str8 DN_ProfilerFmtAnchorStr8(DN_ProfilerAnchor anchor, DN_U64 tsc_frequency, DN_Arena *arena)
{
  DN_Str8  result   = DN_ZeroInit;
  DN_USize count_req = DN_ProfilerFmtAnchor(anchor, tsc_frequency, NULL, 0);
  if (count_req) {
    result = DN_Str8AllocArena(count_req, DN_ZMem_No, arena);
    DN_ProfilerFmtAnchor(anchor, tsc_frequency, result.data, result.count + 1);
  }
  return result;
}

DN_API void DN_ProfilerFmtToStdout(DN_Profiler *profiler)
{
  if (!profiler || profiler->frame_index == 0)
    return;

  #if DN_WITH_OS
  DN_USize frame_index = profiler->frame_index - 1;
  DN_ProfilerAnchor *anchors = profiler->anchors + (frame_index * profiler->anchors_per_frame);
  for (DN_USize index = 1; index < profiler->anchors_per_frame; index++) {
    char buffer[2048];
    buffer[0]        = 0;
    DN_USize fmt_len = DN_ProfilerFmtAnchor(anchors[index], profiler->tsc_frequency, buffer, DN_ArrayCountU(buffer));
    DN_Str8  msg     = DN_Str8FromPtr(buffer, fmt_len);
    DN_Os_PrintOutLnF("%.*s", DN_Str8PrintFmt(msg));
  }
  #endif
}

DN_API DN_F64 DN_ProfilerSecFromTsc(DN_Profiler *profiler, DN_U64 duration_tsc)
{
  DN_F64 result = DN_Cast(DN_F64)duration_tsc / profiler->tsc_frequency;
  return result;
}

DN_API DN_F64 DN_ProfilerMsFromTsc(DN_Profiler *profiler, DN_U64 duration_tsc)
{
  DN_F64 result = DN_Cast(DN_F64)duration_tsc / profiler->tsc_frequency * 1000.0;
  return result;
}

DN_API DN_Profiler2 DN_Profiler2Init(DN_ProfilerTscNowFunc *tsc_now_func, DN_U64 tsc_frequency, DN_Profiler2Marker *markers, DN_U32 markers_count, DN_Profiler2Frame *frames, DN_U32 frames_count)
{
  DN_Profiler2 result  = DN_ZeroInit;
  DN_Assert(tsc_frequency);
  DN_Assert(tsc_now_func);
  result.init          = true;
  result.tsc_now       = tsc_now_func;
  result.tsc_frequency = tsc_frequency;
  result.frames        = frames;
  result.frames_max    = frames_count;
  result.markers       = markers;
  result.markers_max   = markers_count;
  return result;
}

DN_API bool DN_Profiler2InitPool(DN_Profiler2 *profiler, DN_ProfilerTscNowFunc *tsc_now_func, DN_U64 tsc_frequency, DN_Pool *pool, DN_U32 frames_count, DN_U32 markers_count)
{
  if (!profiler || !tsc_now_func || !tsc_frequency || !DN_PoolIsValid(pool) || !frames_count || !markers_count)
    return false;

  DN_Profiler2Marker *markers = DN_PoolNewArrayNamed(pool, DN_Profiler2Marker, markers_count, "Profiler Markers");
  DN_Profiler2Frame  *frames  = DN_PoolNewArrayNamed(pool, DN_Profiler2Frame,  frames_count,  "Profiler Frames");
  bool result                 = markers && frames;
  if (result) {
    *profiler      = DN_Profiler2Init(tsc_now_func, tsc_frequency, markers, markers_count, frames, frames_count);
    profiler->pool = pool;
  } else {
    if (markers)
      DN_PoolDealloc(pool, markers);
    if (frames)
      DN_PoolDealloc(pool, frames);
  }
  return result;
}

DN_API void DN_Profiler2Deinit(DN_Profiler2 *profiler)
{
  if (!profiler)
    return;

  if (profiler->init) {
    if (profiler->pool) {
      DN_PoolDealloc(profiler->pool, profiler->markers);
      DN_PoolDealloc(profiler->pool, profiler->frames);
    }
    *profiler = {};
  }
}

DN_API void DN_Profiler2FrameBegin(DN_Profiler2 *profiler)
{
  if (!profiler)
    return;
  profiler->frame_num++;
  if (profiler->frames_max == 0)
    return;
  if (profiler->markers_max == 0)
    return;

  // NOTE: Mid-frame someone paused the profiler. We will discard this frame's profiling data
  // because the frame timestamp counter is going to account for the pause time which is going to
  // spike the results unnecessarily.
  if (profiler->state == DN_Profiler2State_UnpauseEnqueued) {
    // NOTE: Discard the frame's data
    profiler->active_frame = NULL;
    profiler->frame_begin_zone = DN_Literal(DN_Profiler2Zone)DN_ZeroInit;
    if (profiler->frames_write_index_unwrapped)
      profiler->frames_write_index_unwrapped -= 1; // Allow re-use of the frame

    // NOTE: Eat the unpause state, and transition into running state
    profiler->state = DN_Profiler2State_Run;
  }

  if (profiler->state != DN_Profiler2State_Run)
    return;

  // NOTE: Reset the active parent
  profiler->active_parent_index = 0;

  // NOTE: Calling frame-begin itself starts a profiling zone that encompasses the elapsed time
  // between frame-begin calls (in an interactive application this would be the duration of
  // essentially update loop). First we end the prior zone if it exists.
  DN_U64 prev_frame_zone_tsc_end = 0;
  if (profiler->frame_begin_zone.marker) {
    prev_frame_zone_tsc_end = profiler->frame_begin_zone.marker->tsc_end;
    DN_Profiler2ZoneEnd(&profiler->frame_begin_zone);
  }

  // NOTE: Grab a copy of the previous frame
  DN_Profiler2Frame prev_frame = DN_ZeroInit;
  if (profiler->frames_write_index_unwrapped > 0) {
    DN_USize prev_frame_index = (profiler->frames_write_index_unwrapped - 1) % profiler->frames_max;
    prev_frame                = profiler->frames[prev_frame_index];
  }

  // NOTE: Grab a copy of the oldest frame (essentially the frame we're going to write into if
  // we've wrapped, otherwise no-op here). We copy it out for clarity of semantics because we're
  // about to write to the oldest frame in the scenario that we've already wrapped all the frames.
  DN_USize          frames_write_index = profiler->frames_write_index_unwrapped % profiler->frames_max;
  DN_Profiler2Frame oldest_frame       = DN_ZeroInit;
  if (profiler->frames_write_index_unwrapped >= profiler->frames_max)
    oldest_frame = profiler->frames[frames_write_index];

  // NOTE: Calculate the range into `profiler->markers` that the previous frame used
  DN_V2USize prev_offset = DN_ZeroInit;
  if (profiler->frames_write_index_unwrapped > 0)
    prev_offset = DN_Profiler2MarkerOffsetFromFrame(profiler, &prev_frame);

  DN_Profiler2Frame *frame = profiler->frames + frames_write_index;
  if (profiler->frames_write_index_unwrapped < profiler->frames_max) {
    // NOTE: If we haven't wrapped frames yet, the maximum allowed markers is exactly the
    // remaining markers that haven't been used in the markers array because there's no frames to
    // "reclaim" markers from yet.
    frame->max = profiler->markers_max - DN_Cast(DN_U32)prev_offset.end;
  } else {
    // NOTE: Suppose markers_max = 100, frames_max = 3
    //
    //   Frame 0: begin=0,  end=10 (oldest, being evicted)
    //   Frame 1: begin=10, end=25 (live)
    //   Frame 2: begin=25, end=40 (prev, live)
    //
    // On frame 3 we are going to overwrite frame 0. The range of markers we can write becomes
    // markers [40, 100] and [0, 10]. We can calculate this delta as being
    // `oldest.end - prev.end`. This calculation works if `oldest.end > prev.end` but we can make
    // it work universally by adding `markers_max` to ensure it's positive for the modulo.
    //
    // The biggest delta that `oldest.end - prev.end` can produce is exactly `markers_max` and the
    // modulo wraps everything back into the proper range.
    DN_V2USize oldest_offset = DN_Profiler2MarkerOffsetFromFrame(profiler, &oldest_frame);
    DN_U32     delta         = DN_Cast(DN_U32)(oldest_offset.end - prev_offset.end);
    frame->max               = (delta + profiler->markers_max) % profiler->markers_max;
  }

  frame->begin_offset = DN_Cast(DN_U32)prev_offset.end;
  frame->count        = DN_Min(1, frame->max); // Reserve the 0th marker for the nil-marker if possible

  // NOTE: Zero out the markers for this frame, do this upfront so that we don't memset inside the
  // zone. The markers ring buffer may wrap around the end of the global markers array so we may
  // need two memsets.
  if (frame->begin_offset + frame->max > profiler->markers_max) {
    DN_USize first_count  = profiler->markers_max - frame->begin_offset;
    DN_USize second_count = frame->max - first_count;
    DN_Memset(profiler->markers + frame->begin_offset, 0, sizeof(DN_Profiler2Marker) * first_count);
    DN_Memset(profiler->markers, 0, sizeof(DN_Profiler2Marker) * second_count);
  } else {
    DN_Memset(profiler->markers + frame->begin_offset, 0, sizeof(DN_Profiler2Marker) * frame->max);
  }

  profiler->active_frame            = frame;
  profiler->active_frame->frame_num = profiler->frame_num - 1;
  profiler->frames_write_index_unwrapped++;

  // NOTE: Start a new profiling zone once the frame has been setup. We do a small trick and set
  // the begin TSC to the previous frame (if it exists) so that we capture all the time that has
  // elapsed since ending the previous frame. We can't immediately update the zone because we need
  // to setup the frame/markers.
  profiler->frame_begin_zone           = DN_Profiler2ZoneBeginName(profiler, "Profiler Frame");
  profiler->active_frame->begin_marker = profiler->frame_begin_zone.marker;
  if (prev_frame_zone_tsc_end)
    profiler->active_frame->begin_marker->tsc_begin = prev_frame_zone_tsc_end;
}

static bool DN_Profiler2FunctionTimingLessThan_(void const *lhs, void const *rhs, void *user_context)
{
  (void)user_context;
  DN_Profiler2FunctionTime const *lhs_timing = DN_Cast(DN_Profiler2FunctionTime const *)lhs;
  DN_Profiler2FunctionTime const *rhs_timing = DN_Cast(DN_Profiler2FunctionTime const *)rhs;
  DN_Str8 lhs_file                           = lhs_timing->call_site.file;
  DN_Str8 rhs_file                           = rhs_timing->call_site.file;
  bool    result                             = false;
  int     cmp                                = DN_Memcmp(lhs_file.data, rhs_file.data, DN_Min(lhs_file.count, rhs_file.count));
  if (cmp == 0 && lhs_file.count == rhs_file.count)
    result = lhs_timing->call_site.line < rhs_timing->call_site.line;
  else if (cmp == 0)
    result = lhs_file.count < rhs_file.count;
  else
    result = cmp < 0;
  return result;
}

DN_API DN_Profiler2FunctionTimes DN_Profiler2FunctionTimesFromFrame(DN_Profiler2 const *profiler, DN_Profiler2Frame const *frame, DN_Arena *arena)
{
  DN_Profiler2FunctionTimes result = DN_ZeroInit;
  if (!frame)
      return result;

  DN_PArrayPrepareArena(result.data, result.count, &result.max, arena, 128);
  for (DN_ForIndexU(index, frame->count)) {
    if (index == 0)
      continue;
    DN_Profiler2Marker*      marker = DN_Profiler2MarkerFromFrameIndex(DN_Cast(DN_Profiler2 *)profiler, DN_Cast(DN_Profiler2Frame *)frame, DN_Cast(DN_U32)index);
    DN_Profiler2FunctionTime find   = DN_ZeroInit;
    find.call_site                  = marker->call_site;

    DN_Profiler2FunctionTime *timing = NULL;
    DN_BSearchResult          search = DN_BSearch(result.data, result.count, sizeof(*result.data), &find, DN_BSearchType_Match, NULL, DN_Profiler2FunctionTimingLessThan_);
    if (search.found)
      timing = result.data + search.index;
    else
      timing = DN_PArrayInsert(result.data, &result.count, result.max, search.index, find);

    timing->name                = marker->name;
    timing->hit_count++;
    timing->tsc_total          += marker->tsc_end - marker->tsc_begin;
    timing->tsc_children_total += marker->tsc_children_duration;
  }
  return result;
}

DN_API DN_Profiler2Zone DN_Profiler2ZoneBegin(DN_Profiler2 *profiler, DN_Str8 name, DN_CallSite call_site)
{
  DN_Profiler2Zone   result = DN_ZeroInit;
  DN_Profiler2Frame *frame  = profiler && profiler->state == DN_Profiler2State_Run ? profiler->active_frame : NULL;
  if (frame) {
    if (frame->count < frame->max) {
      result.marker = DN_Profiler2MarkerFromFrameIndex(profiler, frame, frame->count);
      frame->count++;
    }
  }

  if (result.marker) {
    DN_U32 marker_index        = frame->count - 1;
    DN_Profiler2Marker *marker = result.marker;
    marker->call_site          = call_site;
    marker->tsc_begin          = profiler->tsc_now ? profiler->tsc_now() : DN_CpuTscNow();
    marker->parent_index       = profiler->active_parent_index;
    marker->name               = name;

    // NOTE: Attach the zone to the parent
    DN_Profiler2Marker *parent = DN_Profiler2MarkerFromFrameIndex(profiler, frame, marker->parent_index);
    if (parent->first_child_index == 0) {
      parent->first_child_index = marker_index;
      DN_Assert(parent->last_child_index == 0);
    }

    // NOTE: Unconditionally update the parent's last child, always valid even if last child points to
    // the zeroth item since that's the nil-item, we can write garbage because nothing's assigned to
    // it.
    DN_Profiler2Marker *last_child = DN_Profiler2MarkerFromFrameIndex(profiler, frame, parent->last_child_index);
    last_child->next_index         = marker_index;
    parent->last_child_index       = marker_index;

    // NOTE: Set this zone as the active zone that nested zone should attach to
    profiler->active_parent_index  = marker_index;
    result.profiler                = profiler;
  }
  return result;
}

DN_API void DN_Profiler2ZoneEnd(DN_Profiler2Zone *zone)
{
  zone->scope_once = true;
  if (!zone->marker)
      return;

  DN_Assert(!zone->ended);
  zone->ended = true;

  // NOTE: Record the end timestamp
  DN_Profiler2* profiler = zone->profiler;
  zone->marker->tsc_end   = profiler->tsc_now ? profiler->tsc_now() : DN_CpuTscNow();

  // NOTE: Calculate the total time consumed into the parent
  if (profiler->frame_begin_zone.marker != zone->marker) {
    DN_Profiler2Marker* parent     = DN_Profiler2MarkerFromFrameIndex(profiler, profiler->active_frame, zone->marker->parent_index);
    parent->tsc_children_duration += zone->marker->tsc_end - zone->marker->tsc_begin;
  }

  // NOTE: Pop the active parent from the profiler
  profiler->active_parent_index = zone->marker->parent_index;
}

DN_API bool DN_Profiler2MarkerWalkDfsPreOrder(DN_Profiler2 *profiler, DN_Profiler2Iterator *it)
{
  if (!profiler || !it || profiler->active_frame->count <= 1)
    return false;

  DN_Profiler2Frame *frame = profiler->active_frame;
  if (!it->init) {
    it->init               = true;
    it->marker_index       = 1;
    it->iteration_count    = 1;
    it->last_visited_index = 0;
    it->marker             = DN_Profiler2MarkerFromFrameIndex(profiler, frame, 1);
    return true;
  }

  it->last_visited_index = it->marker_index;
  it->iteration_count++;

  DN_Profiler2Marker *marker = DN_Profiler2MarkerFromFrameIndex(profiler, frame, it->marker_index);
  if (marker->first_child_index != 0) {
    it->marker_index = marker->first_child_index;
  } else {
    for (;;) {
      if (marker->next_index != 0) {
        it->marker_index = marker->next_index;
        break;
      }
      if (marker->parent_index == 0)
        return false;
      it->marker_index = marker->parent_index;
      marker = DN_Profiler2MarkerFromFrameIndex(profiler, frame, it->marker_index);
    }
  }

  it->marker = DN_Profiler2MarkerFromFrameIndex(profiler, frame, it->marker_index);
  return true;
}

DN_API DN_V2USize DN_Profiler2MarkerOffsetFromFrame(DN_Profiler2 const *profiler, DN_Profiler2Frame const *frame)
{
  DN_V2USize result = DN_ZeroInit;
  result.begin      = frame->begin_offset;
  result.end        = (result.begin + frame->count) % profiler->markers_max;
  return result;
}

DN_API DN_Profiler2Marker *DN_Profiler2MarkerFromFrameIndex(DN_Profiler2 *profiler, DN_Profiler2Frame *frame, DN_U32 index)
{
  DN_Profiler2Marker *result = profiler->markers + ((frame->begin_offset + index) % profiler->markers_max);
  return result;
}

static void DN_QSortSetElem_(void *array, DN_USize elem_size, DN_USize dest_index, DN_USize src_index)
{
  char *src  = DN_Cast(char *) array + (src_index * elem_size);
  char *dest = DN_Cast(char *) array + (dest_index * elem_size);
  DN_Memcpy(dest, src, elem_size);
}

static void DN_QSortSwapElems_(void *array, DN_USize elem_size, DN_USize lhs_index, DN_USize rhs_index)
{
  if (lhs_index == rhs_index)
    return;

  char         temp_buffer[512];
  bool         use_buffer = elem_size <= DN_ArrayCountU(temp_buffer);
  DN_TcScratch scratch    = DN_ZeroInit;
  char        *temp       = DN_ZeroInit;
  if (use_buffer) {
    temp = temp_buffer;
  } else {
    scratch = DN_TcScratchBeginArena(NULL, 0);
    temp    = DN_ArenaNewArray(&scratch.arena, char, elem_size, DN_ZMem_No);
  }

  char *lhs = DN_Cast(char *) array + (lhs_index * elem_size);
  char *rhs = DN_Cast(char *) array + (rhs_index * elem_size);
  DN_Memcpy(temp, lhs, elem_size);
  DN_Memcpy(lhs, rhs, elem_size);
  DN_Memcpy(rhs, temp, elem_size);

  if (!use_buffer)
    DN_TcScratchEnd(&scratch);
}

static void DN_QSortInsertion_(void *array, DN_USize array_size, DN_USize elem_size, void *user_context, DN_QSortCompareFunc *compare)
{
  char         temp_buffer[512];
  bool         use_buffer = elem_size <= DN_ArrayCountU(temp_buffer);
  DN_TcScratch scratch    = DN_ZeroInit;
  char        *temp       = DN_ZeroInit;
  if (use_buffer) {
    temp = temp_buffer;
  } else {
    scratch = DN_TcScratchBeginArena(NULL, 0);
    temp    = DN_ArenaNewArray(&scratch.arena, char, elem_size, DN_ZMem_No);
  }

  DN_U8 *array_u8 = DN_Cast(DN_U8 *)array;
  for (DN_USize item_to_insert_index = 1; item_to_insert_index < array_size; item_to_insert_index++) {
    for (DN_USize index = 0; index < item_to_insert_index; index++) {
      DN_U8 *lhs = array_u8 + (index * elem_size);
      DN_U8 *rhs = array_u8 + (item_to_insert_index * elem_size);
      if (compare(lhs, rhs, user_context))
        continue;

      DN_Memcpy(temp, rhs, elem_size);
      for (DN_USize i = item_to_insert_index; i > index; i--)
        DN_QSortSetElem_(array, elem_size, i, i - 1);
      DN_Memcpy(lhs, temp, elem_size);
      break;
    }
  }

  if (!use_buffer)
    DN_TcScratchEnd(&scratch);
}

// NOTE: Three-way partition of [lo, hi) around a pivot (the middle element): [lo, *out_lt) < pivot,
// [*out_lt, *out_gt) == pivot, [*out_gt, hi) > pivot. Handling the equal band explicitly keeps the
// sort well behaved for arrays with many duplicate keys
static void DN_QSortPartition3_(void *array, DN_USize lo, DN_USize hi, DN_USize elem_size, void *user_context, DN_QSortCompareFunc *compare, DN_USize *out_lt, DN_USize *out_gt)
{

  char         temp_buffer[512];
  bool         use_buffer = elem_size <= DN_ArrayCountU(temp_buffer);
  DN_TcScratch scratch    = DN_ZeroInit;
  char        *pivot      = DN_ZeroInit;
  if (use_buffer) {
    pivot = temp_buffer;
  } else {
    scratch = DN_TcScratchBeginArena(NULL, 0);
    pivot   = DN_ArenaNewArray(&scratch.arena, char, elem_size, DN_ZMem_No);
  }

  DN_USize pivot_index = lo + ((hi - lo) / 2);
  DN_Memcpy(pivot, DN_Cast(char *) array + (pivot_index * elem_size), elem_size);

  DN_USize lt = lo;
  DN_USize gt = hi;
  DN_USize index = lo;
  while (index < gt) {
    char *elem = DN_Cast(char *) array + (index * elem_size);
    if (compare(elem, pivot, user_context)) {
      // NOTE: elem < pivot
      DN_QSortSwapElems_(array, elem_size, lt, index);
      lt++;
      index++;
    } else if (compare(pivot, elem, user_context)) {
      // NOTE: elem > pivot
      gt--;
      DN_QSortSwapElems_(array, elem_size, index, gt);
    } else {
      // NOTE: elem == pivot
      index++;
    }
  }

  if (!use_buffer)
    DN_TcScratchEnd(&scratch);

  *out_lt = lt;
  *out_gt = gt;
}

DN_API void DN_QSort_(void *array, DN_USize array_size, DN_USize elem_size, void *user_context, DN_QSortCompareFunc *compare)
{
  if (!array || array_size <= 1 || elem_size == 0 || !compare)
      return;

  DN_U8          *array_u8       = DN_Cast(DN_U8 *)array;
  DN_USize const QSORT_THRESHOLD = 24;

  // NOTE: Non-recursive quick sort. An explicit stack of [lo, hi) ranges is used; we always push the
  // smaller partition and continue with the larger one, which bounds the stack depth to O(log n) (64
  // entries cover any `n` up to 2^64). Ranges at or below the threshold are finished with insertion
  // sort. The three-way partition keeps duplicate-heavy arrays shallow.
  DN_USize stack[64][2];
  DN_USize stack_count = 0;
  DN_USize lo          = 0;
  DN_USize hi          = array_size;

  for (;;) {
    while (hi - lo > QSORT_THRESHOLD) {
      DN_USize lt = 0;
      DN_USize gt = 0;
      DN_QSortPartition3_(array, lo, hi, elem_size, user_context, compare, &lt, &gt);

      // NOTE: [lo, lt) < pivot, [lt, gt) == pivot, [gt, hi) > pivot. Push the smaller side so the
      // stack grows at most logarithmically.
      DN_USize lt_pivot_count =  lt - lo;
      DN_USize gt_pivot_count =  hi - gt;
      if (lt_pivot_count < gt_pivot_count) {
        if (lt_pivot_count > 1) {
          DN_Assert(stack_count < DN_ArrayCountU(stack));
          stack[stack_count][0] = lo;
          stack[stack_count][1] = lt;
          stack_count++;
        }
        lo = gt;
      } else {
        if (gt_pivot_count > 1) {
          DN_Assert(stack_count < DN_ArrayCountU(stack));
          stack[stack_count][0] = gt;
          stack[stack_count][1] = hi;
          stack_count++;
        }
        hi = lt;
      }
    }

    if (hi - lo > 1)
      DN_QSortInsertion_(array_u8 + (lo * elem_size), hi - lo, elem_size, user_context, compare);

    if (stack_count == 0)
      break;

    stack_count--;
    lo = stack[stack_count][0];
    hi = stack[stack_count][1];
  }
}

DN_API bool DN_QSortCompareStr8NaturalAsc(void const* lhs, void const *rhs, void *user_context)
{
  DN_Str8EqCase eq_case  = *DN_Cast(DN_Str8EqCase *) user_context;
  DN_Str8       lhs_str8 = *DN_Cast(DN_Str8 *) lhs;
  DN_Str8       rhs_str8 = *DN_Cast(DN_Str8 *) rhs;
  bool          result   = DN_Str8CompareNatural(lhs_str8, rhs_str8, eq_case) < 0;
  return result;
}

DN_API bool DN_QSortCompareStr8NaturalDesc(void const* lhs, void const *rhs, void *user_context)
{
  DN_Str8EqCase eq_case  = *DN_Cast(DN_Str8EqCase *) user_context;
  DN_Str8       lhs_str8 = *DN_Cast(DN_Str8 *) lhs;
  DN_Str8       rhs_str8 = *DN_Cast(DN_Str8 *) rhs;
  bool          result   = DN_Str8CompareNatural(lhs_str8, rhs_str8, eq_case) > 0;
  return result;
}

DN_API bool DN_QSortCompareStr8LexicographicAsc(void const* lhs, void const *rhs, void *user_context)
{
  DN_Str8EqCase eq_case  = *DN_Cast(DN_Str8EqCase *) user_context;
  DN_Str8       lhs_str8 = *DN_Cast(DN_Str8 *) lhs;
  DN_Str8       rhs_str8 = *DN_Cast(DN_Str8 *) rhs;
  bool          result   = DN_Str8CompareLexicographic(lhs_str8, rhs_str8, eq_case) < 0;
  return result;
}

DN_API bool DN_QSortCompareStr8LexicographicDesc(void const* lhs, void const *rhs, void *user_context)
{
  DN_Str8EqCase eq_case  = *DN_Cast(DN_Str8EqCase *) user_context;
  DN_Str8       lhs_str8 = *DN_Cast(DN_Str8 *) lhs;
  DN_Str8       rhs_str8 = *DN_Cast(DN_Str8 *) rhs;
  bool          result   = DN_Str8CompareLexicographic(lhs_str8, rhs_str8, eq_case) > 0;
  return result;
}

DN_API bool DN_QSortCompareBytesLT(void const* lhs, void const *rhs, void *user_context)
{
  DN_USize elem_size = *DN_Cast(DN_USize *)user_context;
  bool     result    = DN_Memcmp(lhs, rhs, elem_size) < 0;
  return result;
}

DN_API bool DN_QSortCompareBytesGT(void const* lhs, void const *rhs, void *user_context)
{
  DN_USize elem_size = *DN_Cast(DN_USize *)user_context;
  bool result = DN_Memcmp(lhs, rhs, elem_size) > 0;
  return result;
}

DN_API void DN_QSortBytesLT(void *array, DN_USize array_size, DN_USize elem_size)
{
  DN_QSort_(array, array_size, elem_size, &elem_size, DN_QSortCompareBytesLT);
}

DN_API void DN_QSortBytesGT(void *array, DN_USize array_size, DN_USize elem_size)
{
  DN_QSort_(array, array_size, elem_size, &elem_size, DN_QSortCompareBytesGT);
}

DN_API void DN_QSortStr8NaturalAsc(DN_Str8 *array, DN_USize array_size, DN_Str8EqCase eq_case)
{
  DN_QSort_(array, array_size, sizeof(*array), /*user_context=*/ &eq_case, DN_QSortCompareStr8NaturalAsc);
}

DN_API void DN_QSortStr8NaturalDesc(DN_Str8 *array, DN_USize array_size, DN_Str8EqCase eq_case)
{
  DN_QSort_(array, array_size, sizeof(*array), /*user_context=*/ &eq_case, DN_QSortCompareStr8NaturalDesc);
}

DN_API void DN_QSortStr8LexicographicAsc(DN_Str8 *array, DN_USize array_size, DN_Str8EqCase eq_case)
{
  DN_QSort_(array, array_size, sizeof(*array), /*user_context=*/ &eq_case, DN_QSortCompareStr8LexicographicAsc);
}

DN_API void DN_QSortStr8LexicographicDesc(DN_Str8 *array, DN_USize array_size, DN_Str8EqCase eq_case)
{
  DN_QSort_(array, array_size, sizeof(*array), /*user_context=*/ &eq_case, DN_QSortCompareStr8LexicographicDesc);
}

DN_API bool DN_BSearchLessThanBytes(void const *lhs, void const *rhs, void *user_context)
{
  DN_USize elem_size = *DN_Cast(DN_USize *)user_context;
  bool result        = DN_Memcmp(lhs, rhs, elem_size) < 0;
  return result;
}

DN_API DN_BSearchResult DN_BSearch(void const *array, DN_USize count, DN_USize elem_size, void const *find, DN_BSearchType type, void *user_context, DN_BSearchLessThanFunc *less_than)
{
  DN_BSearchResult result = DN_ZeroInit;
  if (!array || count <= 0 || !less_than || !find)
      return result;

  void const *end   = DN_Cast(char *)array + (count * elem_size);
  void const *first = array;
  void const *last  = end;
  while (first != last) {
    DN_USize dist = (DN_Cast(char *)last - DN_Cast(char *)first) / elem_size;
    void const *it = DN_Cast(char *)first + ((dist / 2) * elem_size);
    bool advance_first = false;
    if (type == DN_BSearchType_UpperBound)
      advance_first = !less_than(find, it, user_context);
    else
      advance_first = less_than(it, find, user_context);

    if (advance_first)
      first = DN_Cast(char *)it + (1 * elem_size);
    else
      last  = it;
  }

  switch (type) {
    case DN_BSearchType_Match: {
        result.found = first != end && !less_than(find, first, user_context);
    } break;

    case DN_BSearchType_LowerBound: /*FALLTHRU*/
    case DN_BSearchType_UpperBound: {
        result.found = first != end;
    } break;
  }

  result.index = (DN_Cast(char *)first - DN_Cast(char *)array) / elem_size;
  return result;
}

DN_API DN_BSearchResult DN_BSearchBytes(void const *array, DN_USize count, DN_USize elem_size, void const *find, DN_BSearchType type)
{
  DN_BSearchResult result = DN_BSearch(array, count, elem_size, find, type, &elem_size, DN_BSearchLessThanBytes);
  return result;
}

DN_API DN_BSearchResult DN_BSearchUSize(DN_USize const *array, DN_USize count, DN_USize find, DN_BSearchType type)
{
  DN_BSearchResult result = DN_BSearchBytes(array, count, sizeof(*array), &find, type);
  return result;
}

DN_API DN_BSearchResult DN_BSearchU64(DN_U64 const *array, DN_USize count, DN_U64 find, DN_BSearchType type)
{
  DN_BSearchResult result = DN_BSearchBytes(array, count, sizeof(*array), &find, type);
  return result;
}

DN_API DN_BSearchResult DN_BSearchU32(DN_U32 const *array, DN_USize count, DN_U32 find, DN_BSearchType type)
{
  DN_BSearchResult result = DN_BSearchBytes(array, count, sizeof(*array), &find, type);
  return result;
}

#define DN_PCG_DEFAULT_MULTIPLIER_64 6364136223846793005ULL
#define DN_PCG_DEFAULT_INCREMENT_64  1442695040888963407ULL
DN_API DN_Pcg32 DN_Pcg32Init(DN_U64 seed)
{
  DN_Pcg32 result = DN_ZeroInit;
  DN_Pcg32Next(&result);
  result.state += seed;
  DN_Pcg32Next(&result);
  return result;
}

DN_API DN_U32 DN_Pcg32Next(DN_Pcg32 *rng)
{
  DN_U64 state = rng->state;
  rng->state     = state * DN_PCG_DEFAULT_MULTIPLIER_64 + DN_PCG_DEFAULT_INCREMENT_64;

  // XSH-RR
  DN_U32 value = (DN_U32)((state ^ (state >> 18)) >> 27);
  int      rot   = state >> 59;
  return rot ? (value >> rot) | (value << (32 - rot)) : value;
}

DN_API DN_U64 DN_Pcg32Next64(DN_Pcg32 *rng)
{
  DN_U64 value = DN_Pcg32Next(rng);
  value <<= 32;
  value |= DN_Pcg32Next(rng);
  return value;
}

DN_API DN_U32 DN_Pcg32Range(DN_Pcg32 *rng, DN_U32 low, DN_U32 high)
{
  DN_U32 bound     = high - low;
  DN_U32 threshold = -(DN_I32)bound % bound;

  for (;;) {
    DN_U32 r = DN_Pcg32Next(rng);
    if (r >= threshold)
      return low + (r % bound);
  }
}

DN_API DN_F32 DN_Pcg32NextF32(DN_Pcg32 *rng)
{
  DN_U32 x = DN_Pcg32Next(rng);
  return (DN_F32)(DN_I32)(x >> 8) * 0x1.0p-24f;
}

DN_API DN_F64 DN_Pcg32NextF64(DN_Pcg32 *rng)
{
  DN_U64 x = DN_Pcg32Next64(rng);
  return (DN_F64)(DN_I64)(x >> 11) * 0x1.0p-53;
}

DN_API void DN_Pcg32Advance(DN_Pcg32 *rng, DN_U64 delta)
{
  DN_U64 cur_mult = DN_PCG_DEFAULT_MULTIPLIER_64;
  DN_U64 cur_plus = DN_PCG_DEFAULT_INCREMENT_64;

  DN_U64 acc_mult = 1;
  DN_U64 acc_plus = 0;

  while (delta != 0) {
    if (delta & 1) {
      acc_mult *= cur_mult;
      acc_plus = acc_plus * cur_mult + cur_plus;
    }
    cur_plus = (cur_mult + 1) * cur_plus;
    cur_mult *= cur_mult;
    delta >>= 1;
  }

  rng->state = acc_mult * rng->state + acc_plus;
}

// Default values recommended by: http://isthe.com/chongo/tech/comp/fnv/
DN_API DN_U32 DN_Fnv1aHashU32FromBytes(void const *bytes, DN_USize count, DN_U32 hash)
{
  DN_U8 const *buffer = DN_Cast(DN_U8 const *)bytes;
  for (DN_USize i = 0; i < count; i++)
    hash = (buffer[i] ^ hash) * 16777619 /*FNV Prime*/;
  return hash;
}

DN_API DN_U64 DN_Fnv1aHashU64FromBytes(void const *bytes, DN_USize count, DN_U64 hash)
{
    DN_U8 const *buffer = DN_Cast(DN_U8 const *)bytes;
    for (DN_USize i = 0; i < count; i++)
        hash = (buffer[i] ^ hash) * 1099511628211 /*FNV Prime*/;
    return hash;
}

/*-----------------------------------------------------------------------------
 * MurmurHash3 was written by Austin Appleby, and is placed in the public
 * domain.
 *
 * This implementation was written by Shane Day, and is also public domain.
 *
 * This is a portable ANSI C implementation of MurmurHash3_x86_32 (Murmur3A)
 * with support for progressive processing.
 */

/*-----------------------------------------------------------------------------
If you want to understand the MurmurHash algorithm you would be much better
off reading the original source. Just point your browser at:
http://code.google.com/p/smhasher/source/browse/trunk/MurmurHash3.cpp


What this version provides?

1. Progressive data feeding. Useful when the entire payload to be hashed
does not fit in memory or when the data is streamed through the application.
Also useful when hashing a number of strings with a common prefix. A partial
hash of a prefix string can be generated and reused for each suffix string.

2. Portability. Plain old C so that it should compile on any old compiler.
Both CPU endian and access-alignment neutral, but avoiding inefficient code
when possible depending on CPU capabilities.

3. Drop in. I personally like nice self contained public domain code, making it
easy to pilfer without loads of refactoring to work properly in the existing
application code & makefile structure and mucking around with licence files.
Just copy PMurHash.h and PMurHash.c and you're ready to go.


How does it work?

We can only process entire 32 bit chunks of input, except for the very end
that may be shorter. So along with the partial hash we need to give back to
the caller a carry containing up to 3 bytes that we were unable to process.
This carry also needs to record the number of bytes the carry holds. I use
the low 2 bits as a count (0..3) and the carry bytes are shifted into the
high byte in stream order.

To handle endianess I simply use a macro that reads a uint32_t and define
that macro to be a direct read on little endian machines, a read and swap
on big endian machines, or a byte-by-byte read if the endianess is unknown.

-----------------------------------------------------------------------------*/
/* MSVC warnings we choose to ignore */
#if defined(_MSC_VER)
  #pragma warning(push)
  #pragma warning(disable: 4127) /* conditional expression is constant */
#endif

/*-----------------------------------------------------------------------------
 * Endianess, misalignment capabilities and util macros
 *
 * The following 3 macros are defined in this section. The other macros defined
 * are only needed to help derive these 3.
 *
 * DN_M3H_READ_UINT32(x)   Read a little endian unsigned 32-bit int
 * DN_M3H_UNALIGNED_SAFE   Defined if DN_M3H_READ_UINT32 works on non-word boundaries
 * DN_M3H_ROTL32(x,r)      Rotate x left by r bits
 */

/* Convention is to define __BYTE_ORDER == to one of these values */
#if !defined(DN_M3H__BIG_ENDIAN)
  #define DN_M3H__BIG_ENDIAN 4321
#endif
#if !defined(DN_M3H__LITTLE_ENDIAN)
  #define DN_M3H__LITTLE_ENDIAN 1234
#endif

/* I386 */
#if defined(_M_IX86) || defined(__i386__) || defined(__i386) || defined(i386)
  #define DN_M3H__BYTE_ORDER DN_M3H__LITTLE_ENDIAN
  #define DN_M3H_UNALIGNED_SAFE
#endif

/* gcc 'may' define DN_M3H__LITTLE_ENDIAN__ or DN_M3H__BIG_ENDIAN__ to 1 (Note the trailing __),
 * or even _LITTLE_ENDIAN or _BIG_ENDIAN (Note the single _ prefix) */
#if !defined(DN_M3H__BYTE_ORDER)
  #if defined(DN_M3H__LITTLE_ENDIAN__) && DN_M3H__LITTLE_ENDIAN__==1 || defined(_LITTLE_ENDIAN) && _LITTLE_ENDIAN==1
    #define DN_M3H__BYTE_ORDER DN_M3H__LITTLE_ENDIAN
  #elif defined(DN_M3H__BIG_ENDIAN__) && DN_M3H__BIG_ENDIAN__==1 || defined(_BIG_ENDIAN) && _BIG_ENDIAN==1
    #define DN_M3H__BYTE_ORDER DN_M3H__BIG_ENDIAN
  #endif
#endif

/* gcc (usually) defines xEL/EB macros for ARM and MIPS endianess */
#if !defined(DN_M3H__BYTE_ORDER)
  #if defined(__ARMEL__) || defined(__MIPSEL__)
    #define DN_M3H__BYTE_ORDER DN_M3H__LITTLE_ENDIAN
  #endif
  #if defined(__ARMEB__) || defined(__MIPSEB__)
    #define DN_M3H__BYTE_ORDER DN_M3H__BIG_ENDIAN
  #endif
#endif

/* Now find best way we can to DN_M3H_READ_UINT32 */
#if DN_M3H__BYTE_ORDER==DN_M3H__LITTLE_ENDIAN
  /* CPU endian matches murmurhash algorithm, so read 32-bit word directly */
  #define DN_M3H_READ_UINT32(ptr)   (*((DN_U32*)(ptr)))
#elif DN_M3H__BYTE_ORDER==DN_M3H__BIG_ENDIAN
  /* TODO: Add additional cases below where a compiler provided bswap32 is available */
  #if defined(__GNUC__) && (__GNUC__>4 || (__GNUC__==4 && __GNUC_MINOR__>=3))
    #define DN_M3H_READ_UINT32(ptr)   (__builtin_bswap32(*((DN_U32*)(ptr))))
  #else
    /* Without a known fast bswap32 we're just as well off doing this */
    #define DN_M3H_READ_UINT32(ptr)   (ptr[0]|ptr[1]<<8|ptr[2]<<16|ptr[3]<<24)
    #define DN_M3H_UNALIGNED_SAFE
  #endif
#else
  /* Unknown endianess so last resort is to read individual bytes */
  #define DN_M3H_READ_UINT32(ptr)   (ptr[0]|ptr[1]<<8|ptr[2]<<16|ptr[3]<<24)

  /* Since we're not doing word-reads we can skip the messing about with realignment */
  #define DN_M3H_UNALIGNED_SAFE
#endif

/* Find best way to ROTL32 */
#if defined(_MSC_VER)
  #include <stdlib.h>  /* Microsoft put _rotl declaration in here */
  #define DN_M3H_ROTL32(x,r)  _rotl(x,r)
#else
  /* gcc recognises this code and generates a rotate instruction for CPUs with one */
  #define DN_M3H_ROTL32(x,r)  (((DN_U32)x << r) | ((DN_U32)x >> (32 - r)))
#endif


/*-----------------------------------------------------------------------------
 * Core murmurhash algorithm macros */

#define DN_M3H_C1  (0xcc9e2d51)
#define DN_M3H_C2  (0x1b873593)

/* This is the main processing body of the algorithm. It operates
 * on each full 32-bits of input. */
#define DN_M3H_DOBLOCK(h1, k1) do{ \
        k1 *= DN_M3H_C1; \
        k1 = DN_M3H_ROTL32(k1,15); \
        k1 *= DN_M3H_C2; \
        \
        h1 ^= k1; \
        h1 = DN_M3H_ROTL32(h1,13); \
        h1 = h1*5+0xe6546b64; \
    }while(0)

/* Append unaligned bytes to carry, forcing hash churn if we have 4 bytes */
/* cnt=bytes to process, h1=name of h1 var, c=carry, n=bytes in c, ptr/len=payload */
#define DN_M3H_DOBYTES(cnt, h1, c, n, ptr, len) do{ \
    int _i = cnt; \
    while(_i--) { \
        c = c>>8 | *ptr++<<24; \
        n++; len--; \
        if(n==4) { \
            DN_M3H_DOBLOCK(h1, c); \
            n = 0; \
        } \
    } }while(0)

/*---------------------------------------------------------------------------*/

/* Main hashing function. Initialise carry to 0 and h1 to 0 or an initial seed
 * if wanted. Both ph1 and pcarry are required arguments. */
DN_API void DN_Murmur3HashRawProcess(DN_U32 *ph1, DN_U32 *pcarry, const void *key, int len)
{
  DN_U32 h1 = *ph1;
  DN_U32 c = *pcarry;

  const uint8_t *ptr = (uint8_t*)key;
  const uint8_t *end;

  /* Extract carry count from low 2 bits of c value */
  int n = c & 3;

#if defined(DN_M3H_UNALIGNED_SAFE)
  /* This CPU handles unaligned word access */

  /* Consume any carry bytes */
  int i = (4-n) & 3;
  if(i && i <= len) {
    DN_M3H_DOBYTES(i, h1, c, n, ptr, len);
  }

  /* Process 32-bit chunks */
  end = ptr + len/4*4;
  for( ; ptr < end ; ptr+=4) {
    DN_U32 k1 = DN_M3H_READ_UINT32(ptr);
    DN_M3H_DOBLOCK(h1, k1);
  }

#else /*DN_M3H_UNALIGNED_SAFE*/
  /* This CPU does not handle unaligned word access */

  /* Consume enough so that the next data byte is word aligned */
  int i = -(long)ptr & 3;
  if(i && i <= len) {
      DN_M3H_DOBYTES(i, h1, c, n, ptr, len);
  }

  /* We're now aligned. Process in aligned blocks. Specialise for each possible carry count */
  end = ptr + len/4*4;
  switch(n) { /* how many bytes in c */
  case 0: /* c=[----]  w=[3210]  b=[3210]=w            c'=[----] */
    for( ; ptr < end ; ptr+=4) {
      DN_U32 k1 = DN_M3H_READ_UINT32(ptr);
      DN_M3H_DOBLOCK(h1, k1);
    }
    break;
  case 1: /* c=[0---]  w=[4321]  b=[3210]=c>>24|w<<8   c'=[4---] */
    for( ; ptr < end ; ptr+=4) {
      DN_U32 k1 = c>>24;
      c = DN_M3H_READ_UINT32(ptr);
      k1 |= c<<8;
      DN_M3H_DOBLOCK(h1, k1);
    }
    break;
  case 2: /* c=[10--]  w=[5432]  b=[3210]=c>>16|w<<16  c'=[54--] */
    for( ; ptr < end ; ptr+=4) {
      DN_U32 k1 = c>>16;
      c = DN_M3H_READ_UINT32(ptr);
      k1 |= c<<16;
      DN_M3H_DOBLOCK(h1, k1);
    }
    break;
  case 3: /* c=[210-]  w=[6543]  b=[3210]=c>>8|w<<24   c'=[654-] */
    for( ; ptr < end ; ptr+=4) {
      DN_U32 k1 = c>>8;
      c = DN_M3H_READ_UINT32(ptr);
      k1 |= c<<24;
      DN_M3H_DOBLOCK(h1, k1);
    }
  }
#endif /*DN_M3H_UNALIGNED_SAFE*/

  /* Advance over whole 32-bit chunks, possibly leaving 1..3 bytes */
  len -= len/4*4;

  /* Append any remaining bytes into carry */
  DN_M3H_DOBYTES(len, h1, c, n, ptr, len);

  /* Copy out new running hash and carry */
  *ph1 = h1;
  *pcarry = (c & ~0xff) | n;
} 

/*---------------------------------------------------------------------------*/

/* Finalize a hash. To match the original Murmur3A the total_length must be provided */
DN_API DN_U32 DN_Murmur3HashRawResult(DN_U32 h, DN_U32 carry, DN_U32 total_length)
{
  DN_U32 k1;
  int n = carry & 3;
  if(n) {
    k1 = carry >> (4-n)*8;
    k1 *= DN_M3H_C1; k1 = DN_M3H_ROTL32(k1,15); k1 *= DN_M3H_C2; h ^= k1;
  }
  h ^= total_length;

  /* fmix */
  h ^= h >> 16;
  h *= 0x85ebca6b;
  h ^= h >> 13;
  h *= 0xc2b2ae35;
  h ^= h >> 16;

  return h;
}

/*---------------------------------------------------------------------------*/

/* Murmur3A compatable all-at-once */
DN_API DN_U32 DN_Murmur3Hash(DN_U32 seed, const void *key, int len)
{
  DN_U32 h1=seed, carry=0;
  DN_Murmur3HashRawProcess(&h1, &carry, key, len);
  DN_U32 result = DN_Murmur3HashRawResult(h1, carry, len);
  return result;
}

DN_API DN_Murmur3Context DN_Murmur3HashInit(DN_U32 seed)
{
  DN_Murmur3Context result = DN_ZeroInit;
  result.it                = seed;
  return result;
}

DN_API void DN_Murmur3HashUpdate(DN_Murmur3Context *ctx, const void *key, int len)
{
  if (len > 0) {
    DN_Murmur3HashRawProcess(&ctx->it, &ctx->carry, key, len);
    ctx->bytes_count += len;
  }
}

DN_API DN_U32 DN_Murmur3HashFinish(DN_Murmur3Context const *ctx)
{
  DN_U32 result = DN_Murmur3HashRawResult(ctx->it, ctx->carry, ctx->bytes_count);
  return result;
}

#if defined(_MSC_VER)
  #pragma warning(pop)
#endif

DN_API DN_Str8x32 DN_Str8x32FromAnsiColourCodeU8Rgb(DN_AnsiColourMode mode, DN_U8 r, DN_U8 g, DN_U8 b)
{
  DN_Str8x32 result = DN_Str8x32FromFmt("\x1b[%d;2;%u;%u;%um",
                                        mode == DN_AnsiColourMode_Fg ? 38 : 48,
                                        r,
                                        g,
                                        b);
  return result;
}

DN_API DN_Str8x32 DN_Str8x32FromAnsiColourCodeV3F32Rgb255(DN_AnsiColourMode mode, DN_V3F32 rgb_255)
{
  DN_Str8x32 result = DN_Str8x32FromAnsiColourCodeU8Rgb(mode, DN_Cast(DN_U8)rgb_255.r, DN_Cast(DN_U8)rgb_255.g, DN_Cast(DN_U8)rgb_255.b);
  return result;
}

DN_API DN_Str8x32 DN_Str8x32FromAnsiColourCodeU32Rgb(DN_AnsiColourMode mode, DN_U32 value)
{
  DN_U8      r      = DN_Cast(DN_U8)(value >> 24);
  DN_U8      g      = DN_Cast(DN_U8)(value >> 16);
  DN_U8      b      = DN_Cast(DN_U8)(value >> 8);
  DN_Str8x32 result = DN_Str8x32FromAnsiColourCodeU8Rgb(mode, r, g, b);
  return result;
}

DN_API DN_Str8 DN_Str8FromStr8AnsiColourU8RgbArena(DN_AnsiColourMode mode, DN_Str8 str8, DN_U8 r, DN_U8 g, DN_U8 b, DN_Arena *arena)
{
  DN_Str8x32 ansi   = DN_Str8x32FromAnsiColourCodeU8Rgb(mode, r, g, b);
  DN_Str8    result = DN_Str8FmtArena(arena, "%.*s%.*s%s", DN_Str8PrintFmt(ansi), DN_Str8PrintFmt(str8), DN_AnsiCodeResetLit);
  return result;
}

DN_API DN_Str8 DN_Str8FromStr8AnsiColourV3F32Rgb255Arena(DN_AnsiColourMode mode, DN_Str8 str8, DN_V3F32 rgb_255, DN_Arena *arena)
{
  DN_Str8 result = DN_Str8FromStr8AnsiColourU8RgbArena(mode, str8, DN_Cast(DN_U8)rgb_255.r, DN_Cast(DN_U8)rgb_255.g, DN_Cast(DN_U8)rgb_255.b, arena);
  return result;
}

DN_API DN_Str8 DN_Str8AnsiColourU8RgbFromFmtVArena(DN_AnsiColourMode mode, DN_U8 r, DN_U8 g, DN_U8 b, DN_Arena *arena, char const *fmt, va_list args)
{
  DN_TcScratch scratch = DN_TcScratchBeginArena(&arena, 1);
  DN_Str8      string  = DN_Str8FmtVArena(&scratch.arena, fmt, args);
  DN_Str8      result  = DN_Str8FromStr8AnsiColourU8RgbArena(mode, string, r, g, b, arena);
  DN_TcScratchEnd(&scratch);
  return result;
}

DN_API DN_Str8 DN_Str8FmtAnsiColourU8RgbArena(DN_AnsiColourMode mode, DN_U8 r, DN_U8 g, DN_U8 b, DN_Arena *arena, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8 result = DN_Str8AnsiColourU8RgbFromFmtVArena(mode, r, g, b, arena, fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8 DN_Str8FmtAnsiColourV3F32Rgb255Arena(DN_AnsiColourMode mode, DN_V3F32 rgb_255, DN_Arena *arena, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Str8 result = DN_Str8AnsiColourU8RgbFromFmtVArena(mode, DN_Cast(DN_U8)rgb_255.r, DN_Cast(DN_U8)rgb_255.g, DN_Cast(DN_U8)rgb_255.b, arena, fmt, args);
  va_end(args);
  return result;
}

DN_API DN_LogPrefixSize DN_LogMakePrefix(DN_LogStyle style, DN_LogTypeParam type, DN_CallSite call_site, DN_LogDate date, char *dest, DN_USize dest_size)
{
  DN_Str8 type_str8 = type.str8;
  if (type.is_u32_enum) {
    switch (type.u32) {
      case DN_LogType_Debug:   type_str8 = DN_Str8Lit("DEBUG"); break;
      case DN_LogType_Info:    type_str8 = DN_Str8Lit("INFO "); break;
      case DN_LogType_Warning: type_str8 = DN_Str8Lit("WARN");  break;
      case DN_LogType_Error:   type_str8 = DN_Str8Lit("ERROR"); break;
      case DN_LogType_Count:   type_str8 = DN_Str8Lit("BADXX"); break;
    }
  }

  static DN_USize max_type_length = 0;
  max_type_length                 = DN_Max(max_type_length, type_str8.count);
  int type_padding                = DN_Cast(int)(max_type_length - type_str8.count);

  DN_Str8x32 colour_esc = DN_ZeroInit;
  DN_Str8    bold_esc   = DN_ZeroInit;
  DN_Str8    reset_esc  = DN_ZeroInit;
  if (style.colour) {
    bold_esc   = DN_Str8Lit(DN_AnsiCodeBoldLit);
    reset_esc  = DN_Str8Lit(DN_AnsiCodeResetLit);
    colour_esc = DN_Str8x32FromAnsiColourCodeU8Rgb(DN_AnsiColourMode_Fg, style.r, style.g, style.b);
  }

  DN_Str8 file_name = DN_Str8FileNameFromPath(call_site.file);
  int     size      = DN_Snprintf(dest,
                         DN_Cast(int)dest_size,
                         "%04u-%02u-%02uT%02u:%02u:%02u" // date
                         "%.*s"                          // colour
                         "%.*s"                          // bold
                         " %.*s"                         // type
                         "%.*s"                          // type padding
                         "%.*s"                          // reset
                         " %.*s"                         // file name
                         ":%05u "                        // line number
                         ,
                         date.year,
                         date.month,
                         date.day,
                         date.hour,
                         date.minute,
                         date.second,
                         DN_Str8PrintFmt(colour_esc), // colour
                         DN_Str8PrintFmt(bold_esc),   // bold
                         DN_Str8PrintFmt(type_str8),  // type
                         DN_Cast(int) type_padding,
                         "",                          // type padding
                         DN_Str8PrintFmt(reset_esc),  // reset
                         DN_Str8PrintFmt(file_name),  // file name
                         call_site.line); // line number

  static DN_USize max_header_length  = 0;
  DN_USize        size_no_ansi_codes = size - colour_esc.count - reset_esc.count - bold_esc.count;
  max_header_length                  = DN_Max(max_header_length, size_no_ansi_codes);
  DN_USize header_padding            = max_header_length - size_no_ansi_codes;

  DN_LogPrefixSize result = DN_ZeroInit;
  result.count            = size;
  result.padding          = header_padding;
  return result;
}

DN_API void DN_LogSetPrintFunc(DN_LogPrintFunc *print_func, void *user_data)
{
  DN_Core *dn            = DN_Get();
  dn->print_func         = print_func;
  dn->print_func_context = user_data;
}

DN_API void DN_LogPrintFV(DN_LogTypeParam type, DN_CallSite call_site, DN_LogFlags flags, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_Core *dn = DN_Get();
  if (type.is_u32_enum) {
    DN_Assert(dn->log_level_to_show_from >= 0);
    if (type.u32 < DN_Cast(DN_U32) dn->log_level_to_show_from)
      return;
  }
  DN_LogPrintFunc *func = dn->print_func;
  if (func)
    func(type, dn->print_func_context, call_site, flags, fmt, args);
}

DN_API void DN_LogPrintF(DN_LogTypeParam type, DN_CallSite call_site, DN_LogFlags flags, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_LogPrintFV(type, call_site, flags, fmt, args);
  va_end(args);
}

DN_API DN_LogTypeParam DN_LogTypeParamFromType(DN_LogType type)
{
  DN_LogTypeParam result = DN_ZeroInit;
  result.is_u32_enum     = true;
  result.u32             = type;
  return result;
}

#if DN_WITH_OS
DN_API DN_StackTrace DN_StackTraceNowAllocator(DN_Allocator allocator, DN_U16 limit)
{
  DN_StackTrace result = DN_ZeroInit;
#if defined(DN_OS_WIN32)
  if (!allocator.context && allocator.type != DN_AllocatorType_MemAlloc)
    return result;

  static DN_TicketMutex mutex = DN_ZeroInit;
  DN_U64   raw_frames[256]    = DN_ZeroInit;
  DN_USize raw_frames_count   = 0;
  if (limit > DN_ArrayCountU(raw_frames))
    limit = DN_Cast(DN_U16) DN_ArrayCountU(raw_frames);
  DN_TicketMutexBegin(&mutex);
  {
    HANDLE thread  = GetCurrentThread();
    result.process = GetCurrentProcess();

    DN_OsW32Core *w32 = DN_Os_W32GetCore();
    if (!w32->sym_initialised) {
      w32->sym_initialised = true;
      SymSetOptions(SYMOPT_LOAD_LINES);
      if (!SymInitialize(result.process, NULL /*UserSearchPath*/, true /*fInvadeProcess*/)) {
        // NOTE: We avoid our thread-context scratch allocators because they might currently be
        // traced in mem debugger. If so we can get into recursive loop as the trace includes a stack
        // trace. This is an exceptional error, we take a heap alloc, so be it.
        DN_Allocator os_allocator = DN_AllocatorFromOsMemAlloc();
        DN_OsW32Error error       = DN_Os_W32ErrorFromLastErrorAllocator(os_allocator);
        DN_LogErrorF("SymInitialize failed, stack trace can not be generated (%lu): %.*s\n", error.code, DN_Str8PrintFmt(error.msg));
        DN_AllocatorDealloc(os_allocator, error.msg.data, error.msg.count + 1);
      }
    }

    CONTEXT context;
    RtlCaptureContext(&context);

    STACKFRAME64 frame     = DN_ZeroInit;
    frame.AddrPC.Offset    = context.Rip;
    frame.AddrPC.Mode      = AddrModeFlat;
    frame.AddrFrame.Offset = context.Rbp;
    frame.AddrFrame.Mode   = AddrModeFlat;
    frame.AddrStack.Offset = context.Rsp;
    frame.AddrStack.Mode   = AddrModeFlat;

    while (raw_frames_count < limit) {
      if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64,
                       result.process,
                       thread,
                       &frame,
                       &context,
                       NULL /*ReadMemoryRoutine*/,
                       SymFunctionTableAccess64,
                       SymGetModuleBase64,
                       NULL /*TranslateAddress*/))
        break;

      // NOTE: It might be useful one day to use frame.AddrReturn.Offset.
      // If AddrPC.Offset == AddrReturn.Offset then we can detect recursion.
      DN_LArrayAppend(raw_frames, &raw_frames_count, frame.AddrPC.Offset);
    }
  }
  DN_TicketMutexEnd(&mutex);

  result.count  = DN_Cast(DN_U16) raw_frames_count;
  result.frames = DN_AllocatorNewArrayZ(allocator, DN_StackTraceFrame, result.count);
  DN_Assert(result.frames);

  // NOTE: Assign the address into the stack frames. We do not fill in the frame metadata, the
  // caller has to resolve this themselves when they're ready
  for (DN_ForItSize(it, DN_StackTraceFrame, result.frames, result.count))
    it.data->address = raw_frames[it.index];

#else
  (void)limit;
  (void)allocator;
#endif
  return result;
}

DN_API DN_StackTrace DN_StackTraceNowArena(DN_Arena *arena, DN_U16 limit)
{
  DN_Allocator  allocator = DN_AllocatorFromArena(arena);
  DN_StackTrace result    = DN_StackTraceNowAllocator(allocator, limit);
  return result;
}

DN_API DN_Str8 DN_Str8FromStackTraceAllocator(DN_Allocator allocator, DN_StackTrace const *trace, DN_U16 skip)
{
  DN_Str8 result = DN_ZeroInit;
  if (!trace || trace->count < skip)
    return result;

  DN_USize frames_count = trace->count - skip;
  DN_USize total_size = 0;

  // NOTE: Determine how many bytes we need in the string
  DN_Str8 unknown_function_str8  = DN_Str8Lit("<unknown function>");
  DN_Str8 unknown_file_name_str8 = DN_Str8Lit("<unknown file>");
  for (DN_USize offset = 0; offset < frames_count; offset++) {
    DN_StackTraceFrame* frame = trace->frames + (skip + offset);
    bool has_symbols = trace->resolved && (frame->file_name.count || frame->function_name.count);
    if (has_symbols) {
      DN_Str8 file_name      = frame->file_name.count ? frame->file_name : unknown_file_name_str8;
      DN_Str8 function_name  = frame->function_name.count ? frame->function_name : unknown_function_str8;
      DN_Str8x32 line_number = DN_Str8x32FromFmt("(%zu): ", DN_Cast(DN_USize) frame->line_number);
      total_size            += file_name.count + line_number.count + function_name.count;
    } else {
      DN_Str8x32 address = DN_Str8x32FromFmt("0x%016" PRIx64, frame->address);
      total_size        += address.count;
    }

    if ((offset + 1) < frames_count)
      total_size += 1; // NOTE: Newline between frames
  }

  // NOTE: Build the string
  result = DN_Str8AllocAllocator(total_size, DN_ZMem_No, allocator);
  if (result.data) {
    DN_USize write_count = 0;
    for (DN_USize offset = 0; offset < frames_count; offset++) {
      if (offset)
        result.data[write_count++] = '\n';
      DN_StackTraceFrame* frame = trace->frames + (skip + offset);
      bool has_symbols = trace->resolved && (frame->file_name.count || frame->function_name.count);

      if (has_symbols) {
        DN_Str8 file_name      = frame->file_name.count ? frame->file_name : unknown_file_name_str8;
        DN_Str8 function_name  = frame->function_name.count ? frame->function_name : unknown_function_str8;
        DN_Str8x32 line_number = DN_Str8x32FromFmt("(%zu): ", DN_Cast(DN_USize) frame->line_number);
        DN_PArrayAppendArray(result.data, &write_count, result.count, file_name.data, file_name.count);
        DN_PArrayAppendArray(result.data, &write_count, result.count, line_number.data, line_number.count);
        DN_PArrayAppendArray(result.data, &write_count, result.count, function_name.data, function_name.count);
      } else {
        DN_Str8x32 address = DN_Str8x32FromFmt("0x%016" PRIx64, frame->address);
        DN_PArrayAppendArray(result.data, &write_count, result.count, address.data, address.count);
      }
    }
    DN_Assert(write_count == result.count);
  }
  return result;
}

DN_API DN_Str8 DN_Str8FromStackTraceArena(DN_Arena *arena, DN_StackTrace const *trace, DN_U16 skip)
{
  DN_Allocator allocator = DN_AllocatorFromArena(arena);
  DN_Str8 result         = DN_Str8FromStackTraceAllocator(allocator, trace, skip);
  return result;
}

DN_API DN_Str8 DN_Str8FromStackTraceNowOsMemAlloc(DN_U16 limit, DN_U16 skip)
{
  DN_Allocator  os_allocator = DN_AllocatorFromOsMemAlloc();
  DN_StackTrace trace        = DN_StackTraceNowAllocator(os_allocator, limit);
  DN_StackTraceSymboliseAllocator(os_allocator, &trace);

  DN_Str8 result = DN_Str8FromStackTraceAllocator(os_allocator, &trace, skip);
  DN_StackTraceDealloc(os_allocator, &trace);
  return result;
}

DN_API DN_Str8 DN_Str8FromStackTraceNowAllocator(DN_Allocator allocator, DN_U16 limit, DN_U16 skip)
{
  // NOTE: The frames and the symbolised strings are allocated from the thread's scratch arena and
  // are reclaimed when the scratch is ended. Only the resulting string is allocated from `allocator`.
  DN_TcScratch  scratch = DN_TcScratchBeginAllocator(&allocator, 1);
  DN_StackTrace trace   = DN_StackTraceNowArena(&scratch.arena, limit);
  DN_StackTraceSymboliseAllocator(DN_AllocatorFromArena(&scratch.arena), &trace);
  DN_Str8 result = DN_Str8FromStackTraceAllocator(allocator, &trace, skip);
  DN_TcScratchEnd(&scratch);
  return result;
}

DN_API DN_Str8 DN_Str8FromStackTraceNowArena(DN_Arena *arena, DN_U16 limit, DN_U16 skip)
{
  DN_Allocator allocator = DN_AllocatorFromArena(arena);
  DN_Str8      result    = DN_Str8FromStackTraceNowAllocator(allocator, limit, skip);
  return result;
}

#if defined(DN_OS_WIN32)
typedef struct DN_StackTraceFrame16
{
  DN_Str16 file_name;
  DN_Str16 function_name;
  DN_U64   line_number;
} DN_StackTraceFrame16;

// NOTE: Resolves a raw frame into wide strings without allocating. `file_name` points into DbgHelp's
// own storage and `function_name` into `symbol_buffer`, so both must be consumed before the next
// symbol lookup.
static DN_StackTraceFrame16 DN_StackTraceFrame16FromRawFrame_(void *process, DN_U64 frame_address, void *symbol_buffer, DN_USize symbol_buffer_size)
{
  // NOTE: Get line+filename
  IMAGEHLP_LINEW64 line;
  line.SizeOfStruct       = sizeof(line);
  DWORD line_displacement = 0;
  if (!SymGetLineFromAddrW64(process, frame_address, &line_displacement, &line))
    line = DN_Literal(IMAGEHLP_LINEW64)DN_ZeroInit;

  // NOTE: Get function name
  DN_Memset(symbol_buffer, 0, symbol_buffer_size);
  SYMBOL_INFOW *symbol       = DN_Cast(SYMBOL_INFOW *) symbol_buffer;
  symbol->SizeOfStruct       = sizeof(*symbol);
  symbol->MaxNameLen         = DN_Cast(DWORD)(symbol_buffer_size - sizeof(*symbol));

  uint64_t symbol_displacement = 0; // Offset to the beginning of the symbol to the address
  SymFromAddrW(process, frame_address, &symbol_displacement, symbol);

  // NOTE: Construct result
  DN_StackTraceFrame16 result = DN_ZeroInit;
  result.file_name            = DN_Str16FromPtr(line.FileName, DN_CStr16Count(line.FileName));
  result.function_name        = DN_Str16FromPtr(symbol->Name, symbol->NameLen);
  result.line_number          = line.LineNumber;
  return result;
}
#endif

DN_API void DN_StackTraceSymboliseAllocator(DN_Allocator allocator, DN_StackTrace* trace)
{
  if (trace->resolved)
    return;
#if defined(DN_OS_WIN32)
  for (DN_ForItSize(it, DN_StackTraceFrame, trace->frames, trace->count)) {
    union {
      SYMBOL_INFOW align_;
      char         symbol_buffer[sizeof(SYMBOL_INFOW) + (MAX_SYM_NAME * sizeof(wchar_t))];
    } symbol_storage = DN_ZeroInit;
    DN_StackTraceFrame*  frame   = it.data;
    DN_StackTraceFrame16 frame16 = DN_StackTraceFrame16FromRawFrame_(trace->process, frame->address, symbol_storage.symbol_buffer, sizeof(symbol_storage.symbol_buffer));
    frame->line_number           = frame16.line_number;
    if (frame16.file_name.count)
      frame->file_name = DN_Os_W32Str8FromStr16Allocator(allocator, frame16.file_name);
    if (frame16.function_name.count)
      frame->function_name = DN_Os_W32Str8FromStr16Allocator(allocator, frame16.function_name);
  }

  trace->resolved = true;
  DN_Assert(trace->resolved);
#else
  // TODO: Implement the symboliser
  (void)allocator;
#endif
}

DN_API void DN_StackTraceDealloc(DN_Allocator allocator, DN_StackTrace *trace)
{
  switch (allocator.type) {
    case DN_AllocatorType_Nil:     break;
    case DN_AllocatorType_Arena:   break;
    case DN_AllocatorType_Pool:    break;
    case DN_AllocatorType_MemList: break;

    case DN_AllocatorType_MemAlloc: /*FALLTHRU*/
    case DN_AllocatorType_Heap: {
      if (trace->resolved) {
        for (DN_ForItSize(it, DN_StackTraceFrame, trace->frames, trace->count)) {
          DN_StackTraceFrame *frame = it.data;
          if (frame->function_name.count)
            DN_AllocatorDealloc(allocator, frame->function_name.data, frame->function_name.count + 1);
          if (frame->file_name.count)
            DN_AllocatorDealloc(allocator, frame->file_name.data, frame->file_name.count + 1);
        }
      }
      DN_AllocatorDealloc(allocator, trace->frames, trace->count * sizeof(trace->frames[0]));
      *trace = DN_Literal(DN_StackTrace)DN_ZeroInit;
    } break;
  }
}

DN_API void DN_StackTraceNowPrint(DN_U16 limit)
{
  DN_TcScratch  scratch = DN_TcScratchBeginArena(NULL, 0);
  DN_StackTrace trace   = DN_StackTraceNowArena(&scratch.arena, limit);
  DN_StackTraceSymboliseAllocator(DN_AllocatorFromArena(&scratch.arena), &trace);
  for (DN_ForItSize(it, DN_StackTraceFrame, trace.frames, trace.count)) {
    DN_StackTraceFrame frame = *it.data;
    DN_Os_PrintErrLnF("%.*s(%I64u): %.*s", DN_Str8PrintFmt(frame.file_name), frame.line_number, DN_Str8PrintFmt(frame.function_name));
  }
  DN_TcScratchEnd(&scratch);
}

DN_API void DN_StackTraceReloadSymbols()
{
#if defined(DN_OS_WIN32)
  HANDLE process = GetCurrentProcess();
  SymRefreshModuleList(process);
#endif
}
#endif // DN_WITH_OS (for DN_StackTrace which gets compiled out completely)

DN_API DN_F32 DN_F32Lerp(DN_F32 a, DN_F32 t, DN_F32 b)
{
  DN_F32 result = a + ((b - a) * t);
  return result;
}

DN_API DN_F32 DN_F32Floor(DN_F32 val)
{
  DN_I32 val_i32 = DN_Cast(DN_I32) val;
  if (val < 0 && val != DN_Cast(DN_F32) val_i32)
    val_i32 -= 1;
  DN_F32 result = DN_Cast(DN_F32)val_i32;
  return result;
}

DN_API DN_F32 DN_F32Ceil(DN_F32 val)
{
  DN_I32 val_i32 = DN_Cast(DN_I32)(val);
  if (val > 0 && val != DN_Cast(DN_F32) val_i32)
    val_i32 += 1;
  DN_F32 result = DN_Cast(DN_F32) val_i32;
  return result;
}

DN_API DN_F32 DN_F32RoundHalfUp(DN_F32 val)
{
  DN_F32 result = val >= 0 ? DN_F32Floor(val + 0.5f) : DN_F32Ceil(val - 0.5f);
  return result;
}

DN_API bool DN_V2I32Eq(DN_V2I32 lhs, DN_V2I32 rhs)
{
  bool result = (lhs.x == rhs.x) && (lhs.y == rhs.y);
  return result;
}

DN_API bool DN_V2I32Ne(DN_V2I32 lhs, DN_V2I32 rhs)
{
  bool result = !DN_V2I32Eq(lhs, rhs);
  return result;
}

DN_API bool DN_V2I32Ge(DN_V2I32 lhs, DN_V2I32 rhs)
{
  bool result = (lhs.x >= rhs.x) && (lhs.y >= rhs.y);
  return result;
}

DN_API bool DN_V2I32Le(DN_V2I32 lhs, DN_V2I32 rhs)
{
  bool result = (lhs.x <= rhs.x) && (lhs.y <= rhs.y);
  return result;
}

DN_API bool DN_V2I32Lt(DN_V2I32 lhs, DN_V2I32 rhs)
{
  bool result = (lhs.x < rhs.x) && (lhs.y < rhs.y);
  return result;
}

DN_API bool DN_V2I32Gt(DN_V2I32 lhs, DN_V2I32 rhs)
{
  bool result = (lhs.x > rhs.x) && (lhs.y > rhs.y);
  return result;
}

DN_API DN_V2I32 DN_V2I32Sub(DN_V2I32 lhs, DN_V2I32 rhs)
{
  DN_V2I32 result = DN_V2I32From2N(lhs.x - rhs.x, lhs.y - rhs.y);
  return result;
}

DN_API DN_V2I32 DN_V2I32Neg(DN_V2I32 lhs)
{
  DN_V2I32 result = DN_V2I32From2N(-lhs.x, -lhs.y);
  return result;
}

DN_API DN_V2I32 DN_V2I32Add(DN_V2I32 lhs, DN_V2I32 rhs)
{
  DN_V2I32 result = DN_V2I32From2N(lhs.x + rhs.x, lhs.y + rhs.y);
  return result;
}

DN_API DN_V2I32 DN_V2I32Mul(DN_V2I32 lhs, DN_V2I32 rhs)
{
  DN_V2I32 result = DN_V2I32From2N(lhs.x * rhs.x, lhs.y * rhs.y);
  return result;
}

DN_API DN_V2I32 DN_V2I32MulF32(DN_V2I32 lhs, DN_F32 rhs)
{
  DN_V2I32 result = DN_V2I32From2N(lhs.x * rhs, lhs.y * rhs);
  return result;
}

DN_API DN_V2I32 DN_V2I32MulI32(DN_V2I32 lhs, DN_I32 rhs)
{
  DN_V2I32 result = DN_V2I32From2N(lhs.x * rhs, lhs.y * rhs);
  return result;
}

DN_API DN_V2I32 DN_V2I32Div(DN_V2I32 lhs, DN_V2I32 rhs)
{
  DN_V2I32 result = DN_V2I32From2N(lhs.x / rhs.x, lhs.y / rhs.y);
  return result;
}

DN_API DN_V2I32 DN_V2I32DivF32(DN_V2I32 lhs, DN_F32 rhs)
{
  DN_V2I32 result = DN_V2I32From2N(lhs.x / rhs, lhs.y / rhs);
  return result;
}

DN_API DN_V2I32 DN_V2I32DivI32(DN_V2I32 lhs, DN_I32 rhs)
{
  DN_V2I32 result = DN_V2I32From2N(lhs.x / rhs, lhs.y / rhs);
  return result;
}

DN_API DN_V2I32 DN_V2I32Min(DN_V2I32 a, DN_V2I32 b)
{
  DN_V2I32 result = DN_V2I32From2N(DN_Min(a.x, b.x), DN_Min(a.y, b.y));
  return result;
}

DN_API DN_V2I32 DN_V2I32Max(DN_V2I32 a, DN_V2I32 b)
{
  DN_V2I32 result = DN_V2I32From2N(DN_Max(a.x, b.x), DN_Max(a.y, b.y));
  return result;
}

DN_API DN_V2I32 DN_V2I32Abs(DN_V2I32 a)
{
  DN_V2I32 result = DN_V2I32From2N(DN_Abs(a.x), DN_Abs(a.y));
  return result;
}

DN_API bool DN_V2U16Ne(DN_V2U16 lhs, DN_V2U16 rhs)
{
  bool result = !DN_V2U16Eq(lhs, rhs);
  return result;
}

DN_API bool DN_V2U16Eq(DN_V2U16 lhs, DN_V2U16 rhs)
{
  bool result = (lhs.x == rhs.x) && (lhs.y == rhs.y);
  return result;
}

DN_API bool DN_V2U16Ge(DN_V2U16 lhs, DN_V2U16 rhs)
{
  bool result = (lhs.x >= rhs.x) && (lhs.y >= rhs.y);
  return result;
}

DN_API bool DN_V2U16Le(DN_V2U16 lhs, DN_V2U16 rhs)
{
  bool result = (lhs.x <= rhs.x) && (lhs.y <= rhs.y);
  return result;
}

DN_API bool DN_V2U16Lt(DN_V2U16 lhs, DN_V2U16 rhs)
{
  bool result = (lhs.x < rhs.x) && (lhs.y < rhs.y);
  return result;
}

DN_API bool DN_V2U16Gt(DN_V2U16 lhs, DN_V2U16 rhs)
{
  bool result = (lhs.x > rhs.x) && (lhs.y > rhs.y);
  return result;
}

DN_API DN_V2U16 DN_V2U16Sub(DN_V2U16 lhs, DN_V2U16 rhs)
{
  DN_V2U16 result = DN_V2U16From2N(lhs.x - rhs.x, lhs.y - rhs.y);
  return result;
}

DN_API DN_V2U16 DN_V2U16Add(DN_V2U16 lhs, DN_V2U16 rhs)
{
  DN_V2U16 result = DN_V2U16From2N(lhs.x + rhs.x, lhs.y + rhs.y);
  return result;
}

DN_API DN_V2U16 DN_V2U16Mul(DN_V2U16 lhs, DN_V2U16 rhs)
{
  DN_V2U16 result = DN_V2U16From2N(lhs.x * rhs.x, lhs.y * rhs.y);
  return result;
}

DN_API DN_V2U16 DN_V2U16MulF32(DN_V2U16 lhs, DN_F32 rhs)
{
  DN_V2U16 result = DN_V2U16From2N(lhs.x * rhs, lhs.y * rhs);
  return result;
}

DN_API DN_V2U16 DN_V2U16MulI32(DN_V2U16 lhs, DN_I32 rhs)
{
  DN_V2U16 result = DN_V2U16From2N(lhs.x * rhs, lhs.y * rhs);
  return result;
}

DN_API DN_V2U16 DN_V2U16Div(DN_V2U16 lhs, DN_V2U16 rhs)
{
  DN_V2U16 result = DN_V2U16From2N(lhs.x / rhs.x, lhs.y / rhs.y);
  return result;
}

DN_API DN_V2U16 DN_V2U16DivF32(DN_V2U16 lhs, DN_F32 rhs)
{
  DN_V2U16 result = DN_V2U16From2N(lhs.x / rhs, lhs.y / rhs);
  return result;
}

DN_API DN_V2U16 DN_V2U16DivI32(DN_V2U16 lhs, DN_I32 rhs)
{
  DN_V2U16 result = DN_V2U16From2N(lhs.x / rhs, lhs.y / rhs);
  return result;
}

DN_API DN_V2F32 DN_V2F32Lerp(DN_V2F32 a, DN_F32 t, DN_V2F32 b)
{
  DN_V2F32 result = DN_ZeroInit;
  result.x        = a.x + ((b.x - a.x) * t);
  result.y        = a.y + ((b.y - a.y) * t);
  return result;
}

DN_API DN_V2F32 DN_V2F32Rotate(DN_V2F32 v, DN_F32 cos_a, DN_F32 sin_a)
{
  DN_V2F32 result = DN_V2F32From2N(v.x * cos_a - v.y * sin_a, v.x * sin_a + v.y * cos_a);
  return result;
}

DN_API bool DN_V2F32Ne(DN_V2F32 lhs, DN_V2F32 rhs)
{
  bool result = !DN_V2F32Eq(lhs, rhs);
  return result;
}

DN_API bool DN_V2F32Eq(DN_V2F32 lhs, DN_V2F32 rhs)
{
  bool result = (lhs.x == rhs.x) && (lhs.y == rhs.y);
  return result;
}

DN_API bool DN_V2F32Ge(DN_V2F32 lhs, DN_V2F32 rhs)
{
  bool result = (lhs.x >= rhs.x) && (lhs.y >= rhs.y);
  return result;
}

DN_API bool DN_V2F32Le(DN_V2F32 lhs, DN_V2F32 rhs)
{
  bool result = (lhs.x <= rhs.x) && (lhs.y <= rhs.y);
  return result;
}

DN_API bool DN_V2F32Lt(DN_V2F32 lhs, DN_V2F32 rhs)
{
  bool result = (lhs.x < rhs.x) && (lhs.y < rhs.y);
  return result;
}

DN_API bool DN_V2F32Gt(DN_V2F32 lhs, DN_V2F32 rhs)
{
  bool result = (lhs.x > rhs.x) && (lhs.y > rhs.y);
  return result;
}

DN_API DN_V2F32 DN_V2F32Neg(DN_V2F32 lhs)
{
  DN_V2F32 result = DN_V2F32From2N(-lhs.x, -lhs.y);
  return result;
}

DN_API DN_V2F32 DN_V2F32Sub(DN_V2F32 lhs, DN_V2F32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x - rhs.x, lhs.y - rhs.y);
  return result;
}

DN_API DN_V2F32 DN_V2F32SubV2I32(DN_V2F32 lhs, DN_V2I32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x - rhs.x, lhs.y - rhs.y);
  return result;
}

DN_API DN_V2F32 DN_V2F32SubF32(DN_V2F32 lhs, DN_F32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x - rhs, lhs.y - rhs);
  return result;
}

DN_API DN_V2F32 DN_V2F32SubI32(DN_V2F32 lhs, DN_I32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x - rhs, lhs.y - rhs);
  return result;
}

DN_API DN_V2F32 DN_V2F32Add(DN_V2F32 lhs, DN_V2F32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x + rhs.x, lhs.y + rhs.y);
  return result;
}

DN_API DN_V2F32 DN_V2F32AddV2I32(DN_V2F32 lhs, DN_V2I32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x + rhs.x, lhs.y + rhs.y);
  return result;
}

DN_API DN_V2F32 DN_V2F32AddF32(DN_V2F32 lhs, DN_F32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x + rhs, lhs.y + rhs);
  return result;
}

DN_API DN_V2F32 DN_V2F32AddI32(DN_V2F32 lhs, DN_I32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x + rhs, lhs.y + rhs);
  return result;
}

DN_API DN_V2F32 DN_V2F32Mul(DN_V2F32 lhs, DN_V2F32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x * rhs.x, lhs.y * rhs.y);
  return result;
}

DN_API DN_V2F32 DN_V2F32MulV2I32(DN_V2F32 lhs, DN_V2I32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x * rhs.x, lhs.y * rhs.y);
  return result;
}

DN_API DN_V2F32 DN_V2F32MulF32(DN_V2F32 lhs, DN_F32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x * rhs, lhs.y * rhs);
  return result;
}

DN_API DN_V2F32 DN_V2F32MulI32(DN_V2F32 lhs, DN_I32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x * rhs, lhs.y * rhs);
  return result;
}

DN_API DN_V2F32 DN_V2F32Div(DN_V2F32 lhs, DN_V2F32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x / rhs.x, lhs.y / rhs.y);
  return result;
}

DN_API DN_V2F32 DN_V2F32DivV2I32(DN_V2F32 lhs, DN_V2I32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x / rhs.x, lhs.y / rhs.y);
  return result;
}

DN_API DN_V2F32 DN_V2F32DivF32(DN_V2F32 lhs, DN_F32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x / rhs, lhs.y / rhs);
  return result;
}

DN_API DN_V2F32 DN_V2F32DivI32(DN_V2F32 lhs, DN_I32 rhs)
{
  DN_V2F32 result = DN_V2F32From2N(lhs.x / rhs, lhs.y / rhs);
  return result;
}

DN_API DN_V2F32 DN_V2F32Min(DN_V2F32 a, DN_V2F32 b)
{
  DN_V2F32 result = DN_V2F32From2N(DN_Min(a.x, b.x), DN_Min(a.y, b.y));
  return result;
}

DN_API DN_V2F32 DN_V2F32Max(DN_V2F32 a, DN_V2F32 b)
{
  DN_V2F32 result = DN_V2F32From2N(DN_Max(a.x, b.x), DN_Max(a.y, b.y));
  return result;
}

DN_API DN_V2F32 DN_V2F32Abs(DN_V2F32 a)
{
  DN_V2F32 result = DN_V2F32From2N(DN_Abs(a.x), DN_Abs(a.y));
  return result;
}

DN_API DN_F32 DN_V2F32Dot(DN_V2F32 a, DN_V2F32 b)
{
  // NOTE: Scalar projection of B onto A /////////////////////////////////////////////////////////
  //
  // Scalar projection calculates the signed distance between `b` and `a`
  // where `a` is a unit vector then, the dot product calculates the projection
  // of `b` onto the infinite line that the direction of `a` represents. This
  // calculation is the signed distance.
  //
  // signed_distance = dot_product(a, b) = (a.x * b.x) + (a.y * b.y)
  //
  // Y
  // ^      b
  // |     /|
  // |    / |
  // |   /  |
  // |  /   | Projection
  // | /    |
  // |/     V
  // +--->--------> X
  // .   a  .
  // .      .
  // |------| <- Calculated signed distance
  //
  // The signed-ness of the result indicates the relationship:
  //
  // Distance <0  means `b` is behind           `a`
  // Distance >0  means `b` is in-front of      `a`
  // Distance ==0 means `b` is perpendicular to `a`
  //
  // If `a` is not normalized then the signed-ness of the result still holds
  // however result no longer represents the actual distance between the
  // 2 objects. One of the vectors must be normalised (e.g. turned into a unit
  // vector).
  //
  // NOTE: DN_V projection /////////////////////////////////////////////////////////////////////
  //
  // DN_V projection calculates the exact X,Y coordinates of where `b` meets
  // `a` when it was projected. This is calculated by multipying the
  // 'scalar projection' result by the unit vector of `a`
  //
  // vector_projection = a * signed_distance = a * dot_product(a, b)

  DN_F32 result = (a.x * b.x) + (a.y * b.y);
  return result;
}

DN_API DN_F32 DN_V2F32LengthSq2V2(DN_V2F32 lhs, DN_V2F32 rhs)
{
  // NOTE: Pythagoras's theorem (a^2 + b^2 = c^2) without the square root
  DN_F32 a         = rhs.x - lhs.x;
  DN_F32 b         = rhs.y - lhs.y;
  DN_F32 c_squared = DN_Squared(a) + DN_Squared(b);
  DN_F32 result    = c_squared;
  return result;
}

DN_API bool DN_V2F32LengthSqIsWithin2V2(DN_V2F32 lhs, DN_V2F32 rhs, DN_F32 within_amount_sq)
{
  DN_F32 dist   = DN_V2F32LengthSq2V2(lhs, rhs);
  bool   result = dist <= within_amount_sq;
  return result;
}

DN_API DN_F32 DN_V2F32Length2V2(DN_V2F32 lhs, DN_V2F32 rhs)
{
  DN_F32 result_squared = DN_V2F32LengthSq2V2(lhs, rhs);
  DN_F32 result         = DN_SqrtF32(result_squared);
  return result;
}

DN_API DN_F32 DN_V2F32LengthSq(DN_V2F32 lhs)
{
  // NOTE: Pythagoras's theorem without the square root
  DN_F32 c_squared = DN_Squared(lhs.x) + DN_Squared(lhs.y);
  DN_F32 result    = c_squared;
  return result;
}

DN_API DN_F32 DN_V2F32Length(DN_V2F32 lhs)
{
  DN_F32 c_squared = DN_V2F32LengthSq(lhs);
  DN_F32 result    = DN_SqrtF32(c_squared);
  return result;
}

DN_API DN_V2F32 DN_V2F32Normalise(DN_V2F32 a)
{
  DN_F32   length = DN_V2F32Length(a);
  DN_V2F32 result = DN_V2F32DivF32(a, length);
  return result;
}

DN_API DN_V2F32 DN_V2F32Perpendicular(DN_V2F32 a)
{
  // NOTE: Matrix form of a 2D vector can be defined as
  //
  // x' = x cos(t) - y sin(t)
  // y' = x sin(t) + y cos(t)
  //
  // Calculate a line perpendicular to a vector means rotating the vector by
  // 90 degrees
  //
  // x' = x cos(90) - y sin(90)
  // y' = x sin(90) + y cos(90)
  //
  // Where `cos(90) = 0` and `sin(90) = 1` then,
  //
  // x' = -y
  // y' = +x

  DN_V2F32 result = DN_V2F32From2N(-a.y, a.x);
  return result;
}

DN_API DN_V2F32 DN_V2F32Reflect(DN_V2F32 in, DN_V2F32 surface)
{
  DN_V2F32 normal      = DN_V2F32Perpendicular(surface);
  DN_V2F32 normal_norm = DN_V2F32Normalise(normal);
  DN_F32   signed_dist = DN_V2F32Dot(in, normal_norm);
  DN_V2F32 result      = DN_V2F32From2N(in.x, in.y + (-signed_dist * 2.f));
  return result;
}

DN_API DN_F32 DN_V2F32Area(DN_V2F32 a)
{
  DN_F32 result = a.w * a.h;
  return result;
}

DN_API bool DN_V3F32Ne(DN_V3F32 lhs, DN_V3F32 rhs)
{
  bool result = !DN_V3F32Eq(lhs, rhs);
  return result;
}

DN_API bool DN_V3F32Eq(DN_V3F32 lhs, DN_V3F32 rhs)
{
  bool result = (lhs.x == rhs.x) && (lhs.y == rhs.y) && (lhs.z == rhs.z);
  return result;
}

DN_API bool DN_V3F32Ge(DN_V3F32 lhs, DN_V3F32 rhs)
{
  bool result = (lhs.x >= rhs.x) && (lhs.y >= rhs.y) && (lhs.z >= rhs.z);
  return result;
}

DN_API bool DN_V3F32Le(DN_V3F32 lhs, DN_V3F32 rhs)
{
  bool result = (lhs.x <= rhs.x) && (lhs.y <= rhs.y) && (lhs.z <= rhs.z);
  return result;
}

DN_API bool DN_V3F32Lt(DN_V3F32 lhs, DN_V3F32 rhs)
{
  bool result = (lhs.x < rhs.x) && (lhs.y < rhs.y) && (lhs.z < rhs.z);
  return result;
}

DN_API bool DN_V3F32Gt(DN_V3F32 lhs, DN_V3F32 rhs)
{
  bool result = (lhs.x > rhs.x) && (lhs.y > rhs.y) && (lhs.z > rhs.z);
  return result;
}

DN_API DN_V3F32 DN_V3F32Sub(DN_V3F32 lhs, DN_V3F32 rhs)
{
  DN_V3F32 result = DN_V3F32From3N(lhs.x - rhs.x, lhs.y - rhs.y, lhs.z - rhs.z);
  return result;
}

DN_API DN_V3F32 DN_V3F32Neg(DN_V3F32 lhs)
{
  DN_V3F32 result = DN_V3F32From3N(-lhs.x, -lhs.y, -lhs.z);
  return result;
}

DN_API DN_V3F32 DN_V3F32Add(DN_V3F32 lhs, DN_V3F32 rhs)
{
  DN_V3F32 result = DN_V3F32From3N(lhs.x + rhs.x, lhs.y + rhs.y, lhs.z + rhs.z);
  return result;
}

DN_API DN_V3F32 DN_V3F32Mul(DN_V3F32 lhs, DN_V3F32 rhs)
{
  DN_V3F32 result = DN_V3F32From3N(lhs.x * rhs.x, lhs.y * rhs.y, lhs.z * rhs.z);
  return result;
}

DN_API DN_V3F32 DN_V3F32MulF32(DN_V3F32 lhs, DN_F32 rhs)
{
  DN_V3F32 result = DN_V3F32From3N(lhs.x * rhs, lhs.y * rhs, lhs.z * rhs);
  return result;
}

DN_API DN_V3F32 DN_V3F32MulI32(DN_V3F32 lhs, DN_I32 rhs)
{
  DN_V3F32 result = DN_V3F32From3N(lhs.x * rhs, lhs.y * rhs, lhs.z * rhs);
  return result;
}

DN_API DN_V3F32 DN_V3F32Div(DN_V3F32 lhs, DN_V3F32 rhs)
{
  DN_V3F32 result = DN_V3F32From3N(lhs.x / rhs.x, lhs.y / rhs.y, lhs.z / rhs.z);
  return result;
}

DN_API DN_V3F32 DN_V3F32DivF32(DN_V3F32 lhs, DN_F32 rhs)
{
  DN_V3F32 result = DN_V3F32From3N(lhs.x / rhs, lhs.y / rhs, lhs.z / rhs);
  return result;
}

DN_API DN_V3F32 DN_V3F32DivI32(DN_V3F32 lhs, DN_I32 rhs)
{
  DN_V3F32 result = DN_V3F32From3N(lhs.x / rhs, lhs.y / rhs, lhs.z / rhs);
  return result;
}

DN_API DN_V3F32 DN_V3F32Lerp(DN_V3F32 lhs, DN_F32 t01, DN_V3F32 rhs)
{
  DN_V3F32 result = DN_ZeroInit;
  result.x        = lhs.x + ((rhs.x - lhs.x) * t01);
  result.y        = lhs.y + ((rhs.y - lhs.y) * t01);
  result.z        = lhs.z + ((rhs.z - lhs.z) * t01);
  return result;
}

DN_API DN_F32 DN_V3_LengthSq(DN_V3F32 a)
{
  DN_F32 result = DN_Squared(a.x) + DN_Squared(a.y) + DN_Squared(a.z);
  return result;
}

DN_API DN_F32 DN_V3_Length(DN_V3F32 a)
{
  DN_F32 length_sq = DN_Squared(a.x) + DN_Squared(a.y) + DN_Squared(a.z);
  DN_F32 result    = DN_SqrtF32(length_sq);
  return result;
}

DN_API DN_V3F32 DN_V3_Normalise(DN_V3F32 a)
{
  DN_F32   length = DN_V3_Length(a);
  DN_V3F32 result = DN_V3F32DivF32(a, length);
  return result;
}

DN_API DN_V4F32 DN_V4F32Lerp(DN_V4F32 lhs, DN_F32 t01, DN_V4F32 rhs)
{
  DN_V4F32 result = DN_ZeroInit;
  result.x        = lhs.x + (rhs.x - lhs.x) * t01;
  result.y        = lhs.y + (rhs.y - lhs.y) * t01;
  result.z        = lhs.z + (rhs.z - lhs.z) * t01;
  result.w        = lhs.w + (rhs.w - lhs.w) * t01;
  return result;
}

DN_API bool DN_V4F32Rgba01IsValid(DN_V4F32 rgba01)
{
  bool result = rgba01.r >= 0 && rgba01.r <= 1.f &&
                rgba01.g >= 0 && rgba01.g <= 1.f &&
                rgba01.b >= 0 && rgba01.b <= 1.f &&
                rgba01.a >= 0 && rgba01.a <= 1.f;
  return result;
}

DN_API DN_V4F32 DN_V4F32FromRgbU32ToRgba01(DN_U32 rgb)
{
  DN_U8    r      = (DN_U8)((rgb & 0x00FF0000) >> 16);
  DN_U8    g      = (DN_U8)((rgb & 0x0000FF00) >> 8);
  DN_U8    b      = (DN_U8)((rgb & 0x000000FF) >> 0);
  DN_V4F32 result = DN_V4F32FromRgb255ToRgba01(r, g, b);
  return result;
}

DN_API DN_V4F32 DN_V4F32FromRgbaU32ToRgba01(DN_U32 u32)
{
  DN_U8    r      = (DN_U8)((u32 & 0xFF000000) >> 24);
  DN_U8    g      = (DN_U8)((u32 & 0x00FF0000) >> 16);
  DN_U8    b      = (DN_U8)((u32 & 0x0000FF00) >> 8);
  DN_U8    a      = (DN_U8)((u32 & 0x000000FF) >> 0);
  DN_V4F32 result = DN_V4F32FromRgba255ToRgba01(r, g, b, a);
  return result;
}

#define DN_SRGB01_TO_LINEAR01_COEFFICIENT_F32 2.2f
DN_API DN_V4F32 DN_V4F32FromSrgb01ToLinear01(DN_V4F32 srgb01)
{
  DN_Assert(srgb01.x >= 0.f && srgb01.x <= 1.f);
  DN_Assert(srgb01.y >= 0.f && srgb01.y <= 1.f);
  DN_Assert(srgb01.z >= 0.f && srgb01.z <= 1.f);
  DN_Assert(srgb01.a >= 0.f && srgb01.a <= 1.f);
  DN_V4F32 result = DN_ZeroInit;
  result.r        = DN_PowF32(srgb01.r, DN_SRGB01_TO_LINEAR01_COEFFICIENT_F32);
  result.g        = DN_PowF32(srgb01.g, DN_SRGB01_TO_LINEAR01_COEFFICIENT_F32);
  result.b        = DN_PowF32(srgb01.b, DN_SRGB01_TO_LINEAR01_COEFFICIENT_F32);
  result.a        = srgb01.a;
  return result;
}

DN_API DN_V4F32 DN_V4F32FromLinear01ToSrgb01(DN_V4F32 linear01)
{
  DN_Assert(linear01.x >= 0.f && linear01.x <= 1.f);
  DN_Assert(linear01.y >= 0.f && linear01.y <= 1.f);
  DN_Assert(linear01.z >= 0.f && linear01.z <= 1.f);
  DN_Assert(linear01.a >= 0.f && linear01.a <= 1.f);
  DN_V4F32 result = DN_ZeroInit;
  result.r        = DN_PowF32(linear01.r, 1.f / DN_SRGB01_TO_LINEAR01_COEFFICIENT_F32);
  result.g        = DN_PowF32(linear01.g, 1.f / DN_SRGB01_TO_LINEAR01_COEFFICIENT_F32);
  result.b        = DN_PowF32(linear01.b, 1.f / DN_SRGB01_TO_LINEAR01_COEFFICIENT_F32);
  result.a        = linear01.a;
  return result;
}

DN_API DN_API DN_V4F32 DN_V4F32Linear01Desaturate(DN_V4F32 linear01, DN_F32 t01)
{
  DN_F32   luminance = (linear01.r * DN_V3F32_RGB_LUMINANCE.r) + (linear01.g * DN_V3F32_RGB_LUMINANCE.g) + (linear01.b * DN_V3F32_RGB_LUMINANCE.b);
  DN_V4F32 result    = linear01;
  result.rgb         = DN_V3F32Lerp(result.rgb, t01, DN_V3F32From1N(luminance));
  return result;
}

DN_API DN_V4F32 DN_V4F32Rgba01Modulate(DN_V4F32 src, DN_F32 amount)
{
  DN_V4F32 result = src;
  result.r        = DN_Clamp(result.r * amount, 0.f, 1.f);
  result.g        = DN_Clamp(result.g * amount, 0.f, 1.f);
  result.b        = DN_Clamp(result.b * amount, 0.f, 1.f);
  return result;
}

DN_API DN_V4F32 DN_V4F32Rgba01LightenBy(DN_V4F32 src, DN_F32 amount)
{
  DN_V4F32 result = src;
  result.r        = DN_Clamp(result.r + amount, 0, 1.f);
  result.g        = DN_Clamp(result.g + amount, 0, 1.f);
  result.b        = DN_Clamp(result.b + amount, 0, 1.f);
  return result;
}

DN_API DN_V4F32 DN_V4F32Rgba01Lighten(DN_V4F32 src)
{
  DN_V4F32 result = DN_V4F32Rgba01LightenBy(src, 0.01f);
  return result;
}

DN_API DN_V4F32 DN_V4F32Rgba01Darken(DN_V4F32 src)
{
  DN_V4F32 result = DN_V4F32Rgba01Modulate(src, 2 / 3.f);
  return result;
}


DN_API bool DN_V4F32Eq(DN_V4F32 lhs, DN_V4F32 rhs)
{
  bool result = (lhs.x == rhs.x) && (lhs.y == rhs.y) && (lhs.z == rhs.z) && (lhs.w == rhs.w);
  return result;
}

DN_API bool DN_V4F32Ne(DN_V4F32 lhs, DN_V4F32 rhs)
{
  bool result = !DN_V4F32Eq(lhs, rhs);
  return result;
}

DN_API bool DN_V4F32Ge(DN_V4F32 lhs, DN_V4F32 rhs)
{
  bool result = (lhs.x >= rhs.x) && (lhs.y >= rhs.y) && (lhs.z >= rhs.z) && (lhs.w >= rhs.w);
  return result;
}

DN_API bool DN_V4F32Le(DN_V4F32 lhs, DN_V4F32 rhs)
{
  bool result = (lhs.x <= rhs.x) && (lhs.y <= rhs.y) && (lhs.z <= rhs.z) && (lhs.w <= rhs.w);
  return result;
}

DN_API bool DN_V4F32Lt(DN_V4F32 lhs, DN_V4F32 rhs)
{
  bool result = (lhs.x < rhs.x) && (lhs.y < rhs.y) && (lhs.z < rhs.z) && (lhs.w < rhs.w);
  return result;
}

DN_API bool DN_V4F32Gt(DN_V4F32 lhs, DN_V4F32 rhs)
{
  bool result = (lhs.x > rhs.x) && (lhs.y > rhs.y) && (lhs.z > rhs.z) && (lhs.w > rhs.w);
  return result;
}

DN_API DN_V4F32 DN_V4F32Sub(DN_V4F32 lhs, DN_V4F32 rhs)
{
  DN_V4F32 result = DN_V4F32From4N(lhs.x - rhs.x, lhs.y - rhs.y, lhs.z - rhs.z, lhs.w - rhs.w);
  return result;
}

DN_API DN_V4F32 DN_V4F32Neg(DN_V4F32 lhs)
{
  DN_V4F32 result = DN_V4F32From4N(-lhs.x, -lhs.y, -lhs.z, -lhs.w);
  return result;
}

DN_API DN_V4F32 DN_V4F32Add(DN_V4F32 lhs, DN_V4F32 rhs)
{
  DN_V4F32 result = DN_V4F32From4N(lhs.x + rhs.x, lhs.y + rhs.y, lhs.z + rhs.z, lhs.w + rhs.w);
  return result;
}

DN_API DN_V4F32 DN_V4F32Mul(DN_V4F32 lhs, DN_V4F32 rhs)
{
  DN_V4F32 result = DN_V4F32From4N(lhs.x * rhs.x, lhs.y * rhs.y, lhs.z * rhs.z, lhs.w * rhs.w);
  return result;
}

DN_API DN_V4F32 DN_V4F32MulF32(DN_V4F32 lhs, DN_F32 rhs)
{
  DN_V4F32 result = DN_V4F32From4N(lhs.x * rhs, lhs.y * rhs, lhs.z * rhs, lhs.w * rhs);
  return result;
}

DN_API DN_V4F32 DN_V4F32MulI32(DN_V4F32 lhs, DN_I32 rhs)
{
  DN_V4F32 result = DN_V4F32From4N(lhs.x * rhs, lhs.y * rhs, lhs.z * rhs, lhs.w * rhs);
  return result;
}

DN_API DN_V4F32 DN_V4F32DivF32(DN_V4F32 lhs, DN_F32 rhs)
{
  DN_V4F32 result = DN_V4F32From4N(lhs.x / rhs, lhs.y / rhs, lhs.z / rhs, lhs.w / rhs);
  return result;
}

DN_API DN_F32 DN_V4F32Dot(DN_V4F32 a, DN_V4F32 b)
{
  DN_F32 result = (a.x * b.x) + (a.y * b.y) + (a.z * b.z) + (a.w * b.w);
  return result;
}

DN_API DN_M4 DN_M4Identity()
{
  DN_M4 result =
      {
          {
           {1, 0, 0, 0},
           {0, 1, 0, 0},
           {0, 0, 1, 0},
           {0, 0, 0, 1},
           }
  };

  return result;
}

DN_API DN_M4 DN_M4ScaleF(DN_F32 x, DN_F32 y, DN_F32 z)
{
  DN_M4 result =
      {
          {
           {x, 0, 0, 0},
           {0, y, 0, 0},
           {0, 0, z, 0},
           {0, 0, 0, 1},
           }
  };

  return result;
}

DN_API DN_M4 DN_M4Scale(DN_V3F32 xyz)
{
  DN_M4 result =
      {
          {
           {xyz.x, 0, 0, 0},
           {0, xyz.y, 0, 0},
           {0, 0, xyz.z, 0},
           {0, 0, 0, 1},
           }
  };

  return result;
}

DN_API DN_M4 DN_M4TranslateF(DN_F32 x, DN_F32 y, DN_F32 z)
{
  DN_M4 result =
      {
          {
           {1, 0, 0, 0},
           {0, 1, 0, 0},
           {0, 0, 1, 0},
           {x, y, z, 1},
           }
  };

  return result;
}

DN_API DN_M4 DN_M4Translate(DN_V3F32 xyz)
{
  DN_M4 result =
      {
          {
           {1, 0, 0, 0},
           {0, 1, 0, 0},
           {0, 0, 1, 0},
           {xyz.x, xyz.y, xyz.z, 1},
           }
  };

  return result;
}

DN_API DN_M4 DN_M4Transpose(DN_M4 mat)
{
  DN_M4 result = DN_ZeroInit;
  for (int col = 0; col < 4; col++)
    for (int row = 0; row < 4; row++)
      result.columns[col][row] = mat.columns[row][col];
  return result;
}

DN_API DN_M4 DN_M4Rotate(DN_V3F32 axis01, DN_F32 radians)
{
  DN_AssertF(DN_Abs(DN_V3_Length(axis01) - 1.f) <= 0.01f,
             "Rotation axis must be normalised, length = %f",
             DN_V3_Length(axis01));

  DN_F32 sin           = DN_SinF32(radians);
  DN_F32 cos           = DN_CosF32(radians);
  DN_F32 one_minus_cos = 1.f - cos;

  DN_F32 x  = axis01.x;
  DN_F32 y  = axis01.y;
  DN_F32 z  = axis01.z;
  DN_F32 x2 = DN_Squared(x);
  DN_F32 y2 = DN_Squared(y);
  DN_F32 z2 = DN_Squared(z);

  DN_M4 result =
      {
          {
           {cos + x2 * one_minus_cos, y * x * one_minus_cos + z * sin, z * x * one_minus_cos - y * sin, 0}, // Col 1
              {x * y * one_minus_cos - z * sin, cos + y2 * one_minus_cos, z * y * one_minus_cos + x * sin, 0}, // Col 2
              {x * z * one_minus_cos + y * sin, y * z * one_minus_cos - x * sin, cos + z2 * one_minus_cos, 0}, // Col 3
              {0, 0, 0, 1},                                                                                    // Col 4
          }
  };

  return result;
}

DN_API DN_M4 DN_M4Orthographic(DN_F32 left, DN_F32 right, DN_F32 bottom, DN_F32 top, DN_F32 z_near, DN_F32 z_far)
{
  // NOTE: Here is the matrix in column major for readability. Below it's
  // transposed due to how you have to declare column major matrices in C/C++.
  //
  // m = [2/r-l, 0,      0,     -1*(r+l)/(r-l)]
  //     [0,     2/t-b,  0,      1*(t+b)/(t-b)]
  //     [0,     0,     -2/f-n, -1*(f+n)/(f-n)]
  //     [0,     0,      0,      1            ]

  DN_M4 result =
      {
          {
           {2.f / (right - left), 0.f, 0.f, 0.f},
           {0.f, 2.f / (top - bottom), 0.f, 0.f},
           {0.f, 0.f, -2.f / (z_far - z_near), 0.f},
           {(-1.f * (right + left)) / (right - left), (-1.f * (top + bottom)) / (top - bottom), (-1.f * (z_far + z_near)) / (z_far - z_near), 1.f},
           }
  };

  return result;
}

DN_API DN_M4 DN_M4Perspective(DN_F32 fov /*radians*/, DN_F32 aspect, DN_F32 z_near, DN_F32 z_far)
{
  DN_F32 tan_fov = DN_TanF32(fov / 2.f);
  DN_M4  result =
      {
          {
           {1.f / (aspect * tan_fov), 0.f, 0.f, 0.f},
           {0, 1.f / tan_fov, 0.f, 0.f},
           {0.f, 0.f, (z_near + z_far) / (z_near - z_far), -1.f},
           {0.f, 0.f, (2.f * z_near * z_far) / (z_near - z_far), 0.f},
           }
  };

  return result;
}

DN_API DN_M4 DN_M4Add(DN_M4 lhs, DN_M4 rhs)
{
  DN_M4 result;
  for (int col = 0; col < 4; col++)
    for (int it = 0; it < 4; it++)
      result.columns[col][it] = lhs.columns[col][it] + rhs.columns[col][it];
  return result;
}

DN_API DN_M4 DN_M4Sub(DN_M4 lhs, DN_M4 rhs)
{
  DN_M4 result;
  for (int col = 0; col < 4; col++)
    for (int it = 0; it < 4; it++)
      result.columns[col][it] = lhs.columns[col][it] - rhs.columns[col][it];
  return result;
}

DN_API DN_M4 DN_M4Mul(DN_M4 lhs, DN_M4 rhs)
{
  DN_M4 result;
  for (int col = 0; col < 4; col++) {
    for (int row = 0; row < 4; row++) {
      DN_F32 sum = 0;
      for (int f32_it = 0; f32_it < 4; f32_it++)
        sum += lhs.columns[f32_it][row] * rhs.columns[col][f32_it];

      result.columns[col][row] = sum;
    }
  }
  return result;
}

DN_API DN_M4 DN_M4Div(DN_M4 lhs, DN_M4 rhs)
{
  DN_M4 result;
  for (int col = 0; col < 4; col++)
    for (int it = 0; it < 4; it++)
      result.columns[col][it] = lhs.columns[col][it] / rhs.columns[col][it];
  return result;
}

DN_API DN_M4 DN_M4AddF(DN_M4 lhs, DN_F32 rhs)
{
  DN_M4 result;
  for (int col = 0; col < 4; col++)
    for (int it = 0; it < 4; it++)
      result.columns[col][it] = lhs.columns[col][it] + rhs;
  return result;
}

DN_API DN_M4 DN_M4SubF(DN_M4 lhs, DN_F32 rhs)
{
  DN_M4 result;
  for (int col = 0; col < 4; col++)
    for (int it = 0; it < 4; it++)
      result.columns[col][it] = lhs.columns[col][it] - rhs;
  return result;
}

DN_API DN_M4 DN_M4MulF(DN_M4 lhs, DN_F32 rhs)
{
  DN_M4 result;
  for (int col = 0; col < 4; col++)
    for (int it = 0; it < 4; it++)
      result.columns[col][it] = lhs.columns[col][it] * rhs;
  return result;
}

DN_API DN_M4 DN_M4DivF(DN_M4 lhs, DN_F32 rhs)
{
  DN_M4 result;
  for (int col = 0; col < 4; col++)
    for (int it = 0; it < 4; it++)
      result.columns[col][it] = lhs.columns[col][it] / rhs;
  return result;
}

DN_API DN_Str8x256 DN_M4ColumnMajorString(DN_M4 mat)
{
  DN_Str8x256 result = DN_ZeroInit;
  for (int row = 0; row < 4; row++) {
    for (int it = 0; it < 4; it++) {
      if (it == 0)
        DN_FmtAppend(result.data, &result.count, sizeof(result.data), "|");
      DN_FmtAppend(result.data, &result.count, sizeof(result.data), "%.5f", mat.columns[it][row]);
      if (it != 3)
        DN_FmtAppend(result.data, &result.count, sizeof(result.data), ", ");
      else
        DN_FmtAppend(result.data, &result.count, sizeof(result.data), "|\n");
    }
  }
  return result;
}

DN_API bool DN_M2x3Eq(DN_M2x3 const *lhs, DN_M2x3 const *rhs)
{
  bool result = DN_Memcmp(lhs->e, rhs->e, sizeof(lhs->e[0]) * DN_ArrayCountU(lhs->e)) == 0;
  return result;
}

DN_API bool DN_M2x3NotEq(DN_M2x3 const *lhs, DN_M2x3 const *rhs)
{
  bool result = !DN_M2x3Eq(lhs, rhs);
  return result;
}

DN_API DN_M2x3 DN_M2x3Identity()
{
  DN_M2x3 result = {
      {
       1,
       0,
       0,
       0,
       1,
       0,
       }
  };
  return result;
}

DN_API bool DN_M2x3IsIdentity(DN_M2x3 m2x3)
{
  DN_M2x3 identity = DN_M2x3Identity();
  bool result      = DN_M2x3Eq(&m2x3, &identity);
  return result;
}

DN_API DN_M2x3 DN_M2x3Translate(DN_V2F32 offset)
{
  DN_M2x3 result = {
      {
       1,
       0,
       offset.x,
       0,
       1,
       offset.y,
       }
  };
  return result;
}

DN_API DN_V2F32 DN_M2x3ScaleGet(DN_M2x3 m2x3)
{
  DN_V2F32 result = DN_V2F32From2N(m2x3.row[0][0], m2x3.row[1][1]);
  return result;
}

DN_API DN_M2x3 DN_M2x3Scale(DN_V2F32 scale)
{
  DN_M2x3 result = {{
    scale.x, 0,       0,
    0,       scale.y, 0,
  }};
  return result;
}

DN_API DN_M2x3 DN_M2x3Rotate(DN_F32 radians)
{
  DN_M2x3 result = {{
     DN_CosF32(radians), DN_SinF32(radians), 0,
    -DN_SinF32(radians), DN_CosF32(radians), 0,
  }};
  return result;
}

DN_API DN_M2x3 DN_M2x3ProjFromV2F32(DN_V2F32 size, DN_M2x3ProjOrigin origin)
{
  DN_M2x3 result = DN_ZeroInit;

  // NOTE: Maps coordinates within a rectangle of `size` into NDC where (-1, +1) is top left, (+1, -1) is bot right
  if (origin == DN_M2x3ProjOrigin_TopLeft) {
    result = DN_Literal(DN_M2x3){{
       2.f/size.w, 0,           -1.f,
       0,          -2.f/size.h, +1.f,
    }};
  } else {
    DN_Assert(origin == DN_M2x3ProjOrigin_Center);
    result = DN_Literal(DN_M2x3){{
       2.f/size.w, 0,           0.f,
       0,          -2.f/size.h, 0.f,
    }};
  }
  return result;
}

DN_API DN_M2x3XForm DN_M2x3XFormFromM2x3(DN_M2x3 forward, DN_M2x3 inverse)
{
  DN_M2x3XForm result = DN_ZeroInit;
  result.forward      = forward;
  result.inverse      = inverse;
  return result;
}

DN_API DN_M2x3XForm DN_M2x3XFormFromTRS(DN_V2F32 pos, DN_V2F32 scale, DN_F32 rotate_rads, DN_V2F32 pivot_pos)
{
  DN_M2x3XForm result = DN_ZeroInit;
  result.forward      = DN_M2x3Identity();
  result.inverse      = DN_M2x3Identity();

  if (scale.x == 0)
    scale.x = 1;
  if (scale.y == 0)
    scale.y = 1;

  result.forward      = DN_M2x3Mul(result.forward, DN_M2x3Translate(pivot_pos));
  result.forward      = DN_M2x3Mul(result.forward, DN_M2x3Rotate(rotate_rads));
  result.forward      = DN_M2x3Mul(result.forward, DN_M2x3Scale(scale));
  result.forward      = DN_M2x3Mul(result.forward, DN_M2x3Translate(DN_V2F32Neg(pivot_pos)));
  result.forward      = DN_M2x3Mul(result.forward, DN_M2x3Translate(pos));

  DN_V2F32 inverse_scale = DN_V2F32Div(DN_V2F32From1N(1), scale);
  result.inverse      = DN_M2x3Mul(result.inverse, DN_M2x3Translate(DN_V2F32Neg(pos)));
  result.inverse      = DN_M2x3Mul(result.inverse, DN_M2x3Translate(pivot_pos));
  result.inverse      = DN_M2x3Mul(result.inverse, DN_M2x3Scale(inverse_scale));
  result.inverse      = DN_M2x3Mul(result.inverse, DN_M2x3Rotate(-rotate_rads));
  result.inverse      = DN_M2x3Mul(result.inverse, DN_M2x3Translate(DN_V2F32Neg(pivot_pos)));
  return result;
}

DN_API DN_M2x3XForm DN_M2x3XFormIdentity()
{
  DN_M2x3XForm result = DN_ZeroInit;
  result.forward      = DN_M2x3Identity();
  result.inverse      = DN_M2x3Identity();
  return result;
}

DN_API DN_M2x3XForm DN_M2x3XFormMul(DN_M2x3XForm m1, DN_M2x3XForm m2)
{
  DN_M2x3XForm result = DN_ZeroInit;
  result.forward = DN_M2x3Mul(m1.forward, m2.forward);
  result.inverse = DN_M2x3Mul(m2.inverse, m1.inverse);
  return result;
}

DN_API DN_M2x3 DN_M2x3Mul(DN_M2x3 m1, DN_M2x3 m2)
{
  // NOTE: Ordinarily you can't multiply M2x3 with M2x3 because column count
  // (3) != row count (2). We pretend we have two 3x3 matrices with the last
  // row set to [0 0 1] and perform a 3x3 matrix multiply.
  //
  // | (0)a (1)b (2)c |   | (0)g (1)h (2)i |
  // | (3)d (4)e (5)f | x | (3)j (4)k (5)l |
  // | (6)0 (7)0 (8)1 |   | (6)0 (7)0 (8)1 |

  DN_M2x3 result = {
      {
          m1.e[0] * m2.e[0] + m1.e[1] * m2.e[3],           // a*g + b*j + c*0[omitted],
          m1.e[0] * m2.e[1] + m1.e[1] * m2.e[4],           // a*h + b*k + c*0[omitted],
          m1.e[0] * m2.e[2] + m1.e[1] * m2.e[5] + m1.e[2], // a*i + b*l + c*1,

          m1.e[3] * m2.e[0] + m1.e[4] * m2.e[3],           // d*g + e*j + f*0[omitted],
          m1.e[3] * m2.e[1] + m1.e[4] * m2.e[4],           // d*h + e*k + f*0[omitted],
          m1.e[3] * m2.e[2] + m1.e[4] * m2.e[5] + m1.e[5], // d*i + e*l + f*1,
      }
  };

  return result;
}

DN_API DN_V2F32 DN_M2x3Mul2F32(DN_M2x3 m1, DN_F32 x, DN_F32 y)
{
  // NOTE: Ordinarily you can't multiply M2x3 with V2 because column count (3)
  // != row count (2). We pretend we have a V3 with `z` set to `1`.
  //
  // | (0)a (1)b (2)c |   | x |
  // | (3)d (4)e (5)f | x | y |
  //                      | 1 |

  DN_V2F32 result = {
      {
       m1.e[0] * x + m1.e[1] * y + m1.e[2], // a*x + b*y + c*1
          m1.e[3] * x + m1.e[4] * y + m1.e[5], // d*x + e*y + f*1
      }
  };
  return result;
}

DN_API DN_V2F32 DN_M2x3MulV2F32(DN_M2x3 m1, DN_V2F32 v2)
{
  DN_V2F32 result = DN_M2x3Mul2F32(m1, v2.x, v2.y);
  return result;
}

DN_API DN_Rect DN_M2x3MulRect(DN_M2x3 m1, DN_Rect rect)
{
  DN_2V2F32 rect_range   = DN_RectRange(rect);
  DN_V2F32  m1_min       = DN_M2x3MulV2F32(m1, rect_range.min);
  DN_V2F32  m1_max       = DN_M2x3MulV2F32(m1, rect_range.max);

  // NOTE: Re-establish AABB of the rectangle because it has gone through an arbitrary
  // vertex transformation.
  DN_2V2F32 result_range = DN_ZeroInit;
  result_range.min       = DN_V2F32Min(m1_min, m1_max);
  result_range.max       = DN_V2F32Max(m1_min, m1_max);

  DN_Rect   result       = DN_RectFrom2V2(result_range.min, DN_V2F32Abs(DN_V2F32Sub(result_range.max, result_range.min)));
  return result;
}

DN_API DN_V2F32 DN_RectCenter(DN_Rect rect)
{
  DN_V2F32 result = DN_V2F32Add(rect.pos, DN_V2F32MulF32(rect.size, .5f));
  return result;
}

DN_API bool DN_RectContainsPoint(DN_Rect rect, DN_V2F32 p)
{
  DN_V2F32 min    = rect.pos;
  DN_V2F32 max    = DN_V2F32Add(rect.pos, rect.size);
  bool     result = (p.x >= min.x && p.x <= max.x && p.y >= min.y && p.y <= max.y);
  return result;
}

DN_API bool DN_RectContainsRect(DN_Rect a, DN_Rect b)
{
  DN_V2F32 a_min  = a.pos;
  DN_V2F32 a_max  = DN_V2F32Add(a.pos, a.size);
  DN_V2F32 b_min  = b.pos;
  DN_V2F32 b_max  = DN_V2F32Add(b.pos, b.size);
  bool     result = (DN_V2F32Ge(b_min, a_min) && DN_V2F32Le(b_max, a_max));
  return result;
}

DN_API DN_Rect DN_RectExpand(DN_Rect a, DN_F32 amount)
{
  DN_Rect result  = a;
  result.pos     = DN_V2F32SubF32(result.pos, amount);
  result.size    = DN_V2F32AddF32(result.size, (amount * 2.f));
  return result;
}

DN_API DN_Rect DN_RectExpandV2(DN_Rect a, DN_V2F32 amount)
{
  DN_Rect result = a;
  result.pos = DN_V2F32Sub(result.pos, amount);
  result.size = DN_V2F32Add(result.size, DN_V2F32MulF32(amount, 2.f));
  return result;
}

DN_API bool DN_RectIntersects(DN_Rect a, DN_Rect b)
{
  DN_V2F32 a_min    = a.pos;
  DN_V2F32 a_max    = DN_V2F32Add(a.pos, a.size);
  DN_V2F32 b_min    = b.pos;
  DN_V2F32 b_max    = DN_V2F32Add(b.pos, b.size);
  bool     has_size = a.size.x && a.size.y && b.size.x && b.size.y;
  bool     result   = false;
  if (has_size)
    result = (a_min.x <= b_max.x && a_max.x >= b_min.x) &&
             (a_min.y <= b_max.y && a_max.y >= b_min.y);
  return result;
}

DN_API DN_Rect DN_RectIntersection(DN_Rect a, DN_Rect b)
{
  DN_Rect result = DN_RectFrom2V2(a.pos, DN_V2F32From1N(0));
  if (DN_RectIntersects(a, b)) {
    DN_V2F32 a_min = a.pos;
    DN_V2F32 a_max = DN_V2F32Add(a.pos, a.size);
    DN_V2F32 b_min = b.pos;
    DN_V2F32 b_max = DN_V2F32Add(b.pos, b.size);

    DN_V2F32 min = DN_ZeroInit;
    DN_V2F32 max = DN_ZeroInit;
    min.x        = DN_Max(a_min.x, b_min.x);
    min.y        = DN_Max(a_min.y, b_min.y);
    max.x        = DN_Min(a_max.x, b_max.x);
    max.y        = DN_Min(a_max.y, b_max.y);
    result       = DN_RectFrom2V2(min, DN_V2F32Sub(max, min));
  }
  return result;
}

DN_API DN_Rect DN_RectUnion(DN_Rect a, DN_Rect b)
{
  DN_V2F32 a_min = a.pos;
  DN_V2F32 a_max = DN_V2F32Add(a.pos, a.size);
  DN_V2F32 b_min = b.pos;
  DN_V2F32 b_max = DN_V2F32Add(b.pos, b.size);

  DN_V2F32 min, max;
  min.x          = DN_Min(a_min.x, b_min.x);
  min.y          = DN_Min(a_min.y, b_min.y);
  max.x          = DN_Max(a_max.x, b_max.x);
  max.y          = DN_Max(a_max.y, b_max.y);
  DN_Rect result = DN_RectFrom2V2(min, DN_V2F32Sub(max, min));
  return result;
}

DN_API DN_2V2F32 DN_RectRange(DN_Rect a)
{
  DN_2V2F32 result = DN_ZeroInit;
  result.min       = a.pos;
  result.max       = DN_V2F32Add(a.pos, a.size);
  return result;
}

DN_API bool DN_RectEq(DN_Rect lhs, DN_Rect rhs)
{
  bool result = DN_V2F32Eq(lhs.pos, rhs.pos) && DN_V2F32Eq(lhs.size, rhs.size);
  return result;
}

DN_API DN_F32 DN_RectArea(DN_Rect a)
{
  DN_F32 result = a.size.w * a.size.h;
  return result;
}

DN_API DN_Rect DN_RectCutLeftClip(DN_Rect *rect, DN_F32 amount, DN_RectCutClip clip)
{
  DN_F32 min_x        = rect->pos.x;
  DN_F32 max_x        = rect->pos.x + rect->size.w;
  DN_F32 result_max_x = min_x + amount;
  if (clip)
    result_max_x = DN_Min(result_max_x, max_x);
  DN_Rect result = DN_RectFrom4N(min_x, rect->pos.y, result_max_x - min_x, rect->size.h);
  rect->pos.x    = result_max_x;
  rect->size.w   = max_x - result_max_x;
  return result;
}

DN_API DN_Rect DN_RectCutRightClip(DN_Rect *rect, DN_F32 amount, DN_RectCutClip clip)
{
  DN_F32 min_x        = rect->pos.x;
  DN_F32 max_x        = rect->pos.x + rect->size.w;
  DN_F32 result_min_x = max_x - amount;
  if (clip)
    result_min_x = DN_Max(result_min_x, 0);
  DN_Rect result = DN_RectFrom4N(result_min_x, rect->pos.y, max_x - result_min_x, rect->size.h);
  rect->size.w   = result_min_x - min_x;
  return result;
}

DN_API DN_Rect DN_RectCutTopClip(DN_Rect *rect, DN_F32 amount, DN_RectCutClip clip)
{
  DN_F32 min_y        = rect->pos.y;
  DN_F32 max_y        = rect->pos.y + rect->size.h;
  DN_F32 result_max_y = min_y + amount;
  if (clip)
    result_max_y = DN_Min(result_max_y, max_y);
  DN_Rect result = DN_RectFrom4N(rect->pos.x, min_y, rect->size.w, result_max_y - min_y);
  rect->pos.y    = result_max_y;
  rect->size.h   = max_y - result_max_y;
  return result;
}

DN_API DN_Rect DN_RectCutBottomClip(DN_Rect *rect, DN_F32 amount, DN_RectCutClip clip)
{
  DN_F32 min_y        = rect->pos.y;
  DN_F32 max_y        = rect->pos.y + rect->size.h;
  DN_F32 result_min_y = max_y - amount;
  if (clip)
    result_min_y = DN_Max(result_min_y, 0);
  DN_Rect result = DN_RectFrom4N(rect->pos.x, result_min_y, rect->size.w, max_y - result_min_y);
  rect->size.h   = result_min_y - min_y;
  return result;
}

DN_API DN_Rect DN_RectCutCut(DN_RectCut rect_cut, DN_V2F32 size, DN_RectCutClip clip)
{
  DN_Rect result = DN_ZeroInit;
  if (rect_cut.rect) {
    switch (rect_cut.side) {
      case DN_Side_Left:   result =  DN_RectCutLeftClip  (rect_cut.rect, size.w, clip); break;
      case DN_Side_Right:  result =  DN_RectCutRightClip (rect_cut.rect, size.w, clip); break;
      case DN_Side_Top:    result =  DN_RectCutTopClip   (rect_cut.rect, size.h, clip); break;
      case DN_Side_Bottom: result =  DN_RectCutBottomClip(rect_cut.rect, size.h, clip); break;
      case DN_Side_Count:  result = *rect_cut.rect; DN_AssertInvalidCodePath; break;
    }
  }
  return result;
}

DN_API DN_V2F32 DN_RectInterpV2F32(DN_Rect rect, DN_V2F32 t01)
{
  DN_V2F32 result = DN_V2F32From2N(rect.pos.w + (rect.size.w * t01.x),
                                    rect.pos.h + (rect.size.h * t01.y));
  return result;
}

DN_API DN_V2F32 DN_RectTopLeft(DN_Rect rect)
{
  DN_V2F32 result = DN_RectInterpV2F32(rect, DN_V2F32From2N(0, 0));
  return result;
}

DN_API DN_V2F32 DN_RectTopRight(DN_Rect rect)
{
  DN_V2F32 result = DN_RectInterpV2F32(rect, DN_V2F32From2N(1, 0));
  return result;
}

DN_API DN_V2F32 DN_RectBottomLeft(DN_Rect rect)
{
  DN_V2F32 result = DN_RectInterpV2F32(rect, DN_V2F32From2N(0, 1));
  return result;
}

DN_API DN_V2F32 DN_RectBottomRight(DN_Rect rect)
{
  DN_V2F32 result = DN_RectInterpV2F32(rect, DN_V2F32From2N(1, 1));
  return result;
}

DN_API DN_RaycastV2 DN_RaycastLineIntersectV2(DN_V2F32 origin_a, DN_V2F32 dir_a, DN_V2F32 origin_b, DN_V2F32 dir_b)
{
  // NOTE: Parametric equation of a line
  //
  // p = o + (t*d)
  //
  // - o is the starting 2d point
  // - d is the direction of the line
  // - t is a scalar that scales along the direction of the point
  //
  // To determine if a ray intersections a ray, we want to solve
  //
  // (o_a + (t_a * d_a)) = (o_b + (t_b * d_b))
  //
  // Where '_a' and '_b' represent the 1st and 2nd point's origin, direction
  // and 't' components respectively. This is 2 equations with 2 unknowns
  // (`t_a` and `t_b`) which we can solve for by expressing the equation in
  // terms of `t_a` and `t_b`.
  //
  // Working that math out produces the formula below for 't'.

  DN_RaycastV2 result      = DN_ZeroInit;
  DN_F32       denominator = ((dir_b.y * dir_a.x) - (dir_b.x * dir_a.y));
  if (denominator != 0.0f) {
    result.t_a = (((origin_a.y - origin_b.y) * dir_b.x) + ((origin_b.x - origin_a.x) * dir_b.y)) / denominator;
    result.t_b = (((origin_a.y - origin_b.y) * dir_a.x) + ((origin_b.x - origin_a.x) * dir_a.y)) / denominator;
    result.hit = true;
  }
  return result;
}

typedef struct DN_ArrayFindEqMemcmpContext_ DN_ArrayFindEqMemcmpContext_;
struct DN_ArrayFindEqMemcmpContext_
{
  DN_USize    elem_size;
  void const *find;
};

DN_API DN_ArrayFindResult DN_ArrayFind(void *data, DN_USize count, DN_USize elem_size, void const *find, DN_ArrayFindEqFunc *eq_func)
{
  DN_ArrayFindResult result = DN_ZeroInit;
  DN_Assert(elem_size);
  DN_AssertF(eq_func, "DN_ArrayFind requires an equality function");
  if (!find || count == 0)
    return result;
  DN_Assert(data);
  for (DN_ForIndexU(index, count)) {
    DN_U8 *it = DN_Cast(DN_U8 *) data + (index * elem_size);
    if (eq_func(it, find)) {
      result.index   = index;
      result.value   = it;
      result.success = true;
      break;
    }
  }
  return result;
}

static bool DN_ArrayFindEqMemEqUnsafe_(void const *lhs, void const *find)
{
  DN_ArrayFindEqMemcmpContext_ *context = DN_Cast(DN_ArrayFindEqMemcmpContext_ *) find;
  bool                          result  = DN_MemEqUnsafe(lhs, context->find, context->elem_size);
  return result;
}

DN_API DN_ArrayFindResult DN_ArrayFindMemEq(void *data, DN_USize count, DN_USize elem_size, void const *find)
{
  DN_ArrayFindEqMemcmpContext_ context = DN_ZeroInit;
  context.elem_size                    = elem_size;
  context.find                         = find;
  DN_ArrayFindResult result            = DN_ArrayFind(data, count, elem_size, &context, DN_ArrayFindEqMemEqUnsafe_);
  return result;
}

DN_API void *DN_ArrayInsertArray(void *data, DN_USize *size, DN_USize max, DN_USize elem_size, DN_USize index, void const *items, DN_USize count)
{
  void *result = NULL;
  if (!data || !size || !items || count == 0)
    return result;
  if (*size > max || count > (max - *size))
    return result;
  if (elem_size != 0 &&
      (*size > (DN_USIZE_MAX / elem_size) || count > (DN_USIZE_MAX / elem_size)))
    return result;

  DN_USize clamped_index = DN_Min(index, *size);
  if (clamped_index != *size) {
    char const *src           = DN_Cast(char *)data + (clamped_index * elem_size);
    char const *dest          = DN_Cast(char *)data + ((clamped_index + count) * elem_size);
    char const *end           = DN_Cast(char *)data + (size[0] * elem_size);
    DN_USize    bytes_to_move = end - src;
    DN_Memmove(DN_Cast(void *) dest, src, bytes_to_move);
  }

  result = DN_Cast(char *)data + (clamped_index * elem_size);
  DN_Memmove(result, items, elem_size * count);
  *size += count;
  return result;
}

DN_API void *DN_ArrayPopFront(void *data, DN_USize *size, DN_USize elem_size, DN_USize count)
{
  if (!data || !size || *size == 0 || count == 0)
    return NULL;

  DN_USize pop_count = DN_Min(count, *size);
  void *result = data;

  if (pop_count < *size) {
    char *src = DN_Cast(char *)data + (pop_count * elem_size);
    char *dest = DN_Cast(char *)data;
    DN_USize bytes_to_move = (*size - pop_count) * elem_size;
    DN_Memmove(dest, src, bytes_to_move);
  }

  *size -= pop_count;
  return result;
}

DN_API void *DN_ArrayPopBack(void *data, DN_USize *size, DN_USize elem_size, DN_USize count)
{
  if (!data || !size || *size == 0 || count == 0)
    return NULL;

  DN_USize pop_count = DN_Min(count, *size);
  *size -= pop_count;

  return DN_Cast(char *)data + (*size * elem_size);
}

DN_API DN_USize DN_ArrayEraseRange(void *data, DN_USize *count, DN_USize elem_size, DN_USize begin_index, DN_ISize erase_count, DN_ArrayErase erase)
{
  if (!data || !count || *count == 0 || erase_count == 0)
    return 0;

  DN_USize old_count = *count;

  // Compute the range to erase
  DN_USize start = 0, end = 0;
  if (erase_count < 0) {
    // Erase backwards from begin_index, not inclusive of begin_index
    // Range: [begin_index + count, begin_index)
    // Which is: [begin_index - abs(count), begin_index)
    DN_USize abs_erase_count = (DN_USize)(-(erase_count + 1)) + 1;
    start = (begin_index > abs_erase_count) ? (begin_index - abs_erase_count) : 0;
    end   = begin_index;
  } else {
    start = begin_index;
    end   = (begin_index >= old_count || (DN_USize)erase_count > (old_count - begin_index))
        ? old_count
        : begin_index + (DN_USize)erase_count;
  }

  // Clamp indices to valid bounds
  start = DN_Min(start, old_count);
  end   = DN_Min(end,   old_count);

  // Erase the range [start, end)
  DN_USize real_erase_count = end > start ? end - start : 0;
  if (real_erase_count) {
    char    *dest      = (char *)data + (elem_size * start);
    char    *array_end = (char *)data + (elem_size * *count);
    char    *src       = dest + (elem_size * real_erase_count);
    if (erase == DN_ArrayErase_Stable) {
      // NOTE: The tail is shifted left into the erased slots, preserving order.
      DN_USize move_size = array_end - src;
      DN_Memmove(dest, src, move_size);
    } else if (end <= (*count - real_erase_count)) {
      // NOTE: The tail we're moving into the erased slots is disjoint from the erased range.
      char    *unstable_src = array_end - (elem_size * real_erase_count);
      DN_USize move_size    = array_end - unstable_src;
      DN_Memmove(dest, unstable_src, move_size);
    } else {
      // NOTE: The tail overlaps the erased range, so move the replacement elements one-by-one
      // from the end of the array (order is intentionally not preserved).
      DN_USize last = *count;
      for (DN_USize index = start; index < end; index++) {
        last--;
        if (index != last)
          DN_Memcpy((char *)data + (elem_size * index), (char *)data + (elem_size * last), elem_size);
      }
    }
    *count -= real_erase_count;
  }

  return real_erase_count;
}

DN_API void *DN_ArrayMakeArray(void *data, DN_USize *count, DN_USize max, DN_USize elem_size, DN_USize make_count, DN_ZMem z_mem)
{
  void *result   = NULL;
  bool  can_add  = *count <= (DN_USIZE_MAX - make_count);
  bool  can_index = elem_size == 0 || *count <= (DN_USIZE_MAX / elem_size);
  bool  can_make  = elem_size == 0 || make_count <= (DN_USIZE_MAX / elem_size);
  if (can_add && can_index && can_make) {
    DN_USize new_count = *count + make_count;
    if (new_count <= max) {
      result = DN_Cast(char *) data + (elem_size * count[0]);
      *count = new_count;
      if (z_mem == DN_ZMem_Yes)
        DN_Memset(result, 0, elem_size * make_count);
    }
  }
  return result;
}

DN_API void *DN_ArrayMakeArrayAssert(void *data, DN_USize *count, DN_USize max, DN_USize elem_size, DN_USize make_count, DN_ZMem z_mem, DN_CallSite call_site)
{
  void *result = DN_ArrayMakeArray(data, count, max, elem_size, make_count, z_mem);
  DN_AssertCallSiteF(result, call_site, "Array out of space, failed to add %zu items: array=%p size=%zu max=%zu", make_count, data, *count, max);
  return result;
}

DN_API void *DN_ArrayMakeArrayAllocator(void **data, DN_USize *count, DN_USize *max, DN_USize elem_size, DN_Allocator allocator, DN_USize make_count, DN_ZMem z_mem)
{
  void *result = NULL;
  if (DN_ArrayPrepareAllocator(data, *count, max, elem_size, allocator, make_count))
    result = DN_ArrayMakeArray(*data, count, *max, elem_size, make_count, z_mem);
  return result;
}

DN_API void *DN_ArrayAddArray(void *data, DN_USize *count, DN_USize max, DN_USize elem_size, void const *elems, DN_USize elems_count, DN_AddType add)
{
  DN_USize old_count = *count;
  void *result       = DN_ArrayMakeArray(data, count, max, elem_size, elems_count, DN_ZMem_No);
  if (result) {
    if (add == DN_AddType_Prepend) {
      char *move_dest = DN_Cast(char *)data + (elems_count * elem_size); // Shift elements forward
      char *move_src  = DN_Cast(char *)data;
      DN_Memmove(move_dest, move_src, elem_size * old_count);
      DN_Memcpy(move_src, elems, elems_count * elem_size);
    } else {
      DN_Memcpy(result, elems, elems_count * elem_size);
    }
  }
  return result;
}

DN_API void *DN_ArrayAddArrayAllocator(void **data, DN_USize *count, DN_USize *max, DN_USize elem_size, DN_Allocator allocator, void const *elems, DN_USize elems_count, DN_AddType add)
{
  void *result = NULL;
  if (DN_ArrayPrepareAllocator(data, *count, max, elem_size, allocator, elems_count))
    result = DN_ArrayAddArray(*data, count, *max, elem_size, elems, elems_count, add);
  return result;
}

DN_API void *DN_ArrayAddArrayAssert(void *data, DN_USize *count, DN_USize max, DN_USize elem_size, void const *elems, DN_USize elems_count, DN_AddType add, DN_CallSite call_site)
{
  void *result = DN_ArrayAddArray(data, count, max, elem_size, elems, elems_count, add);
  DN_AssertCallSiteF(result, call_site, "Array out of space, failed to add %zu items: array=%p size=%zu max=%zu", elems_count, data, *count, max);
  return result;
}

DN_API bool DN_ArrayResizeAllocator(void **data, DN_USize *count, DN_USize *max, DN_USize elem_size, DN_Allocator allocator, DN_USize new_max)
{
  bool result = true;
  if (!max || new_max != *max) {
    if (elem_size != 0 && new_max > (DN_USIZE_MAX / elem_size))
      return false;

    DN_USize bytes_to_alloc = elem_size * new_max;
    void    *buffer         = DN_AllocatorAlloc(allocator, bytes_to_alloc, DN_AlignOf(DN_UPtr), DN_ZMem_No);
    if (buffer) {
      DN_USize bytes_to_copy = elem_size * DN_Min(*count, new_max);
      DN_Memcpy(buffer, *data, bytes_to_copy);
      DN_AllocatorDealloc(allocator, *data, (max ? *max : 0) * elem_size);
      *data  = buffer;
      *count = DN_Min(*count, new_max);
      if (max)
        *max = new_max;
    } else {
      result = false;
    }
  }

  return result;
}

DN_API bool DN_ArrayReserveAllocator(void **data, DN_USize *max, DN_USize elem_size, DN_Allocator allocator, DN_USize new_max)
{
  bool result = true;
  if (!max || new_max > *max) {
    // NOTE: Preserve the old capacity (and therefore every live element). Passing 0 here would
    // copy zero elements in `DN_ArrayResizeAllocator` and discard the array contents.
    DN_USize count = (max && *data) ? *max : 0;
    result         = DN_ArrayResizeAllocator(data, &count, max, elem_size, allocator, new_max);
  }
  return result;
}

DN_API bool DN_ArrayPrepareAllocator(void **data, DN_USize count, DN_USize *max, DN_USize elem_size, DN_Allocator allocator, DN_USize add_count)
{
  bool result = false;
  if (count <= (DN_USIZE_MAX - add_count)) {
    result             = true;
    DN_USize new_count = count + add_count;
    if (new_count > *max) {
      DN_USize new_max = DN_Max(new_count, 8);
      bool can_double_in_size = *max <= DN_USIZE_MAX / 2;
      if (can_double_in_size)
        new_max = DN_Max(*max * 2, new_max);
      result = DN_ArrayResizeAllocator(data, &count, max, elem_size, allocator, new_max);
    }
  }
  return result;
}

DN_API DN_USize DN_ArrayCopyPtrAllocator(void **data, void const *src, DN_USize count, DN_USize elem_size, DN_Allocator allocator)
{
  DN_USize result = 0;
  if (DN_ArrayReserveAllocator(data, /*max=*/ &result, elem_size, allocator, /*new_max=*/ count))
    DN_Memcpy(*data, src, elem_size * count);
  return result;
}

DN_API DN_USize DN_ArrayCopyPtrAllocatorAssert(void **data, void const *src, DN_USize count, DN_USize elem_size, DN_Allocator allocator, DN_CallSite call_site)
{
  DN_USize result = DN_ArrayCopyPtrAllocator(data, src, count, elem_size, allocator);
  DN_AssertCallSiteF(result == count, call_site, "Array copy failed, failed to allocate: %zu items", count);
  return result;
}

DN_API bool DN_RingHasSpace(DN_Ring const *ring, DN_U64 size)
{
  DN_AssertF(ring && ring->size, "DN_Ring must be initialised with a non-zero size");
  DN_U64 avail  = ring->write_pos - ring->read_pos;
  DN_U64 space  = ring->size - avail;
  bool   result = space >= size;
  return result;
}

DN_API bool DN_RingHasData(DN_Ring const *ring, DN_U64 size)
{
  DN_AssertF(ring && ring->size, "DN_Ring must be initialised with a non-zero size");
  DN_U64 data   = ring->write_pos - ring->read_pos;
  bool   result = data >= size;
  return result;
}

DN_API void DN_RingWrite(DN_Ring *ring, void const *src, DN_U64 src_size)
{
  DN_AssertF(ring && ring->size, "DN_Ring must be initialised with a non-zero size");
  DN_AssertF(src_size <= ring->size,
            "Payload to write (%s) to ring exceeds the capacity of the ring (%s)",
            DN_Str8x32FromByteCountU64Auto(src_size).data,
            DN_Str8x32FromByteCountU64Auto(ring->size).data);
  DN_U64 offset               = ring->write_pos % ring->size;
  DN_U64 bytes_before_split   = ring->size - offset;
  DN_U64 pre_split_bytes      = DN_Min(bytes_before_split, src_size);
  DN_U64 post_split_bytes     = src_size - pre_split_bytes;
  void const *pre_split_data  = src;
  void const *post_split_data = (DN_Cast(char *)src + pre_split_bytes);
  DN_Memcpy(ring->base + offset, pre_split_data,  pre_split_bytes);
  DN_Memcpy(ring->base,          post_split_data, post_split_bytes);
  ring->write_pos += src_size;
  ring->used_hwm = DN_Max(ring->used_hwm, ring->write_pos - ring->read_pos);
}

DN_API void DN_RingRead(DN_Ring *ring, void *dest, DN_U64 dest_size)
{
  DN_AssertF(ring && ring->size, "DN_Ring must be initialised with a non-zero size");
  DN_Assert(dest_size <= ring->size);
  DN_U64 offset             = ring->read_pos % ring->size;
  DN_U64 bytes_before_split = ring->size - offset;
  DN_U64 pre_split_bytes    = DN_Min(bytes_before_split, dest_size);
  DN_U64 post_split_bytes   = dest_size - pre_split_bytes;
  DN_Memcpy(dest,                           ring->base + offset, pre_split_bytes);
  DN_Memcpy((char *)dest + pre_split_bytes, ring->base,          post_split_bytes);
  ring->read_pos += dest_size;
}

DN_API DN_U32 DN_HTableHashFuncMurmur3KeyBytes(void const *key, DN_USize size)
{
  DN_U32 const DEFAULT_SEED = 0xb255b383;
  DN_U32       result       = DN_Murmur3Hash(DEFAULT_SEED, key, DN_Cast(int)size);
  return result;
}

DN_API DN_U32 DN_HTableHashFuncMurmur3KeyStr8(void const *key, DN_USize size)
{
  DN_Assert(size == sizeof(DN_Str8));
  DN_Str8 *str8_key = DN_Cast(DN_Str8 *)key;
  DN_U32 result     = DN_HTableHashFuncMurmur3KeyBytes(str8_key->data, str8_key->count);
  return result;
}

DN_API bool DN_HTableKeyEqFuncMemcmp(void const *lhs, void const *rhs, DN_USize size)
{
  bool result = DN_Memcmp(lhs, rhs, size) == 0;
  return result;
}

DN_API bool DN_HTableKeyEqFuncStr8Eq(void const *lhs, void const *rhs, DN_USize key_size)
{
  (void)key_size;
  DN_Str8 lhs_str8 = *DN_Cast(DN_Str8*) lhs;
  DN_Str8 rhs_str8 = *DN_Cast(DN_Str8*) rhs;
  bool    result   = DN_Str8EqSensitive(lhs_str8, rhs_str8);
  return result;
}

DN_API DN_HTableInitArgs DN_HTableInitArgsDefaultRaw(void** kvs, DN_USize size_of_kv, DN_USize offset_of_hash, DN_USize size_of_key, DN_USize offset_of_key, DN_USize size_of_value, DN_USize offset_of_value)
{
  DN_HTableInitArgs result = DN_ZeroInit;
  DN_AssertF((*kvs) == 0, "The key-value pointer must be null as the hash table will allocate the objects and keep the pointer in sync with the table for you: %p", *kvs);
  result.hash_func         = DN_HTableHashFuncMurmur3KeyBytes;
  result.key_eq_func       = DN_HTableKeyEqFuncMemcmp;
  result.load_factor       = 0.7f;
  result.max               = 0;
  result.kvs               = kvs;
  result.size_of_kv        = size_of_kv;
  result.offset_of_key     = offset_of_key;
  result.offset_of_hash    = offset_of_hash;
  result.size_of_key       = size_of_key;
  result.offset_of_value   = offset_of_value;
  result.size_of_value     = size_of_value;
  return result;
}

static DN_HTable DN_HTableInit_(DN_HTableInitArgs args)
{
  DN_HTable result   = DN_ZeroInit;
  result.load_factor01   = args.load_factor;
  result.hash_func       = args.hash_func;
  result.key_eq_func     = args.key_eq_func;
  result.kvs             = args.kvs;
  result.size_of_kv      = args.size_of_kv;
  result.offset_of_key   = args.offset_of_key;
  result.offset_of_hash  = args.offset_of_hash;
  result.size_of_key     = args.size_of_key;
  result.offset_of_value = args.offset_of_value;
  result.size_of_value   = args.size_of_value;
  return result;
}

DN_API DN_HTableInitResult DN_HTableInitHeap(DN_HTableInitArgs args, DN_Heap *heap)
{
  DN_HTableInitResult result  = DN_ZeroInit;
  result.table                = DN_HTableInit_(args);
  result.table.heap           = heap;
  result.table.flags         |= DN_HTableFlags_UsingHeap;
  result.success              = DN_HTableResize(&result.table, args.max);
  if (!result.success)
    result.table = DN_Literal(DN_HTable)DN_ZeroInit;
  return result;
}

DN_API DN_HTable DN_HTableInitHeapAssert(DN_HTableInitArgs args, DN_Heap *heap)
{
  DN_HTableInitResult init   = DN_HTableInitHeap(args, heap);
  DN_HTable           result = init.table;
  DN_Assert(init.success);
  return result;
}

DN_API DN_HTableInitResult DN_HTableInitPool(DN_HTableInitArgs args, DN_Pool *pool, DN_HTableDeallocPoolOnDeinit dealloc_pool)
{
  DN_HTableInitResult result = DN_ZeroInit;
  result.table               = DN_HTableInit_(args);
  result.table.pool          = pool;
  result.success             = DN_HTableResize(&result.table, args.max);
  if (dealloc_pool == DN_HTableDeallocPoolOnDeinit_Yes)
    result.table.flags |= DN_HTableFlags_DeallocPoolOnDeinit;
  if (!result.success)
    result.table = DN_Literal(DN_HTable)DN_ZeroInit;
  return result;
}

DN_API DN_HTable DN_HTableInitPoolAssert(DN_HTableInitArgs args, DN_Pool *pool, DN_HTableDeallocPoolOnDeinit dealloc_pool)
{
  DN_HTableInitResult init   = DN_HTableInitPool(args, pool, dealloc_pool);
  DN_HTable           result = init.table;
  DN_Assert(init.success);
  return result;
}

DN_API void DN_HTableDeinit(DN_HTable *table)
{
  if (!table || !table->kvs || !*table->kvs) {
    if (table)
      *table = DN_Literal(DN_HTable)DN_ZeroInit;
    return;
  }

  if ((table->flags & DN_HTableFlags_UsingHeap)) {
    DN_HeapDealloc(table->heap, *table->kvs, table->max * table->size_of_kv);
  } else {
    DN_PoolDealloc(table->pool, *table->kvs);
    if (table->flags & DN_HTableFlags_DeallocPoolOnDeinit)
      DN_ArenaDeinit(table->pool->arena);
  }
  *table->kvs = NULL;
  *table      = DN_Literal(DN_HTable)DN_ZeroInit;
}

static DN_HTableSlot DN_HTableSlotFromArgs_(void *kvs, DN_USize size_of_kv, DN_USize offset_of_hash, DN_USize offset_of_key, DN_USize offset_of_value, DN_USize index)
{
  DN_HTableSlot result = DN_ZeroInit;
  result.kvs_index     = index;
  result.kv_struct     = (DN_Cast(char*) kvs) + (index * size_of_kv);
  result.key           = DN_Cast(char*) result.kv_struct + offset_of_key;
  result.value         = DN_Cast(char*) result.kv_struct + offset_of_value;
  result.hash          = DN_Cast(char*) result.kv_struct + offset_of_hash;
  result.hash_u32      = *DN_Cast(DN_HTableHashType*) result.hash;
  return result;
}

DN_API DN_HTableLookupResult DN_HTableLookup(DN_HTable const *table, void const *key, DN_HTableAllowTombstone allow_tombstone)
{
  DN_HTableLookupResult result = DN_ZeroInit;
  if (table->max == 0 || !key)
    return result;

  DN_Assert(DN_IsPowerOfTwo(table->max));
  DN_U32                hash            = table->hash_func(key, table->size_of_key);
  if (!DN_HTableHashIsValue(hash))
    hash += DN_HTableHashSentinel_FirstValid;
  DN_USize const        mask            = table->max - 1;
  DN_USize              index           = hash & mask;
  DN_USize              probe_increment = 1;
  for (DN_USize offset = 0; offset < table->max; offset++, probe_increment++) {
    DN_HTableSlot slot    = DN_HTableSlotFromIndex(table, index);
    bool          matched = DN_HTableSlotIsEmpty(slot);
    if (!matched && allow_tombstone == DN_HTableAllowTombstone_Yes)
      matched = DN_HTableSlotIsTomb(slot);
    if (!matched)
      matched = DN_HTableSlotIsValue(slot) && slot.hash_u32 == hash && table->key_eq_func(slot.key, key, table->size_of_key);
    if (matched) {
      result.slot     = slot;
      result.key_hash = hash;
      break;
    }
    // NOTE: We use triangular number probing, referenced off jblow's implementation. Triangular
    // numbers are guaranteed to hit every entry in the table. Triangular probing can cause more
    // collisions but avoids the localised clustering of collisions when linear probing. It is less
    // cache-friendly than linear but more cache-friendly than double hashing.
    // https://fgiesen.wordpress.com/2015/02/22/triangular-numbers-mod-2n/
    index = (index + probe_increment) & mask;
  }
  return result;
}

DN_API DN_HTableSlot DN_HTableFind(DN_HTable const *table, void const *key)
{
  DN_HTableLookupResult lookup = DN_HTableLookup(table, key, DN_HTableAllowTombstone_No);
  DN_HTableSlot         result = DN_ZeroInit;
  if (DN_HTableSlotIsValue(lookup.slot))
    result = lookup.slot;
  return result;
}

DN_API void* DN_HTableValueFromFind(DN_HTable const *table, void const *key)
{
  DN_HTableSlot slot    = DN_HTableFind(table, key);
  void          *result = slot.value; // Might be null if the key was not found
  return result;
}

DN_API DN_HTableSlot DN_HTableSlotFromIndex(DN_HTable const* table, DN_USize index)
{
  DN_HTableSlot result = DN_ZeroInit;
  if (index < table->max)
    result = DN_HTableSlotFromArgs_(*table->kvs, table->size_of_kv, table->offset_of_hash, table->offset_of_key, table->offset_of_value, index);
  return result;
}

DN_API bool DN_HTableResize(DN_HTable *table, DN_USize new_max)
{
  if (!table || !table->kvs || !table->size_of_kv)
    return false;

  if (new_max == 0)
    new_max = 32;
  if (!DN_IsPowerOfTwo(new_max))
    new_max = DN_AlignUpPowerOfTwoUSize(new_max);
  if (new_max > (DN_USIZE_MAX / table->size_of_kv))
    return false;

  void* new_kvs         = DN_ZeroInit;
  DN_USize new_kvs_size = new_max * table->size_of_kv;
  if (table->flags & DN_HTableFlags_UsingHeap) {
    new_kvs = DN_HeapAllocCallSite(table->heap, /*reserve*/ new_kvs_size, /*commit*/ new_kvs_size, DN_HeapAllocFlag_Nil, DN_CallSiteNowNamed("DN HTable Resize"));
  } else {
    new_kvs = DN_PoolAlloc(table->pool, new_max * table->size_of_kv);
  }

  bool rehash_ok = true;
  if (new_kvs) {
    // NOTE: Copy over the old table slots into the new table storage
    void*    old_kvs   = *table->kvs;
    DN_USize old_max   = table->max;
    table->count       = table->tombs_count = 0;
    table->max         = new_max;
    *table->kvs        = new_kvs;
    for (DN_ForIndexU(index, old_max)) {
      DN_HTableSlot old_slot = DN_HTableSlotFromArgs_(old_kvs, table->size_of_kv, table->offset_of_hash, table->offset_of_key, table->offset_of_value, index);
      if (DN_HTableSlotIsValue(old_slot)) {
        DN_HTableAddResult add = DN_HTableAdd(table, old_slot.key, old_slot.value);
        if (!add.success)
          rehash_ok = false;
      }
    }

    if (old_kvs) {
      if (table->flags & DN_HTableFlags_UsingHeap)
        DN_HeapDealloc(table->heap, old_kvs, old_max * table->size_of_kv);
      else
        DN_PoolDealloc(table->pool, old_kvs);
    }
  }

  bool result = new_kvs != NULL && rehash_ok;
  return result;
}

DN_API DN_HTablePrepareResult DN_HTablePrepare(DN_HTable *table, DN_USize add_count)
{
  DN_HTablePrepareResult result = DN_ZeroInit;
  result.success               = true;
  DN_USize new_count           = table->count + table->tombs_count + add_count;
  DN_F32   new_load_factor     = table->max ? new_count / DN_Cast(DN_F32) table->max : table->load_factor01;
  if (new_load_factor >= table->load_factor01) {
    // NOTE: In this branch, the total number of actively used slots (including tombstones) and the
    // `add_amount` exceeds the load factor of the table. We check if doubling the `count` of just
    // the _active slots_ in the table would still fit under the table's load factor. If it does
    // then the table is currently mostly tombstones, we can avoid doubling the size of the table by
    // rehashing which will wipe out the tombstones.
    DN_USize new_max = 0;
    if (((table->count * 2) + 1) < (table->max * table->load_factor01))
      new_max = table->max; // "Mostly tombstones" branch
    else
      new_max = table->max * 2;

    result.needed_resize = true;
    result.success       = DN_HTableResize(table, new_max);
  }
  return result;
}

DN_API void DN_HTableClear(DN_HTable *table)
{
  for (DN_ForIndexU(index, table->max)) {
    DN_HTableSlot slot = DN_HTableSlotFromIndex(table, index);
    DN_Memset(slot.hash, DN_HTableHashSentinel_Empty, sizeof(slot.hash_u32));
  }
  table->tombs_count = 0;
  table->count       = 0;
}

DN_API DN_HTableAddResult DN_HTableMake(DN_HTable* table, void* key)
{
  // NOTE: First do the lookup ignoring tombstones. This probes the chain looking for the existence
  // of the value.
  DN_HTableLookupResult lookup              = DN_HTableLookup(table, key, DN_HTableAllowTombstone_No);
  bool                  load_factor_is_good = true;
  if (DN_HTableSlotIsValue(lookup.slot)) {
    // NOTE: If it exists, this is the easy path, we can update the slot returned in the lookup.
    //
    // Note that we do not check if `hash_u32` is the empty value, because that empty value might
    // be at the end of a probe chain. If we were to use that slot, this key-value could potentially
    // be placed spatially far away from the optimal position (if there were tombstones closer
    // that we skipped over, we want to use those). Hence we take the else branch and do the lookup
    // again, this time allowing us to match the tombstone or the first empty slot.
  } else {
    // NOTE: The value does not exist, look it up again but match on the first tombstone/empty slot
    lookup                     = DN_HTableLookup(table, key, DN_HTableAllowTombstone_Yes);
    bool add_will_use_new_slot = DN_HTableSlotIsEmpty(lookup.slot);
    if (add_will_use_new_slot) {
      DN_HTablePrepareResult resize = DN_HTablePrepare(table, 1);
      if (resize.success)
        lookup = DN_HTableLookup(table, key, DN_HTableAllowTombstone_Yes);
      else
        load_factor_is_good = false;
    }
  }

  // NOTE: Update the table slot/kv
  DN_HTableAddResult result = DN_ZeroInit;
  if (load_factor_is_good) {
    result.success = true;
    result.slot    = lookup.slot;
    if (DN_HTableSlotIsEmpty(result.slot)) {
      table->count++;
    } else if (DN_HTableSlotIsTomb(result.slot)) {
      DN_Assert(table->tombs_count);
      table->tombs_count--;
      table->count++;
    } else {
      result.existed = true;
    }

    // NOTE: Update the slot with the given data
    if (result.existed) {
      DN_Assert(result.slot.hash_u32 == lookup.key_hash);
    } else {
      result.slot.hash_u32 = lookup.key_hash;
      DN_Assert(result.slot.hash);
      DN_Assert(result.slot.key);
      DN_Memcpy(result.slot.hash, &lookup.key_hash, sizeof(lookup.key_hash));
      DN_Memcpy(result.slot.key, key, table->size_of_key);
    }
  }
  return result;
}

DN_API DN_HTableAddResult DN_HTableAdd(DN_HTable* table, void* key, void* value)
{
  DN_HTableAddResult result = DN_HTableMake(table, key);
  if (result.success)
    DN_Memcpy(result.slot.value, value, table->size_of_value);
  return result;
}

DN_API bool DN_HTableDel(DN_HTable *table, void *key)
{
  DN_HTableLookupResult lookup = DN_HTableLookup(table, key, DN_HTableAllowTombstone_No);
  bool                  result = DN_HTableSlotIsValue(lookup.slot);
  if (result) {
    DN_HTableHashType sentinel = DN_HTableHashSentinel_Tomb;
    DN_Memcpy(lookup.slot.hash, &sentinel, sizeof(sentinel));
    table->tombs_count++;
    DN_Assert(table->count);
    table->count--;
  }
  return result;
}

DN_API void DN_BinPackU64(DN_BinPack *pack, DN_BinPackMode mode, DN_U64 *item)
{
  DN_U64 const VALUE_MASK   = 0b01111111;
  DN_U8 const  CONTINUE_BIT = 0b10000000;

  if (mode == DN_BinPackMode_Serialise) {
    DN_U64 it = *item;
    do {
      DN_U8 write_value = DN_Cast(DN_U8)(it & VALUE_MASK);
      it >>= 7;
      if (it)
        write_value |= CONTINUE_BIT;
      DN_Str8BuilderAppendBytesCopy(&pack->writer, &write_value, sizeof(write_value));
    } while (it);
  } else {
    *item              = 0;
    DN_USize bits_read = 0;
    for (DN_U8 src = CONTINUE_BIT; (src & CONTINUE_BIT) && bits_read < 64; bits_read += 7) {
      if (!DN_VerifyWarningF(pack->read_index < pack->read.count,
                             "Bin pack deserialiser hit end-of-stream (read %zu of %zu bytes) but the var-int stream did not encode its end correctly",
                             pack->read_index,
                             pack->read.count))
        break;
      src               = pack->read.data[pack->read_index++];
      DN_U8 masked_src  = src & VALUE_MASK;
      *item            |= (DN_Cast(DN_U64) masked_src << bits_read);
    }
  }
}

DN_API void DN_BinPackVarInt_(DN_BinPack *pack, DN_BinPackMode mode, void *item, DN_USize count)
{
  DN_U64 value = 0;
  DN_AssertF(count <= sizeof(value),
             "An item larger than 64 bits (%zu) is trying to be packed as a variable integer which is not supported",
             count * 8);

  if (mode == DN_BinPackMode_Serialise) // Read `item` into U64 `value`
    DN_Memcpy(&value, item, count);

  DN_BinPackU64(pack, mode, &value);

  if (mode == DN_BinPackMode_Deserialise) // Write U64 `value` into `item`
    DN_Memcpy(item, &value, count);
}

DN_API bool DN_BinPackIsEndOfReadStream(DN_BinPack const *pack)
{
  bool result = pack->read_index == pack->read.count;
  return result;
}

DN_API void DN_BinPackUSize(DN_BinPack *pack, DN_BinPackMode mode, DN_USize *item)
{
  DN_BinPackVarInt_(pack, mode, item, sizeof(*item));
}

DN_API void DN_BinPackU32(DN_BinPack *pack, DN_BinPackMode mode, DN_U32 *item)
{
  DN_BinPackVarInt_(pack, mode, item, sizeof(*item));
}

DN_API void DN_BinPackU16(DN_BinPack *pack, DN_BinPackMode mode, DN_U16 *item)
{
  DN_BinPackVarInt_(pack, mode, item, sizeof(*item));
}

DN_API void DN_BinPackU8(DN_BinPack *pack, DN_BinPackMode mode, DN_U8 *item)
{
  DN_BinPackVarInt_(pack, mode, item, sizeof(*item));
}

DN_API void DN_BinPackI64(DN_BinPack *pack, DN_BinPackMode mode, DN_I64 *item)
{
  DN_BinPackVarInt_(pack, mode, item, sizeof(*item));
}

DN_API void DN_BinPackI32(DN_BinPack *pack, DN_BinPackMode mode, DN_I32 *item)
{
  DN_BinPackVarInt_(pack, mode, item, sizeof(*item));
}

DN_API void DN_BinPackI16(DN_BinPack *pack, DN_BinPackMode mode, DN_I16 *item)
{
  DN_BinPackVarInt_(pack, mode, item, sizeof(*item));
}

DN_API void DN_BinPackI8(DN_BinPack *pack, DN_BinPackMode mode, DN_I8 *item)
{
  DN_BinPackVarInt_(pack, mode, item, sizeof(*item));
}

DN_API void DN_BinPackF64(DN_BinPack *pack, DN_BinPackMode mode, DN_F64 *item)
{
  DN_BinPackVarInt_(pack, mode, item, sizeof(*item));
}

DN_API void DN_BinPackF32(DN_BinPack *pack, DN_BinPackMode mode, DN_F32 *item)
{
  DN_BinPackVarInt_(pack, mode, item, sizeof(*item));
}

DN_API void DN_BinPackV2(DN_BinPack *pack, DN_BinPackMode mode, DN_V2F32 *item)
{
  DN_BinPackF32(pack, mode, &item->x);
  DN_BinPackF32(pack, mode, &item->y);
}

DN_API void DN_BinPackV4(DN_BinPack *pack, DN_BinPackMode mode, DN_V4F32 *item)
{
  DN_BinPackF32(pack, mode, &item->x);
  DN_BinPackF32(pack, mode, &item->y);
  DN_BinPackF32(pack, mode, &item->z);
  DN_BinPackF32(pack, mode, &item->w);
}

DN_API void DN_BinPackBool(DN_BinPack *pack, DN_BinPackMode mode, bool *item)
{
  DN_BinPackVarInt_(pack, mode, item, sizeof(*item));
}

DN_API void DN_BinPackStr8FromArena(DN_BinPack *pack, DN_Arena *arena, DN_BinPackMode mode, DN_Str8 *string)
{
  DN_BinPackVarInt_(pack, mode, &string->count, sizeof(string->count));
  if (mode == DN_BinPackMode_Serialise) {
    DN_Str8BuilderAppendBytesCopy(&pack->writer, string->data, string->count);
  } else {
    DN_Str8 src       = DN_Str8Subset(pack->read, pack->read_index, string->count);
    *string           = DN_Str8FromStr8Arena(src, arena);
    pack->read_index += src.count;
  }
}

DN_API void DN_BinPackStr8FromPool(DN_BinPack *pack, DN_Pool *pool, DN_BinPackMode mode, DN_Str8 *string)
{
  DN_BinPackVarInt_(pack, mode, &string->count, sizeof(string->count));
  if (mode == DN_BinPackMode_Serialise) {
    DN_Str8BuilderAppendBytesCopy(&pack->writer, string->data, string->count);
  } else {
    DN_Str8 src       = DN_Str8Subset(pack->read, pack->read_index, string->count);
    *string           = DN_Str8FromStr8Pool(src, pool);
    pack->read_index += src.count;
  }
}

DN_API DN_Str8 DN_BinPackStr8FromBuffer(DN_BinPack *pack, DN_BinPackMode mode, char *ptr, DN_USize *size, DN_USize max)
{
  DN_BinPackCBuffer(pack, mode, ptr, size, max);
  DN_Str8 result = DN_Str8FromPtr(ptr, *size);
  return result;
}

DN_API void DN_BinPackBytesFromArena(DN_BinPack *pack, DN_Arena *arena, DN_BinPackMode mode, void **ptr, DN_USize *size)
{
  DN_Str8 string = DN_Str8FromPtr(*ptr, *size);
  DN_BinPackStr8FromArena(pack, arena, mode, &string);
  *ptr  = string.data;
  *size = string.count;
}

DN_API void DN_BinPackBytesFromPool(DN_BinPack *pack, DN_Pool *pool, DN_BinPackMode mode, void **ptr, DN_USize *size)
{
  DN_Str8 string = DN_Str8FromPtr(*ptr, *size);
  DN_BinPackStr8FromPool(pack, pool, mode, &string);
  *ptr  = string.data;
  *size = string.count;
}

DN_API void DN_BinPackCArray(DN_BinPack *pack, DN_BinPackMode mode, void *ptr, DN_USize size)
{
  DN_BinPackVarInt_(pack, mode, &size, sizeof(size));
  if (mode == DN_BinPackMode_Serialise) {
    DN_Str8BuilderAppendBytesCopy(&pack->writer, ptr, size);
  } else {
    DN_Str8 src = DN_Str8Subset(pack->read, pack->read_index, size);
    DN_Assert(src.count == size);
    DN_Memcpy(ptr, src.data, DN_Min(src.count, size));
    pack->read_index += src.count;
  }
}

DN_API void DN_BinPackCBuffer(DN_BinPack *pack, DN_BinPackMode mode, char *ptr, DN_USize *size, DN_USize max)
{
  if (mode == DN_BinPackMode_Serialise) {
    DN_BinPackUSize(pack, mode, size);
    DN_Str8BuilderAppendBytesCopy(&pack->writer, ptr, *size);
  } else {
    DN_U64 size_u64 = 0;
    DN_BinPackU64(pack, mode, &size_u64);
    DN_Assert(size_u64 < DN_USIZE_MAX);
    DN_Assert(size_u64 <= max);

    *size = DN_Min(size_u64, max);
    DN_Memcpy(ptr, pack->read.data + pack->read_index, *size);
    pack->read_index += size_u64;
  }
}

DN_API DN_Str8 DN_BinPackBuild(DN_BinPack const *pack, DN_Arena *arena)
{
  DN_Str8 result = DN_Str8FromStr8BuilderArena(&pack->writer, arena);
  return result;
}

DN_API DN_CsvTokeniser DN_CsvTokeniserInit(DN_Str8 string, char delimiter)
{
  DN_CsvTokeniser result = DN_ZeroInit;
  result.string          = string;
  result.delimiter       = delimiter;
  return result;
}

DN_API bool DN_CsvTokeniserValid(DN_CsvTokeniser *tokeniser)
{
  bool result = tokeniser && !tokeniser->bad;
  return result;
}

static void DN_CsvTokeniserEatNewLines_(DN_CsvTokeniser *tokeniser)
{
  char const *end = tokeniser->string.data + tokeniser->string.count;
  while (tokeniser->it[0] == '\n' || tokeniser->it[0] == '\r')
    if (++tokeniser->it == end)
      break;
}

DN_API bool DN_CsvTokeniserNextRow(DN_CsvTokeniser *tokeniser)
{
  bool result = false;
  if (DN_CsvTokeniserValid(tokeniser) && tokeniser->string.count) {
    // NOTE: First time querying row iterator is nil, let tokeniser advance
    if (tokeniser->it) {
      // NOTE: Only advance the tokeniser if we're at the end of the line and
      // there's more to tokenise.
      char const *end = tokeniser->string.data + tokeniser->string.count;
      if (tokeniser->it != end && tokeniser->end_of_line) {
        tokeniser->end_of_line = false;
        result                 = true;
      }
    }
  }

  return result;
}

DN_API DN_Str8 DN_CsvTokeniserNextField(DN_CsvTokeniser *tokeniser)
{
  DN_Str8 result = DN_ZeroInit;
  if (!DN_CsvTokeniserValid(tokeniser))
    return result;

  if (tokeniser->string.count == 0) {
    tokeniser->bad = true;
    return result;
  }

  // NOTE: First time tokeniser is invoked with a string, set up initial state.
  char const *string_end = tokeniser->string.data + tokeniser->string.count;
  if (!tokeniser->it) {
    tokeniser->it = tokeniser->string.data;
    DN_CsvTokeniserEatNewLines_(tokeniser); // NOTE: Skip any leading new lines
  }

  // NOTE: Tokeniser pointing at end, no more valid data to parse.
  if (tokeniser->it == string_end)
    return result;

  // NOTE: Scan forward until the next control character.
  // 1. '"'                   Double quoted field,  extract everything between the quotes.
  // 2. tokeniser->delimiter  End of the field,     extract everything leading up to the delimiter.
  // 3. '\n'                  Last field in record, extract everything leading up the the new line.
  char const *begin = tokeniser->it;
  while (tokeniser->it != string_end && (tokeniser->it[0] != '"' &&
                                         tokeniser->it[0] != tokeniser->delimiter &&
                                         tokeniser->it[0] != '\n' &&
                                         tokeniser->it[0] != '\r'))
    tokeniser->it++;

  char const *end   = tokeniser->it;
  bool quoted_field = (tokeniser->it != string_end) && tokeniser->it[0] == '"';
  if (quoted_field) {
    begin = ++tokeniser->it; // Begin after the quote

    // NOTE: Scan forward until the next '"' which marks the end of the field
    // unless it is escaped by another '"'.
    for (;;) {
      while (tokeniser->it != string_end && tokeniser->it[0] != '"')
        tokeniser->it++;

      if (tokeniser->it != string_end && tokeniser->it + 1 != string_end && tokeniser->it[1] == '"') {
        tokeniser->it += 2; // Escaped quote, keep scanning
        continue;
      }
      break;
    }

    end = tokeniser->it; // Closing quote (or end of string if unterminated)

    // NOTE: Skip anything between the closing quote and the row/field terminator.
    while (tokeniser->it != string_end &&
           tokeniser->it[0] != tokeniser->delimiter &&
           tokeniser->it[0] != '\n' &&
           tokeniser->it[0] != '\r')
      tokeniser->it++;
  }

  // NOTE: Row termination is determined by the terminator, not the closing quote.
  tokeniser->end_of_line = (tokeniser->it == string_end ||
                            tokeniser->it[0] == '\n' ||
                            tokeniser->it[0] == '\r');

  // NOTE: Advance past the terminator, consuming CRLF as a pair.
  if (tokeniser->it != string_end) {
    if (tokeniser->it[0] == '\r' && tokeniser->it + 1 != string_end && tokeniser->it[1] == '\n')
      tokeniser->it += 2;
    else
      tokeniser->it++;
  }

  // NOTE: Generate the record
  result.data  = DN_Cast(char *) begin;
  result.count = DN_Cast(DN_USize)(end - begin);
  return result;
}

DN_API DN_Str8 DN_CsvTokeniserNextColumn(DN_CsvTokeniser *tokeniser)
{
  DN_Str8 result = DN_ZeroInit;
  if (!DN_CsvTokeniserValid(tokeniser))
    return result;

  // NOTE: End of line, the user must explicitly advance to the next row
  if (tokeniser->end_of_line)
    return result;

  // NOTE: Advance tokeniser to the next field in the row
  result = DN_CsvTokeniserNextField(tokeniser);
  return result;
}

DN_API void DN_CsvTokeniserSkipLine(DN_CsvTokeniser *tokeniser)
{
  while (DN_CsvTokeniserValid(tokeniser) && !tokeniser->end_of_line)
    DN_CsvTokeniserNextColumn(tokeniser);
  DN_CsvTokeniserNextRow(tokeniser);
}

DN_API int DN_CsvTokeniserNextN(DN_CsvTokeniser *tokeniser, DN_Str8 *fields, int fields_size, bool column_iterator)
{
  if (!DN_CsvTokeniserValid(tokeniser) || !fields || fields_size <= 0)
    return 0;

  int result = 0;
  for (; result < fields_size; result++) {
    fields[result] = column_iterator ? DN_CsvTokeniserNextColumn(tokeniser) : DN_CsvTokeniserNextField(tokeniser);
    if (!DN_CsvTokeniserValid(tokeniser) || !fields[result].data)
      break;
  }

  return result;
}

DN_API int DN_CsvTokeniserNextColumnN(DN_CsvTokeniser *tokeniser, DN_Str8 *fields, int fields_size)
{
  int result = DN_CsvTokeniserNextN(tokeniser, fields, fields_size, true /*column_iterator*/);
  return result;
}

DN_API int DN_CsvTokeniserNextFieldN(DN_CsvTokeniser *tokeniser, DN_Str8 *fields, int fields_size)
{
  int result = DN_CsvTokeniserNextN(tokeniser, fields, fields_size, false /*column_iterator*/);
  return result;
}

DN_API void DN_CsvTokeniserSkipLineN(DN_CsvTokeniser *tokeniser, int count)
{
  for (int i = 0; i < count && DN_CsvTokeniserValid(tokeniser); i++)
    DN_CsvTokeniserSkipLine(tokeniser);
}

DN_API void DN_CsvPackU64(DN_CsvPack *pack, DN_CsvSerialise serialise, DN_U64 *value)
{
  if (serialise == DN_CsvSerialise_Read) {
    DN_Str8          csv_value = DN_CsvTokeniserNextColumn(&pack->read_tokeniser);
    DN_U64FromResult to_u64    = DN_U64FromStr8(csv_value);
    DN_Assert(to_u64.success);
    *value = to_u64.value;
  } else {
    DN_Str8BuilderAppendF(&pack->write_builder, "%s%I64u", pack->write_column++ ? "," : "", *value);
  }
}

DN_API void DN_CsvPackI64(DN_CsvPack *pack, DN_CsvSerialise serialise, DN_I64 *value)
{
  if (serialise == DN_CsvSerialise_Read) {
    DN_Str8          csv_value = DN_CsvTokeniserNextColumn(&pack->read_tokeniser);
    DN_I64FromResult to_i64    = DN_I64FromStr8(csv_value);
    DN_Assert(to_i64.success);
    *value = to_i64.value;
  } else {
    DN_Str8BuilderAppendF(&pack->write_builder, "%s%I64d", pack->write_column++ ? "," : "", *value);
  }
}

DN_API void DN_CsvPackI32(DN_CsvPack *pack, DN_CsvSerialise serialise, DN_I32 *value)
{
  DN_I64 u64 = *value;
  DN_CsvPackI64(pack, serialise, &u64);
  if (serialise == DN_CsvSerialise_Read)
    *value = DN_SaturateCastI64ToI32(u64);
}

DN_API void DN_CsvPackI16(DN_CsvPack *pack, DN_CsvSerialise serialise, DN_I16 *value)
{
  DN_I64 u64 = *value;
  DN_CsvPackI64(pack, serialise, &u64);
  if (serialise == DN_CsvSerialise_Read)
    *value = DN_SaturateCastI64ToI16(u64);
}

DN_API void DN_CsvPackI8(DN_CsvPack *pack, DN_CsvSerialise serialise, DN_I8 *value)
{
  DN_I64 u64 = *value;
  DN_CsvPackI64(pack, serialise, &u64);
  if (serialise == DN_CsvSerialise_Read)
    *value = DN_SaturateCastI64ToI8(u64);
}

DN_API void DN_CsvPackU32(DN_CsvPack *pack, DN_CsvSerialise serialise, DN_U32 *value)
{
  DN_U64 u64 = *value;
  DN_CsvPackU64(pack, serialise, &u64);
  if (serialise == DN_CsvSerialise_Read)
    *value = DN_SaturateCastU64ToU32(u64);
}

DN_API void DN_CsvPackU16(DN_CsvPack *pack, DN_CsvSerialise serialise, DN_U16 *value)
{
  DN_U64 u64 = *value;
  DN_CsvPackU64(pack, serialise, &u64);
  if (serialise == DN_CsvSerialise_Read)
    *value = DN_SaturateCastU64ToU16(u64);
}

DN_API void DN_CsvPackBoolAsU64(DN_CsvPack *pack, DN_CsvSerialise serialise, bool *value)
{
  DN_U64 u64 = *value;
  DN_CsvPackU64(pack, serialise, &u64);
  if (serialise == DN_CsvSerialise_Read)
    *value = u64 ? 1 : 0;
}

DN_API void DN_CsvPackStr8(DN_CsvPack *pack, DN_CsvSerialise serialise, DN_Str8 *str8, DN_Arena *arena)
{
  if (serialise == DN_CsvSerialise_Read) {
    DN_Str8 csv_value = DN_CsvTokeniserNextColumn(&pack->read_tokeniser);
    *str8             = DN_Str8FromStr8Arena(csv_value, arena);
  } else {
    DN_Str8BuilderAppendF(&pack->write_builder, "%s%.*s", pack->write_column++ ? "," : "", DN_Str8PrintFmt(*str8));
  }
}

DN_API void DN_CsvPackBuffer(DN_CsvPack *pack, DN_CsvSerialise serialise, void *dest, DN_USize *size)
{
  if (serialise == DN_CsvSerialise_Read) {
    DN_Str8 csv_value = DN_CsvTokeniserNextColumn(&pack->read_tokeniser);
    *size             = DN_Min(*size, csv_value.count);
    DN_Memcpy(dest, csv_value.data, *size);
  } else {
    DN_Str8BuilderAppendF(&pack->write_builder, "%s%.*s", pack->write_column++ ? "," : "", DN_Cast(int)(*size), DN_Cast(char *)dest);
  }
}

DN_API void DN_CsvPackBufferWithMax(DN_CsvPack *pack, DN_CsvSerialise serialise, void *dest, DN_USize *size, DN_USize max)
{
  if (serialise == DN_CsvSerialise_Read)
    *size = max;
  DN_CsvPackBuffer(pack, serialise, dest, size);
}

DN_API bool DN_CsvPackNewLine(DN_CsvPack *pack, DN_CsvSerialise serialise)
{
  bool result = true;
  if (serialise == DN_CsvSerialise_Read) {
    result = DN_CsvTokeniserNextRow(&pack->read_tokeniser);
  } else {
    pack->write_column = 0;
    result             = DN_Str8BuilderAppendRef(&pack->write_builder, DN_Str8Lit("\n"));
  }
  return result;
}

DN_API DN_TestCore DN_TestInit(DN_Arena *arena)
{
  DN_TestCore result = DN_ZeroInit;
  result.arena       = arena;
  result.pool        = DN_PoolFromArena(arena, DN_POOL_DEFAULT_ALIGN);
  DN_PArrayReservePool(result.groups, &result.groups_max, &result.pool, 32);
  return result;
}

DN_API void DN_TestGroupBeginF(DN_TestCore *test, char const *fmt, ...)
{
  DN_AssertF(!test->curr_group, "Previous test group (%.*s) must be ended before starting a new group", DN_Str8PrintFmt(test->curr_group->name));

  // NOTE: Allocate the group
  DN_PArrayPreparePool(test->groups, test->groups_count, &test->groups_max, &test->pool, 1);
  DN_TestGroup *group = DN_PArrayMakeZ(test->groups, &test->groups_count, test->groups_max);

  // NOTE: Initially allocate 32 test entries per group
  DN_PArrayReservePool(group->entries, &group->entries_max, &test->pool, 32);

  // NOTE: Set up the group
  va_list args;
  va_start(args, fmt);
  group->name = DN_Str8FmtVArena(test->arena, fmt, args);
  va_end(args);

  // NOTE: Mark as active
  test->curr_group = group;
  #if DN_WITH_OS
  group->ts_begin  = DN_Os_PerfCounterNow();
  #endif
}

DN_API void DN_TestGroupEnd(DN_TestCore *test)
{
  DN_TestGroup *group = test->curr_group;
  DN_AssertF(group, "Test group must be started before attempting to end it");
  #if DN_WITH_OS
  group->ts_end    = DN_Os_PerfCounterNow();
  #endif
  test->curr_group = NULL;
}

DN_API void DN_TestBeginF(DN_TestCore *test, char const *fmt, ...)
{
  DN_AssertF(test->curr_group, "Test group must be begun first before creating a test");

  // NOTE:Allocate test entry
  DN_TestGroup *group = test->curr_group;
  DN_PArrayPreparePool(group->entries, group->entries_count, &group->entries_max, &test->pool, 1);
  DN_AssertF(!group->curr_entry, "Test (%.*s) must be ended before starting another test in the group (%.*s)", DN_Str8PrintFmt(group->curr_entry->name), DN_Str8PrintFmt(group->name));
  DN_TestEntry *entry = DN_PArrayMakeZ(group->entries, &group->entries_count, group->entries_max);

  // NOTE: Fill in test entry
  va_list args;
  va_start(args, fmt);
  entry->name = DN_Str8FmtVArena(test->arena, fmt, args);
  va_end(args);

  // NOTE: Mark as active
  group->curr_entry = entry;
  #if DN_WITH_OS
  entry->ts_begin   = DN_Os_PerfCounterNow();
  #endif
  test->total_count++;
}

DN_API void DN_TestEnd(DN_TestCore *test)
{
  DN_TestGroup *group = test->curr_group;
  DN_AssertF(group, "Test group must be started before attempting to end a test in it");
  DN_TestEntry *entry = group->curr_entry;
  DN_AssertF(entry, "Test must be started before attempting to end a test in group (%.*s)", DN_Str8PrintFmt(group->name));

  #if DN_WITH_OS
  entry->ts_end     = DN_Os_PerfCounterNow();
  #endif
  if (entry->failed)
    test->total_failed++;
  else
    test->total_passed++;
  group->curr_entry = NULL;
}

DN_API DN_Str8 DN_Str8FromTestCore(DN_TestCore const *test, DN_Arena *arena, DN_Str8FromTestCoreFlags flags)
{
  DN_TcScratch scratch       = DN_TcScratchBeginArena(&arena, 1);
  DN_USize     padding_count = 100;
  DN_Str8      padding_line  = DN_Str8FillF(&scratch.arena, padding_count, ".");
  if (flags & DN_Str8FromTestCoreFlags_Colour)
    padding_line = DN_Str8FmtAnsiColourU8RgbArena(DN_AnsiColourMode_Fg, 64, 64, 64, &scratch.arena, "%.*s", DN_Str8PrintFmt(padding_line));

  DN_V3F32 const good_colour = DN_V3F32From3N(0, 255, 0);
  DN_V3F32 const bad_colour  = DN_V3F32From3N(255, 0, 0);
  DN_Str8Builder builder     = DN_Str8BuilderFromArena(arena);
  for (DN_ForItSize(group_it, DN_TestGroup const, test->groups, test->groups_count)) {
    DN_TestGroup const* group           = group_it.data;
    DN_USize            group_successes = 0;
    DN_USize            group_failures  = 0;
    DN_MSVC_WARNING_PUSH
    DN_MSVC_WARNING_DISABLE(6067) // _Param_(5) in call to 'DN_Str8BuilderAppendF' must be the address of a string. Actual type: 'const unsigned __int64'.
    DN_MSVC_WARNING_DISABLE(6271) // Extra argument passed to 'DN_Str8BuilderAppendF'.
    DN_Str8BuilderAppendF(&builder, "[%.*s] (%'zu test%s)\n", DN_Str8PrintFmt(group->name), group->entries_count, (group->entries_count > 1) ? "s" : "");
    DN_MSVC_WARNING_POP
    for (DN_ForItSize(entry_it, DN_TestEntry const, group->entries, group->entries_count)) {
      DN_TestEntry const* entry = entry_it.data;
      if (entry->failed)
        group_failures++;
      else
        group_successes++;

      // NOTE: Extract the test name and pad the line with dots (.)
      DN_Str8  test_prefix = DN_Str8FmtArena(&scratch.arena, "  [%zu/%zu] %.*s ", entry_it.index + 1, group->entries_count, DN_Str8PrintFmt(entry->name));
      if (test_prefix.count < padding_line.count) {
        DN_USize remaining = padding_line.count - test_prefix.count;
        DN_Str8  padder    = DN_Str8Subset(padding_line, 0, remaining);
        test_prefix        = DN_Str8AppendF(&scratch.arena, test_prefix, "%.*s", DN_Str8PrintFmt(padder));
      }

      // NOTE: Construct the test line
      DN_Str8 outcome_str8 = entry->failed ? DN_Str8Lit("FAILED") : DN_Str8Lit("OK");
      if (flags & DN_Str8FromTestCoreFlags_Colour) {
        if (entry->failed)
          outcome_str8 = DN_Str8FmtAnsiColourV3F32Rgb255Arena(DN_AnsiColourMode_Fg, bad_colour, &scratch.arena, "%.*s", DN_Str8PrintFmt(outcome_str8));
        else
          outcome_str8 = DN_Str8FmtAnsiColourV3F32Rgb255Arena(DN_AnsiColourMode_Fg, good_colour, &scratch.arena, "%.*s", DN_Str8PrintFmt(outcome_str8));
      }

      DN_F64 elapsed_ms = 0;
      #if DN_WITH_OS
      DN_Os_PerfCounterMs(entry->ts_begin, entry->ts_end);
      #endif
      DN_Str8BuilderAppendF(&builder, "%.*s %.*s (%.3fms)\n", DN_Str8PrintFmt(test_prefix), DN_Str8PrintFmt(outcome_str8), elapsed_ms);

      // NOTE: Output the test diagnostics, populated on failure
      if (entry->failed) {
        for (DN_ForItSize(row_it, DN_TestDiagnosticRow, entry->diagnostics, entry->diagnostics_count)) {
          DN_USize          row_count   = 1;
          DN_Str8TableFlags table_flags = DN_Str8TableFlags_None;
          if (row_it.index == 0) {
            row_count++; // Header
            table_flags |= DN_Str8TableFlags_HasHeader;
          }

          DN_USize col_count = 3; // Expression, Eval, Call site
          DN_USize row_index = 0;
          DN_Str8 *rows_str8 = DN_ArenaNewArrayZ(&scratch.arena, DN_Str8, row_count * col_count);
          if (row_it.index == 0) {
            rows_str8[row_index++] = DN_Str8Lit("Expr.");
            rows_str8[row_index++] = DN_Str8Lit("Eval.");
            rows_str8[row_index++] = DN_Str8Lit("Location");
          }

          DN_TestDiagnosticRow *row       = row_it.data;
          DN_Str8               file_name = DN_Str8FileNameFromPath(row->call_site.file);
          rows_str8[row_index++]          = row->expr;
          rows_str8[row_index++]          = row->invariant;
          rows_str8[row_index++]          = DN_Str8FmtArena(&scratch.arena, "%.*s:%u", DN_Str8PrintFmt(file_name), row->call_site.line);

          DN_Str8 table = DN_Str8Table(rows_str8, row_count, col_count, table_flags, &scratch.arena);
          table         = DN_Str8PadNewLinesArena(table, DN_Str8Lit("  "), &scratch.arena);
          DN_Str8BuilderAppendF(&builder, "  %.*s\n", DN_Str8PrintFmt(table));
          if (row->message.count) {
            DN_Str8 line_break = DN_Str8LineBreakArena(row->message, 100, DN_Str8Lit("\n  "), DN_Str8LineBreakMode_AtWord, &scratch.arena);
            DN_Str8BuilderAppendF(&builder, "  User Message: %.*s\n", DN_Str8PrintFmt(line_break));
          }
        }
        DN_Str8BuilderAppendF(&builder, "\n");
      }
    }

    DN_F64  elapsed_ms   = 0;
    #if DN_WITH_OS
    DN_Os_PerfCounterMs(group->ts_begin, group->ts_end);
    #endif
    DN_Str8 group_prefix = DN_Str8FmtArena(&scratch.arena, "%'zu/%'zu test%s", group_successes, group->entries_count, group_successes > 1 ? "s" :"");
    if (flags & DN_Str8FromTestCoreFlags_Colour) {
      if (group_failures == 0)
        group_prefix = DN_Str8FmtAnsiColourV3F32Rgb255Arena(DN_AnsiColourMode_Fg, good_colour, &scratch.arena, "%.*s", DN_Str8PrintFmt(group_prefix));
      else
        group_prefix = DN_Str8FmtAnsiColourV3F32Rgb255Arena(DN_AnsiColourMode_Fg, bad_colour, &scratch.arena, "%.*s", DN_Str8PrintFmt(group_prefix));
    }
    DN_Str8BuilderAppendF(&builder, "\n  %.*s passed in [%.*s] %.3fms (%zu failed)\n", DN_Str8PrintFmt(group_prefix), DN_Str8PrintFmt(group->name), elapsed_ms, group_failures);
  }

  DN_Str8 result = DN_Str8FromStr8BuilderArena(&builder, arena);
  return result;
}

DN_API DN_TestDiagnosticRow *DN_TestVerifySetupFmtV(DN_TestCore *test, DN_CallSite call_site, DN_Str8 expr, bool verify_failed, char const *fmt, va_list args)
{
  DN_AssertF(test->curr_group,             "Test group must be started before attempting to verify a test invariant");
  DN_AssertF(test->curr_group->curr_entry, "Test must be started before attempting to verify a test invariant in a group (%.*s)", DN_Str8PrintFmt(test->curr_group->name));
  DN_TestDiagnosticRow *result = NULL;
  if (verify_failed) {
    DN_TestGroup *group = test->curr_group;
    DN_TestEntry *entry = group->curr_entry;
    entry->failed = true;

    DN_PArrayPreparePool(entry->diagnostics, entry->diagnostics_count, &entry->diagnostics_max, &test->pool, 1);
    result            = DN_PArrayMakeZ(entry->diagnostics, &entry->diagnostics_count, entry->diagnostics_max);
    result->expr      = expr;
    result->call_site = call_site;
    result->message   = DN_Str8FmtVArena(test->arena, fmt, args);
  }
  return result;
}

DN_API void DN_TestVerifyExprF_(DN_TestCore *test, DN_CallSite call_site, DN_Str8 expr, bool expr_result, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_TestDiagnosticRow *row = DN_TestVerifySetupFmtV(test, call_site, expr, /*verify_failed=*/ !expr_result, fmt, args);
  va_end(args);
  if (row)
    row->invariant = DN_Str8FmtArena(test->arena, "%s (expected %s)", expr_result ? "true" : "false", expr_result ? "false" : "true");
}

DN_API void DN_TestVerifyF64Fmt(DN_TestCore *test, DN_CallSite call_site, DN_Str8 val_str8, DN_Str8 expect_str8, DN_F64 val, DN_F64 expect, DN_TestLogic logic, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  bool verify_failed     = false;
  DN_Str8 logic_str8     = DN_ZeroInit;
  DN_Str8 logic_inv_str8 = DN_ZeroInit;
  switch (logic) {
    case DN_TestLogic_GreaterThan:   logic_str8 = DN_Str8Lit(">");  logic_inv_str8 = DN_Str8Lit("<="); verify_failed = !(val >  expect); break;
    case DN_TestLogic_GreaterThanEq: logic_str8 = DN_Str8Lit(">="); logic_inv_str8 = DN_Str8Lit("<");  verify_failed = !(val >= expect); break;
    case DN_TestLogic_LessThan:      logic_str8 = DN_Str8Lit("<");  logic_inv_str8 = DN_Str8Lit(">="); verify_failed = !(val <  expect); break;
    case DN_TestLogic_LessThanEq:    logic_str8 = DN_Str8Lit("<="); logic_inv_str8 = DN_Str8Lit(">");  verify_failed = !(val <= expect); break;
    case DN_TestLogic_Eq:            logic_str8 = DN_Str8Lit("=="); logic_inv_str8 = DN_Str8Lit("!="); verify_failed = !(val == expect); break;
    case DN_TestLogic_NotEq:         logic_str8 = DN_Str8Lit("!="); logic_inv_str8 = DN_Str8Lit("=="); verify_failed = !(val != expect); break;
  }
  DN_TestDiagnosticRow *row = DN_TestVerifySetupFmtV(test, call_site, /*expr=*/ DN_Str8Lit(""), verify_failed, fmt, args);
  va_end(args);
  if (row) {
    row->expr      = DN_Str8FmtArena(test->arena, "%.*s %.*s %.*s",        DN_Str8PrintFmt(val_str8), DN_Str8PrintFmt(logic_str8),     DN_Str8PrintFmt(expect_str8));
    row->invariant = DN_Str8FmtArena(test->arena, "%f %.*s %f (expected)", val,                       DN_Str8PrintFmt(logic_inv_str8), expect);
  }
}

DN_API void DN_TestVerifyISizeF(DN_TestCore *test, DN_CallSite call_site, DN_Str8 val_str8, DN_Str8 expect_str8, DN_ISize val, DN_ISize expect, DN_TestLogic logic, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  bool verify_failed     = false;
  DN_Str8 logic_str8     = DN_ZeroInit;
  DN_Str8 logic_inv_str8 = DN_ZeroInit;
  switch (logic) {
    case DN_TestLogic_GreaterThan:   logic_str8 = DN_Str8Lit(">");  logic_inv_str8 = DN_Str8Lit("<="); verify_failed = !(val >  expect); break;
    case DN_TestLogic_GreaterThanEq: logic_str8 = DN_Str8Lit(">="); logic_inv_str8 = DN_Str8Lit("<"); verify_failed = !(val >= expect); break;
    case DN_TestLogic_LessThan:      logic_str8 = DN_Str8Lit("<");  logic_inv_str8 = DN_Str8Lit(">="); verify_failed = !(val <  expect); break;
    case DN_TestLogic_LessThanEq:    logic_str8 = DN_Str8Lit("<="); logic_inv_str8 = DN_Str8Lit(">"); verify_failed = !(val <= expect); break;
    case DN_TestLogic_Eq:            logic_str8 = DN_Str8Lit("=="); logic_inv_str8 = DN_Str8Lit("!="); verify_failed = !(val == expect); break;
    case DN_TestLogic_NotEq:         logic_str8 = DN_Str8Lit("!="); logic_inv_str8 = DN_Str8Lit("=="); verify_failed = !(val != expect); break;
  }
  DN_TestDiagnosticRow *row = DN_TestVerifySetupFmtV(test, call_site, /*expr=*/ DN_Str8Lit(""), verify_failed, fmt, args);
  va_end(args);
  if (row) {
    row->expr      = DN_Str8FmtArena(test->arena, "%.*s %.*s %.*s",            DN_Str8PrintFmt(val_str8), DN_Str8PrintFmt(logic_str8),     DN_Str8PrintFmt(expect_str8));
    DN_MSVC_WARNING_PUSH
    DN_MSVC_WARNING_DISABLE(6067) // _Param_(4) in call to 'DN_Str8FmtArena' must be the address of a string. Actual type: 'int'.
    DN_MSVC_WARNING_DISABLE(6328) // Size mismatch: '__int64' passed as _Param_(3) when 'unsigned int' is required in call to 'DN_Str8FmtArena'
    DN_MSVC_WARNING_DISABLE(6271) // Extra argument passed to 'DN_Str8FmtArena'.
    row->invariant = DN_Str8FmtArena(test->arena, "%'zd %.*s %'zd (expected)", val,                       DN_Str8PrintFmt(logic_inv_str8), expect);
    DN_MSVC_WARNING_POP
  }
}

DN_API void DN_TestVerifyUSizeF(DN_TestCore *test, DN_CallSite call_site, DN_Str8 val_str8, DN_Str8 expect_str8, DN_USize val, DN_USize expect, DN_TestLogic logic, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  bool verify_failed     = false;
  DN_Str8 logic_str8     = DN_ZeroInit;
  DN_Str8 logic_inv_str8 = DN_ZeroInit;
  switch (logic) {
    case DN_TestLogic_GreaterThan:   logic_str8 = DN_Str8Lit(">");  logic_inv_str8 = DN_Str8Lit("<="); verify_failed = !(val >  expect); break;
    case DN_TestLogic_GreaterThanEq: logic_str8 = DN_Str8Lit(">="); logic_inv_str8 = DN_Str8Lit("<"); verify_failed = !(val >= expect); break;
    case DN_TestLogic_LessThan:      logic_str8 = DN_Str8Lit("<");  logic_inv_str8 = DN_Str8Lit(">="); verify_failed = !(val <  expect); break;
    case DN_TestLogic_LessThanEq:    logic_str8 = DN_Str8Lit("<="); logic_inv_str8 = DN_Str8Lit(">"); verify_failed = !(val <= expect); break;
    case DN_TestLogic_Eq:            logic_str8 = DN_Str8Lit("=="); logic_inv_str8 = DN_Str8Lit("!="); verify_failed = !(val == expect); break;
    case DN_TestLogic_NotEq:         logic_str8 = DN_Str8Lit("!="); logic_inv_str8 = DN_Str8Lit("=="); verify_failed = !(val != expect); break;
  }
  DN_TestDiagnosticRow *row = DN_TestVerifySetupFmtV(test, call_site, /*expr=*/ DN_Str8Lit(""), verify_failed, fmt, args);
  va_end(args);
  if (row) {
    row->expr      = DN_Str8FmtArena(test->arena, "%.*s %.*s %.*s",            DN_Str8PrintFmt(val_str8), DN_Str8PrintFmt(logic_str8),     DN_Str8PrintFmt(expect_str8));
    DN_MSVC_WARNING_PUSH
    DN_MSVC_WARNING_DISABLE(6067) // _Param_(4) in call to 'DN_Str8FmtArena' must be the address of a string. Actual type: 'int'.
    DN_MSVC_WARNING_DISABLE(6328) // Size mismatch: '__int64' passed as _Param_(3) when 'unsigned int' is required in call to 'DN_Str8FmtArena'
    DN_MSVC_WARNING_DISABLE(6271) // Extra argument passed to 'DN_Str8FmtArena'.
    row->invariant = DN_Str8FmtArena(test->arena, "%'zu %.*s %'zu (expected)", val,                       DN_Str8PrintFmt(logic_inv_str8), expect);
    DN_MSVC_WARNING_POP
  }
}

DN_API void DN_TestVerifyStr8F(DN_TestCore *test, DN_CallSite call_site, DN_Str8 expr, DN_Str8 str8, DN_Str8 expect, bool expect_eq, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  bool verify_failed = false;
  if (expect_eq)
    verify_failed = !DN_Str8EqSensitive(str8, expect);
  else
    verify_failed = DN_Str8EqSensitive(str8, expect);

  DN_TestDiagnosticRow *row = DN_TestVerifySetupFmtV(test, call_site, expr, verify_failed, fmt, args);
  va_end(args);
  if (row) {
    if (expect_eq)
      row->invariant = DN_Str8FmtArena(test->arena, "\"%.*s\" != \"%.*s\"", DN_Str8PrintFmt(str8), DN_Str8PrintFmt(expect));
    else
      row->invariant = DN_Str8FmtArena(test->arena, "\"%.*s\" == \"%.*s\"", DN_Str8PrintFmt(str8), DN_Str8PrintFmt(expect));
  }
}

DN_API void DN_TestVerifyBytesF(DN_TestCore *test, DN_CallSite call_site, DN_Str8 expr, DN_Str8 bytes, DN_Str8 expect, bool expect_eq, char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  bool verify_failed = false;
  if (expect_eq)
    verify_failed = !DN_Str8EqSensitive(bytes, expect);
  else
    verify_failed = DN_Str8EqSensitive(bytes, expect);

  DN_TestDiagnosticRow *row = DN_TestVerifySetupFmtV(test, call_site, expr, verify_failed, fmt, args);
  va_end(args);
  if (row) {
    DN_Str8 bytes_hex  = DN_Str8HexFromStr8BytesArena(bytes, test->arena, DN_TrimLeadingZero_No);
    DN_Str8 expect_hex = DN_Str8HexFromStr8BytesArena(expect, test->arena, DN_TrimLeadingZero_No);
    if (expect_eq)
      row->invariant = DN_Str8FmtArena(test->arena, "\"%.*s\" != \"%.*s\"", DN_Str8PrintFmt(bytes_hex), DN_Str8PrintFmt(expect_hex));
    else
      row->invariant = DN_Str8FmtArena(test->arena, "\"%.*s\" == \"%.*s\"", DN_Str8PrintFmt(bytes_hex), DN_Str8PrintFmt(expect_hex));
  }
}

#if DN_WITH_TESTS
#if defined(DN_PLATFORM_WIN32) && defined(DN_COMPILER_MSVC) && defined(__cplusplus)
// NOTE: Taken from MSDN __cpuid example implementation
// https://learn.microsoft.com/en-us/cpp/intrinsics/cpuid-cpuidex?view=msvc-170
typedef struct DN_RefImplCPUReport DN_RefImplCPUReport;
struct DN_RefImplCPUReport {
  unsigned int    nIds_            = 0;
  unsigned int    nExIds_          = 0;
  char            vendor_[0x20]    = DN_ZeroInit;
  int             vendorSize_      = 0;
  char            brand_[0x40]     = DN_ZeroInit;
  int             brandSize_       = 0;
  bool            isIntel_         = false;
  bool            isAMD_           = false;
  DN_U32          f_1_ECX_         = 0;
  DN_U32          f_1_EDX_         = 0;
  DN_U32          f_7_EBX_         = 0;
  DN_U32          f_7_ECX_         = 0;
  DN_U32          f_81_ECX_        = 0;
  DN_U32          f_81_EDX_        = 0;
  int             data_[400][4]    = DN_ZeroInit;
  size_t          dataSize_        = 0;
  int             extdata_[400][4] = DN_ZeroInit;
  size_t          extdataSize_     = 0;

  bool SSE3(void)        const { return f_1_ECX_  &              (1 << 0); }
  bool PCLMULQDQ(void)   const { return f_1_ECX_  &              (1 << 1); }
  bool MONITOR(void)     const { return f_1_ECX_  &              (1 << 3); }
  bool SSSE3(void)       const { return f_1_ECX_  &              (1 << 9); }
  bool FMA(void)         const { return f_1_ECX_  &              (1 << 12); }
  bool CMPXCHG16B(void)  const { return f_1_ECX_  &              (1 << 13); }
  bool SSE41(void)       const { return f_1_ECX_  &              (1 << 19); }
  bool SSE42(void)       const { return f_1_ECX_  &              (1 << 20); }
  bool MOVBE(void)       const { return f_1_ECX_  &              (1 << 22); }
  bool POPCNT(void)      const { return f_1_ECX_  &              (1 << 23); }
  bool AES(void)         const { return f_1_ECX_  &              (1 << 25); }
  bool XSAVE(void)       const { return f_1_ECX_  &              (1 << 26); }
  bool OSXSAVE(void)     const { return f_1_ECX_  &              (1 << 27); }
  bool AVX(void)         const { return f_1_ECX_  &              (1 << 28); }
  bool F16C(void)        const { return f_1_ECX_  &              (1 << 29); }
  bool RDRAND(void)      const { return f_1_ECX_  &              (1 << 30); }

  bool MSR(void)         const { return f_1_EDX_  &              (1 << 5); }
  bool CX8(void)         const { return f_1_EDX_  &              (1 << 8); }
  bool SEP(void)         const { return f_1_EDX_  &              (1 << 11); }
  bool CMOV(void)        const { return f_1_EDX_  &              (1 << 15); }
  bool CLFSH(void)       const { return f_1_EDX_  &              (1 << 19); }
  bool MMX(void)         const { return f_1_EDX_  &              (1 << 23); }
  bool FXSR(void)        const { return f_1_EDX_  &              (1 << 24); }
  bool SSE(void)         const { return f_1_EDX_  &              (1 << 25); }
  bool SSE2(void)        const { return f_1_EDX_  &              (1 << 26); }

  bool FSGSBASE(void)    const { return f_7_EBX_  &              (1 << 0); }
  bool BMI1(void)        const { return f_7_EBX_  &              (1 << 3); }
  bool HLE(void)         const { return isIntel_  && f_7_EBX_ &  (1 << 4); }
  bool AVX2(void)        const { return f_7_EBX_  &              (1 << 5); }
  bool BMI2(void)        const { return f_7_EBX_  &              (1 << 8); }
  bool ERMS(void)        const { return f_7_EBX_  &              (1 << 9); }
  bool INVPCID(void)     const { return f_7_EBX_  &              (1 << 10); }
  bool RTM(void)         const { return isIntel_  && f_7_EBX_ &  (1 << 11); }
  bool AVX512F(void)     const { return f_7_EBX_  &              (1 << 16); }
  bool RDSEED(void)      const { return f_7_EBX_  &              (1 << 18); }
  bool ADX(void)         const { return f_7_EBX_  &              (1 << 19); }
  bool AVX512PF(void)    const { return f_7_EBX_  &              (1 << 26); }
  bool AVX512ER(void)    const { return f_7_EBX_  &              (1 << 27); }
  bool AVX512CD(void)    const { return f_7_EBX_  &              (1 << 28); }
  bool SHA(void)         const { return f_7_EBX_  &              (1 << 29); }

  bool PREFETCHWT1(void) const { return f_7_ECX_  &              (1 << 0); }

  bool LAHF(void)        const { return f_81_ECX_ &              (1 << 0); }
  bool LZCNT(void)       const { return isIntel_  && f_81_ECX_ & (1 << 5); }
  bool ABM(void)         const { return isAMD_    && f_81_ECX_ & (1 << 5); }
  bool SSE4a(void)       const { return isAMD_    && f_81_ECX_ & (1 << 6); }
  bool XOP(void)         const { return isAMD_    && f_81_ECX_ & (1 << 11); }
  bool TBM(void)         const { return isAMD_    && f_81_ECX_ & (1 << 21); }

  bool SYSCALL(void)     const { return isIntel_  && f_81_EDX_ & (1 << 11); }
  bool MMXEXT(void)      const { return isAMD_    && f_81_EDX_ & (1 << 22); }
  bool RDTscP(void)      const { return f_81_EDX_ &              (1 << 27); }
  bool _3DNOWEXT(void)   const { return isAMD_    && f_81_EDX_ & (1 << 30); }
  bool _3DNOW(void)      const { return isAMD_    && f_81_EDX_ & (1 << 31); }
};

static DN_RefImplCPUReport DN_RefImplCPUReport_Init()
{
  DN_RefImplCPUReport result = DN_ZeroInit;

  int cpui[4];

  __cpuid(cpui, 0);
  result.nIds_ = cpui[0];

  for (unsigned int i = 0; i <= result.nIds_; ++i) {
    __cpuidex(cpui, i, 0);
    memcpy(result.data_[result.dataSize_++], cpui, sizeof(cpui));
  }

  *DN_Cast(int *)(result.vendor_)     = result.data_[0][1];
  *DN_Cast(int *)(result.vendor_ + 4) = result.data_[0][3];
  *DN_Cast(int *)(result.vendor_ + 8) = result.data_[0][2];
  result.vendorSize_                           = (int)strlen(result.vendor_);

  if (strcmp(result.vendor_, "GenuineIntel") == 0)
    result.isIntel_ = true;
  else if (strcmp(result.vendor_, "AuthenticAMD") == 0)
    result.isAMD_ = true;

  if (result.nIds_ >= 1) {
    result.f_1_ECX_ = result.data_[1][2];
    result.f_1_EDX_ = result.data_[1][3];
  }

  if (result.nIds_ >= 7) {
    result.f_7_EBX_ = result.data_[7][1];
    result.f_7_ECX_ = result.data_[7][2];
  }

  __cpuid(cpui, 0x80000000);
  result.nExIds_ = cpui[0];

  for (unsigned int i = 0x80000000; i <= result.nExIds_; ++i) {
    __cpuidex(cpui, i, 0);
    memcpy(result.extdata_[result.extdataSize_++], cpui, sizeof(cpui));
  }

  if (result.nExIds_ >= 0x80000001) {
    result.f_81_ECX_ = result.extdata_[1][2];
    result.f_81_EDX_ = result.extdata_[1][3];
  }

  if (result.nExIds_ >= 0x80000004) {
    memcpy(result.brand_, result.extdata_[2], sizeof(cpui));
    memcpy(result.brand_ + 16, result.extdata_[3], sizeof(cpui));
    memcpy(result.brand_ + 32, result.extdata_[4], sizeof(cpui));
    result.brandSize_ = (int)strlen(result.brand_);
  }

  return result;
}
#endif // defined(DN_PLATFORM_WIN32) && defined(DN_COMPILER_MSVC)

DN_MSVC_WARNING_PUSH
DN_MSVC_WARNING_DISABLE(6262) // Function uses '23524' bytes of stack.  Consider moving some data to heap.
DN_API DN_TestCore DN_TestSuite(DN_Arena *arena_)
{
  DN_TestCore result = DN_TestInit(arena_);
  for (DN_TestGroupScopeF(&result, "Base64")) {
    struct DnBase64Case
    {
      char const *raw;
      char const *encoded;
    };
    DnBase64Case cases[] = {
        {"", ""},         {"f", "Zg=="},         {"fo", "Zm8="},        {"foo", "Zm9v"},
        {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"},
    };
    for (DN_USize index = 0; index < DN_ArrayCountU(cases); index++) {
      DnBase64Case const *test = &cases[index];

      for (DN_TestScopeF(&result, "[Base64] encode '%s'", test->raw)) {
        char      buf[64] = {};
        DN_Str8   raw     = DN_Str8FromCStr8(test->raw);
        DN_USize  len     = DN_Base64Encode(buf, sizeof(buf), raw);
        DN_Str8   got     = DN_Str8FromPtr(buf, len);
        DN_TestVerifyStr8Eq(&result, got, DN_Str8FromCStr8(test->encoded));
      }

      for (DN_TestScopeF(&result, "[Base64] decode '%s'", test->encoded)) {
        DN_U8    buf[64] = {};
        DN_Str8  enc     = DN_Str8FromCStr8(test->encoded);
        DN_USize len     = DN_Base64Decode(buf, sizeof(buf), enc);
        DN_Str8  got     = DN_Str8FromPtr(buf, len);
        DN_TestVerifyStr8Eq(&result, got, DN_Str8FromCStr8(test->raw));
      }
    }

    char const *invalid[] = {"Zg=", "Z=g=", "Zg===", "!!!!", "Zg==junk"};
    for (DN_USize index = 0; index < DN_ArrayCountU(invalid); index++) {
      for (DN_TestScopeF(&result, "[Base64] invalid '%s' rejected", invalid[index])) {
        DN_U8   buf[64] = {};
        DN_USize len    = DN_Base64Decode(buf, sizeof(buf), DN_Str8FromCStr8(invalid[index]));
        DN_TestVerifyExpr(&result, len == 0);
        DN_TestVerifyExpr(&result, DN_Base64DecodedSize(DN_Str8FromCStr8(invalid[index])) == 0);
      }
    }

    for (DN_TestScopeF(&result, "[Base64] binary round-trip")) {
      DN_U8    bytes[]   = {0x00, 0x01, 0xFE, 0xFF};
      DN_Str8  raw       = DN_Str8FromPtr(bytes, DN_ArrayCountU(bytes));
      char     enc[16]   = {};
      DN_USize enc_len   = DN_Base64Encode(enc, sizeof(enc), raw);
      DN_U8    dec[8]    = {};
      DN_USize dec_len   = DN_Base64Decode(dec, sizeof(dec), DN_Str8FromPtr(enc, enc_len));
      DN_TestVerifyExpr(&result, dec_len == DN_ArrayCountU(bytes));
      DN_TestVerifyExpr(&result, dec_len == DN_ArrayCountU(bytes) && DN_Memcmp(dec, bytes, dec_len) == 0);
    }

    for (DN_TestScopeF(&result, "[Base64] Hyperliquid compressed payload decodes")) {
      DN_Str8 payload = DN_Str8Lit("q1ZyCnFWsqpWyk0syg6oULJSsjQ3NTDQM1Wq1VFyDfFAkTI2MzXQMwJLVVRWWfmFuTiiyBuamOoZKdXWAgA=");
      DN_U8   buf[256] = {};
      DN_USize len     = DN_Base64Decode(buf, sizeof(buf), payload);
      DN_TestVerifyExpr(&result, len > 0);
      DN_TestVerifyExpr(&result, len == DN_Base64DecodedSize(payload));
    }
  }

  for (DN_TestGroupScopeF(&result, "Base")) {
    // NOTE: AgeStr8From
    {
      for (DN_TestScopeF(&result, "[AgeStr8FromMsU64] '1001' in seconds converts to '1s 1ms'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromMsU64(1001, DN_AgeFlags_Sec | DN_AgeFlags_Ms, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1s 1ms");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] '1500' converts to '1us 500ns'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1500, DN_AgeFlags_Sec | DN_AgeFlags_Ms | DN_AgeFlags_Us | DN_AgeFlags_Ns, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1\xC2\xB5s 500ns");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromUsU64] '1500' converts to '1ms 500us'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromUsU64(1500, DN_AgeFlags_Ms | DN_AgeFlags_Us, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1ms 500\xC2\xB5s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] '1000000001' converts to '1s 1ns'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1000000001, DN_AgeFlags_Sec | DN_AgeFlags_Us | DN_AgeFlags_Ns, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1s 1ns");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromUsU64] '1000001' converts to '1s 1us'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromUsU64(1000001, DN_AgeFlags_Sec | DN_AgeFlags_Ms | DN_AgeFlags_Us, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1s 1\xC2\xB5s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromMsU64] '1001' fractional converts to '1.001s'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromMsU64(1001, DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.001s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] '1500' fractional trims zeros")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1500, DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("0.0000015s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromUsU64] '1500000' fractional converts to '1.5s'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromUsU64(1500000, DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] fractional keeps one decimal")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(1, DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.0s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] fractional microseconds")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1500, DN_AgeFlags_Us | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5\xC2\xB5s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] fractional milliseconds after seconds")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1001500000, DN_AgeFlags_Sec | DN_AgeFlags_Ms | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1s 1.5ms");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] fractional minutes")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(90, DN_AgeFlags_Min | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5m");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] fractional applies to finest requested unit")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(90, DN_AgeFlags_Min | DN_AgeFlags_Sec | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1m 30.0s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] fractional hours")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(5400, DN_AgeFlags_Hr | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5h");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] fractional hours round")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(5430, DN_AgeFlags_Hr | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.508h");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] fractional exact hour keeps one decimal")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(3600, DN_AgeFlags_Hr | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.0h");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] fractional weeks")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(DN_SecFromDays(8), DN_AgeFlags_Week | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.143w");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] fractional years")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(DN_SecFromYears(1), DN_AgeFlags_Year | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.0y");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] nanoseconds are never fractional")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(999, DN_AgeFlags_Ns | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("999ns");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] All fractional ends with integer nanoseconds")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1, DN_AgeFlags_All | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1ns");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] fractional microseconds Ascii")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1500, DN_AgeFlags_Us | DN_AgeFlags_Fractional | DN_AgeFlags_Ascii, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5us");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] Auto zero converts to '0ns'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(0, DN_AgeFlags_Auto, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("0ns");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] Auto '999' converts to '999ns'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(999, DN_AgeFlags_Auto, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("999ns");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] Auto '1000' converts to '1.0us'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1000, DN_AgeFlags_Auto, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.0\xC2\xB5s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] Auto '1500' converts to '1.5us'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1500, DN_AgeFlags_Auto, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5\xC2\xB5s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] Auto Ascii")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1500, DN_AgeFlags_Auto | DN_AgeFlags_Ascii, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5us");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromUsU64] Auto '1500' converts to '1.5ms'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromUsU64(1500, DN_AgeFlags_Auto, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5ms");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromMsU64] Auto '1500' converts to '1.5s'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromMsU64(1500, DN_AgeFlags_Auto, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] Auto '90' converts to '1.5m'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(90, DN_AgeFlags_Auto, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5m");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] Auto '59' keeps seconds")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(59, DN_AgeFlags_Auto, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("59.0s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] Auto '5400' converts to '1.5h'")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(5400, DN_AgeFlags_Auto, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5h");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] Auto '8 days' converts to weeks")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(DN_SecFromDays(8), DN_AgeFlags_Auto, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.143w");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] Auto '1 year' converts to years")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(DN_SecFromYears(1), DN_AgeFlags_Auto, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.0y");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] Auto ignores Fractional flag")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(90, DN_AgeFlags_Auto | DN_AgeFlags_Fractional, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1.5m");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromUsU64] defaults to UTF-8 micro suffix")) {
        DN_Str8x128 str8   = DN_AgeStr8FromUsU64(1, DN_AgeFlags_Us, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1\xC2\xB5s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromUsU64] Ascii forces 'us' suffix")) {
        DN_Str8x128 str8   = DN_AgeStr8FromUsU64(1, DN_AgeFlags_Us | DN_AgeFlags_Ascii, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1us");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] All includes nanoseconds")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1, DN_AgeFlags_All, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("1ns");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] zero uses finest requested suffix")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(0, DN_AgeFlags_All, DN_AGE_STR8_AUTO_PRECISION);
        DN_Str8     expect = DN_Str8Lit("0ns");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromMsU64] precision truncates fractional seconds")) {
        DN_Str8x128 str8   = DN_AgeStr8FromMsU64(1234, DN_AgeFlags_Fractional, 2);
        DN_Str8     expect = DN_Str8Lit("1.23s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromMsU64] precision larger than default clamps")) {
        DN_Str8x128 str8   = DN_AgeStr8FromMsU64(1234, DN_AgeFlags_Fractional, 9);
        DN_Str8     expect = DN_Str8Lit("1.234s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] precision truncates nanoseconds")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1234567890, DN_AgeFlags_Fractional, 3);
        DN_Str8     expect = DN_Str8Lit("1.234s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] precision truncates fractional microseconds")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1234, DN_AgeFlags_Us | DN_AgeFlags_Fractional, 2);
        DN_Str8     expect = DN_Str8Lit("1.23\xC2\xB5s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromSecU64] precision truncates fractional hours")) {
        DN_Str8x128 str8   = DN_AgeStr8FromSecU64(5430, DN_AgeFlags_Hr | DN_AgeFlags_Fractional, 2);
        DN_Str8     expect = DN_Str8Lit("1.5h");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] Auto precision truncates fraction")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(1234567890, DN_AgeFlags_Auto, 3);
        DN_Str8     expect = DN_Str8Lit("1.234s");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromNsU64] precision ignored for nanoseconds")) {
        DN_Str8x128 str8   = DN_AgeStr8FromNsU64(999, DN_AgeFlags_Ns | DN_AgeFlags_Fractional, 3);
        DN_Str8     expect = DN_Str8Lit("999ns");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }

      for (DN_TestScopeF(&result, "[AgeStr8FromMsU64] precision ignored without fractional")) {
        DN_Str8x128 str8   = DN_AgeStr8FromMsU64(1001, DN_AgeFlags_Sec | DN_AgeFlags_Ms, 1);
        DN_Str8     expect = DN_Str8Lit("1s 1ms");
        DN_TestVerifyStr8Eq(&result, DN_Str8FromStruct(&str8), expect);
      }
    }

    // NOTE: TicketMutex
    {
      for (DN_TestScopeF(&result, "[TicketMutex] Start and stop")) {
        DN_TicketMutex mutex = DN_ZeroInit;
        DN_TicketMutexBegin(&mutex);
        DN_TicketMutexEnd(&mutex);
        DN_TestVerifyUSizeEq(&result, mutex.ticket, mutex.serving);
      }

      for (DN_TestScopeF(&result, "[TicketMutex] Start and stop w/ advanced API")) {
        DN_TicketMutex mutex = DN_ZeroInit;
        DN_UInt ticket_a     = DN_TicketMutexMakeTicket(&mutex);
        DN_UInt ticket_b     = DN_TicketMutexMakeTicket(&mutex);
        DN_TestVerifyExpr(&result, DN_Cast(bool) DN_TicketMutexCanLock(&mutex, ticket_b) == false);
        DN_TestVerifyExpr(&result, DN_Cast(bool) DN_TicketMutexCanLock(&mutex, ticket_a) == true);

        DN_TicketMutexBeginTicket(&mutex, ticket_a);
        DN_TicketMutexEnd(&mutex);
        DN_TicketMutexBeginTicket(&mutex, ticket_b);
        DN_TicketMutexEnd(&mutex);

        DN_TestVerifyUSizeEq(&result, mutex.ticket, mutex.serving);
        DN_TestVerifyUSizeEq(&result, mutex.ticket, ticket_b + 1);
      }
    }

    // NOTE: QSort
    {
      for (DN_TestScopeF(&result, "[QSort] Str8 Lexicographic Ascending")) {
        DN_Str8 list[] = {
            DN_Str8Lit("z_last"),
            DN_Str8Lit("m_middle"),
            DN_Str8Lit("a_first"),
            DN_Str8Lit("version-1.2.10"),
            DN_Str8Lit("version-1.2.2"),
            DN_Str8Lit("version-1.10.0"),
        };

        DN_QSortStr8LexicographicAsc(list, DN_ArrayCountU(list), DN_Str8EqCase_Insensitive);

        DN_USize list_index = 0;
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("a_first"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("m_middle"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("version-1.10.0"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("version-1.2.10"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("version-1.2.2"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("z_last"));
      }

      for (DN_TestScopeF(&result, "[QSort] Str8 Natural")) {
        DN_Str8 list[] = {
            DN_Str8Lit("item10"),
            DN_Str8Lit("item2"),
            DN_Str8Lit("item1"),
            DN_Str8Lit("item20"),
            DN_Str8Lit("item12"),
            DN_Str8Lit("Afile"),
            DN_Str8Lit("file2"),
            DN_Str8Lit("file10"),
            DN_Str8Lit("file1"),
            DN_Str8Lit("z_last"),
            DN_Str8Lit("m_middle"),
            DN_Str8Lit("a_first"),
            DN_Str8Lit("version-1.2.10"),
            DN_Str8Lit("version-1.2.2"),
            DN_Str8Lit("version-1.10.0"),
        };

        DN_QSortStr8NaturalAsc(list, DN_ArrayCountU(list), DN_Str8EqCase_Sensitive);

        DN_USize list_index = 0;
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("Afile"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("a_first"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("file1"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("file2"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("file10"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("item1"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("item2"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("item10"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("item12"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("item20"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("m_middle"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("version-1.2.2"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("version-1.2.10"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("version-1.10.0"));
        DN_TestVerifyStr8Eq(&result, list[list_index++], DN_Str8Lit("z_last"));
      }
    }

    // NOTE: CPUID
    #if defined(DN_PLATFORM_WIN32) && defined(DN_COMPILER_MSVC) && defined(__cplusplus)
    {
      for (DN_TestScopeF(&result, "[CPU] Query CPUID")) {
        DN_RefImplCPUReport ref_cpu_report = DN_RefImplCPUReport_Init();
        DN_CpuReport        cpu_report     = DN_CpuGetReport();

        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_3DNow) == ref_cpu_report._3DNOW());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_3DNowExt) == ref_cpu_report._3DNOWEXT());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_ABM) == ref_cpu_report.ABM());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_AES) == ref_cpu_report.AES());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_AVX) == ref_cpu_report.AVX());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_AVX2) == ref_cpu_report.AVX2());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_AVX512CD) == ref_cpu_report.AVX512CD());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_AVX512ER) == ref_cpu_report.AVX512ER());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_AVX512F) == ref_cpu_report.AVX512F());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_AVX512PF) == ref_cpu_report.AVX512PF());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_CMPXCHG16B) == ref_cpu_report.CMPXCHG16B());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_F16C) == ref_cpu_report.F16C());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_FMA) == ref_cpu_report.FMA());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_MMX) == ref_cpu_report.MMX());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_MmxExt) == ref_cpu_report.MMXEXT());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_MONITOR) == ref_cpu_report.MONITOR());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_MOVBE) == ref_cpu_report.MOVBE());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_PCLMULQDQ) == ref_cpu_report.PCLMULQDQ());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_POPCNT) == ref_cpu_report.POPCNT());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_RDRAND) == ref_cpu_report.RDRAND());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_RDSEED) == ref_cpu_report.RDSEED());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_RDTscP) == ref_cpu_report.RDTscP());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_SHA) == ref_cpu_report.SHA());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_SSE) == ref_cpu_report.SSE());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_SSE2) == ref_cpu_report.SSE2());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_SSE3) == ref_cpu_report.SSE3());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_SSE41) == ref_cpu_report.SSE41());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_SSE42) == ref_cpu_report.SSE42());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_SSE4A) == ref_cpu_report.SSE4a());
        DN_TestVerifyExpr(&result, DN_CpuHasFeature(&cpu_report, DN_CpuFeature_SSSE3) == ref_cpu_report.SSSE3());
      }
    }
    #endif // defined(DN_PLATFORM_WIN32) && defined(DN_COMPILER_MSVC)

    // NOTE: FmtAppendTruncate
    {
      for (DN_TestScopeF(&result, "[Fmt] FmtAppendTruncate truncates with 3 dots")) {
        char               buf[8]   = DN_ZeroInit;
        DN_USize           buf_size = 0;
        DN_FmtAppendResult buf_str8 = DN_FmtAppendTruncate(buf, &buf_size, sizeof(buf), DN_Str8Lit("..."), "This string is longer than %d characters", DN_Cast(int)(sizeof(buf) - 1));
        DN_Str8            expect   = DN_Str8Lit("This...");
        DN_TestVerifyExpr(&result, buf_str8.truncated);
        DN_TestVerifyStr8EqF(&result, buf_str8.str8, expect, "buf_str8=%.*s, expect=%.*s", DN_Str8PrintFmt(buf_str8.str8), DN_Str8PrintFmt(expect));
      }
    }

    // NOTE: Atomics
    {
      DN_MSVC_WARNING_PUSH
      DN_MSVC_WARNING_DISABLE(28113)
      DN_MSVC_WARNING_DISABLE(28112)
      {
        for (DN_TestScopeF(&result, "[Atomics] AtomicAddU32")) {
          DN_U32 val = 0;
          DN_AtomicAddU32(&val, 1);
          DN_TestVerifyUSizeEq(&result, val, 1);
        }

        for (DN_TestScopeF(&result, "[Atomics] AtomicAddU64")) {
          uint64_t val = 0;
          DN_AtomicAddU64(&val, 1);
          DN_TestVerifyExprF(&result, val == 1, "val: %" PRIu64, val);
        }

        for (DN_TestScopeF(&result, "[Atomics] AtomicSubU32")) {
          DN_U32 val = 1;
          DN_AtomicSubU32(&val, 1);
          DN_TestVerifyUSizeEq(&result, val, 0);
        }

        for (DN_TestScopeF(&result, "[Atomics] AtomicSubU64")) {
          uint64_t val = 1;
          DN_AtomicSubU64(&val, 1);
          DN_TestVerifyExprF(&result, val == 0, "val: %" PRIu64, val);
        }

        for (DN_TestScopeF(&result, "[Atomics] AtomicSetValue32")) {
          DN_U32 a = 0;
          DN_U32 b = 111;
          DN_AtomicSetValue32(&a, b);
          DN_TestVerifyUSizeEq(&result, a, b);
        }

        for (DN_TestScopeF(&result, "[Atomics] AtomicSetValue64")) {
          int64_t a = 0;
          int64_t b = 111;
          DN_AtomicSetValue64(DN_Cast(uint64_t *) & a, b);
          DN_TestVerifyExprF(&result, a == b, "a: %" PRId64 ", b: %" PRId64, a, b);
        }

        for (DN_TestScopeF(&result, "[Intrinsics] CPUGetTsc compile check")) {
          DN_CpuTscNow();
        }

        for (DN_TestScopeF(&result, "[Intrinsics] CompilerReadBarrierAndCPUReadFence compile check")) {
          DN_CompilerReadBarrierAndCPUReadFence;
        }

        for (DN_TestScopeF(&result, "[Intrinsics] CompilerWriteBarrierAndCPUWriteFence compile check")) {
          DN_CompilerWriteBarrierAndCPUWriteFence;
        }
      }
      DN_MSVC_WARNING_POP
    }

    // NOTE: Arena
    {
      for (DN_TestScopeF(&result, "[Arena] Reused memory is zeroed out")) {
        uint8_t    alignment  = 1;
        DN_USize   alloc_size = DN_Kilobytes(128);
        DN_MemList* mem       = DN_MemListFromHeap(0, 0, DN_MemListFlags_Nil, DN_Os_HeapInitVirtual(), "Reused memory");
        DN_Arena    arena     = DN_ArenaFromMemList(mem);

        uintptr_t first_ptr_address = 0;
        {
          DN_U64 mem_p      = DN_MemListPos(arena.mem);
          void  *ptr        = DN_ArenaAlloc(&arena, alloc_size, alignment, DN_ZMem_Yes);
          first_ptr_address = DN_Cast(uintptr_t) ptr;
          DN_Memset(ptr, 'z', alloc_size);
          DN_MemListPopTo(arena.mem, mem_p);
        }

        char *ptr = DN_Cast(char *) DN_ArenaAlloc(&arena, alloc_size, alignment, DN_ZMem_Yes);

        DN_TestVerifyUSizeEq(&result, first_ptr_address, DN_Cast(uintptr_t) ptr);

        for (DN_USize i = 0; i < alloc_size; i++)
          DN_TestVerifyExpr(&result, ptr[i] == 0);
        DN_MemListDeinit(mem);
      }

      for (DN_TestScopeF(&result, "[Arena] Grows naturally, 1mb + 4mb")) {
        DN_MemList* mem   = DN_MemListFromHeap(DN_Megabytes(2), DN_Megabytes(2), DN_MemListFlags_Nil, DN_Os_HeapInitVirtual(), "Grows naturally");
        DN_Arena    arena = DN_ArenaFromMemList(mem);

        char *ptr_1mb = DN_ArenaNewArray(&arena, char, DN_Megabytes(1), DN_ZMem_Yes);
        char *ptr_4mb = DN_ArenaNewArray(&arena, char, DN_Megabytes(4), DN_ZMem_Yes);
        DN_TestVerifyExpr(&result, ptr_1mb != NULL);
        DN_TestVerifyExpr(&result, ptr_4mb != NULL);

        DN_MemBlock const *block_4mb_begin = arena.mem->curr;
        char const        *block_4mb_end   = DN_Cast(char *) block_4mb_begin + block_4mb_begin->reserve;

        DN_MemBlock const *block_1mb_begin = block_4mb_begin->prev;
        DN_TestVerifyExprF(&result, block_1mb_begin != NULL, "New block should have been allocated");
        char const *block_1mb_end = DN_Cast(char *) block_1mb_begin + block_1mb_begin->reserve;

        DN_TestVerifyExprF(&result, block_1mb_begin != block_4mb_begin, "New block should have been allocated and linked");
        DN_TestVerifyExprF(&result, ptr_1mb >= DN_Cast(char *) block_1mb_begin && ptr_1mb <= block_1mb_end, "Pointer was not allocated from correct memory block");
        DN_TestVerifyExprF(&result, ptr_4mb >= DN_Cast(char *) block_4mb_begin && ptr_4mb <= block_4mb_end, "Pointer was not allocated from correct memory block");
        DN_MemListDeinit(mem);
      }

      for (DN_TestScopeF(&result, "[Arena] Grows naturally, 1mb, temp memory 4mb")) {
        DN_MemList* mem   = DN_MemListFromHeap(DN_Megabytes(2), DN_Megabytes(2), DN_MemListFlags_Nil, DN_Os_HeapInitVirtual(), "Grows naturally");
        DN_Arena    arena = DN_ArenaFromMemList(mem);

        char *ptr_1mb = DN_Cast(char *) DN_ArenaAlloc(&arena, DN_Megabytes(1), 1, DN_ZMem_Yes);
        DN_TestVerifyExpr(&result, ptr_1mb != NULL);

        DN_Arena temp = DN_ArenaTempBeginFromArena(&arena);
        {
          char *ptr_4mb = DN_ArenaNewArray(&temp, char, DN_Megabytes(4), DN_ZMem_Yes);
          DN_TestVerifyExpr(&result, ptr_4mb != NULL);

          DN_MemBlock const *block_4mb_begin = arena.mem->curr;
          char const        *block_4mb_end   = DN_Cast(char *) block_4mb_begin + block_4mb_begin->reserve;

          DN_MemBlock const *block_1mb_begin = block_4mb_begin->prev;
          char const        *block_1mb_end   = DN_Cast(char *) block_1mb_begin + block_1mb_begin->reserve;

          DN_TestVerifyExprF(&result, block_1mb_begin != block_4mb_begin, "New block should have been allocated and linked");
          DN_TestVerifyExprF(&result, ptr_1mb >= DN_Cast(char *) block_1mb_begin && ptr_1mb <= block_1mb_end, "Pointer was not allocated from correct memory block");
          DN_TestVerifyExprF(&result, ptr_4mb >= DN_Cast(char *) block_4mb_begin && ptr_4mb <= block_4mb_end, "Pointer was not allocated from correct memory block");
        }
        DN_ArenaTempEnd(&temp, DN_ArenaReset_Yes);
        DN_TestVerifyExpr(&result, arena.mem->curr->prev == NULL);
        DN_TestVerifyExprF(&result,
                           arena.mem->curr->reserve >= DN_Megabytes(1),
                           "size=%" PRIu64 "MiB (%" PRIu64 "B), expect=%" PRIu64 "B",
                           (arena.mem->curr->reserve / 1024 / 1024),
                           arena.mem->curr->reserve,
                           DN_Megabytes(1));
        DN_MemListDeinit(mem);
      }
    }

    // NOTE: Hex/Bytes
    {
      DN_TcScratch scratch = DN_TcScratchBeginArena(&arena_, 1);

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert 0x123")) {
        uint64_t val = DN_U64FromHexStr8Unsafe(DN_Str8Lit("0x123"));
        DN_TestVerifyExprF(&result, val == 0x123, "val: %" PRIu64, val);
      }

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert 0xFFFF")) {
        uint64_t val = DN_U64FromHexStr8Unsafe(DN_Str8Lit("0xFFFF"));
        DN_TestVerifyExprF(&result, val == 0xFFFF, "val: %" PRIu64, val);
      }

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert FFFF")) {
        uint64_t val = DN_U64FromHexStr8Unsafe(DN_Str8Lit("FFFF"));
        DN_TestVerifyExprF(&result, val == 0xFFFF, "val: %" PRIu64, val);
      }

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert abCD")) {
        uint64_t val = DN_U64FromHexStr8Unsafe(DN_Str8Lit("abCD"));
        DN_TestVerifyExprF(&result, val == 0xabCD, "val: %" PRIu64, val);
      }

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert 0xabCD")) {
        uint64_t val = DN_U64FromHexStr8Unsafe(DN_Str8Lit("0xabCD"));
        DN_TestVerifyExprF(&result, val == 0xabCD, "val: %" PRIu64, val);
      }

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert 0x")) {
        uint64_t val = DN_U64FromHexStr8Unsafe(DN_Str8Lit("0x"));
        DN_TestVerifyExprF(&result, val == 0x0, "val: %" PRIu64, val);
      }

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert 0X")) {
        uint64_t val = DN_U64FromHexStr8Unsafe(DN_Str8Lit("0X"));
        DN_TestVerifyExprF(&result, val == 0x0, "val: %" PRIu64, val);
      }

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert 3")) {
        uint64_t val = DN_U64FromHexStr8Unsafe(DN_Str8Lit("3"));
        DN_TestVerifyExprF(&result, val == 3, "val: %" PRIu64, val);
      }

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert f")) {
        DN_U64FromResult res = DN_U64FromHexStr8(DN_Str8Lit("f"));
        DN_TestVerifyExpr(&result, res.success);
        DN_TestVerifyExpr(&result, res.value == 0xf);
      }

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert g")) {
        DN_U64FromResult res = DN_U64FromHexStr8(DN_Str8Lit("g"));
        DN_TestVerifyExpr(&result, !res.success);
      }

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert -0x3")) {
        DN_U64FromResult res = DN_U64FromHexStr8(DN_Str8Lit("-0x3"));
        DN_TestVerifyExpr(&result, !res.success);
      }

      DN_U32 number = 0xd095f6;
      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert %x to string", number)) {
        DN_Str8 number_hex = DN_Str8HexFromPtrBytesArena(&number, sizeof(number), &scratch.arena, DN_TrimLeadingZero_No);
        DN_TestVerifyStr8EqF(&result, number_hex, DN_Str8Lit("f695d000"), "number_hex=%.*s", DN_Str8PrintFmt(number_hex));
      }

      number = 0xf6ed00;
      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert %x to string", number)) {
        DN_Str8 number_hex = DN_Str8HexFromPtrBytesArena(&number, sizeof(number), &scratch.arena, DN_TrimLeadingZero_No);
        DN_TestVerifyStr8EqF(&result, number_hex, DN_Str8Lit("00edf600"), "number_hex=%.*s", DN_Str8PrintFmt(number_hex));
      }

      DN_Str8 hex = DN_Str8Lit("0xf6ed00");
      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert %.*s to bytes", DN_Str8PrintFmt(hex))) {
        DN_Str8 bytes = DN_Str8BytesFromStr8HexArena(hex, &scratch.arena);
        DN_TestVerifyStr8EqF(&result,
                             bytes,
                             DN_Str8Lit("\xf6\xed\x00"),
                             "number_hex=%.*s",
                             DN_Str8PrintFmt(DN_Str8HexFromPtrBytesArena(bytes.data, bytes.count, &scratch.arena, DN_TrimLeadingZero_No)));
      }

      for (DN_TestScopeF(&result, "[Hex/Bytes] Convert empty bytes to string")) {
        DN_Str8 bytes  = DN_Str8Lit("");
        DN_Str8 as_hex = DN_Str8HexFromPtrBytesArena(bytes.data, bytes.count, &scratch.arena, DN_TrimLeadingZero_No);
        DN_TestVerifyStr8EqF(&result, as_hex, DN_Str8Lit(""), "as_hex=%.*s", DN_Str8PrintFmt(as_hex));
      }
      DN_TcScratchEnd(&scratch);
    }

    // NOTE: BSearch
    {
      for (DN_TestScopeF(&result, "[BSearch] Search array of 1 item")) {
        DN_U32           array[] = {1};
        DN_BSearchResult search  = DN_ZeroInit;

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 0U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 1U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 2U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 1);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 0U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 1U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 2U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 1);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 0U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 1U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 1);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 2U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 1);
      }

      for (DN_TestScopeF(&result, "[BSearch] Search array of 3 items")) {
        DN_U32              array[] = {1, 2, 3};
        DN_BSearchResult search  = DN_ZeroInit;

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 0U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 1U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 2U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 1);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 3U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 2);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 4U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 3);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 0U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 1U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 2U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 1);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 3U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 2);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 4U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 3);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 0U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 1U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 1);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 2U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 2);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 3U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 3);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 4U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 3);
      }

      for (DN_TestScopeF(&result, "[BSearch] Search array with duplicate items")) {
        DN_U32              array[] = {1, 1, 2, 2, 3};
        DN_BSearchResult search  = DN_ZeroInit;

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 0U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 1U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 2U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 2);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 3U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 4);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 4U, DN_BSearchType_Match);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 5);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 0U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 1U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 2U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 2);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 3U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 4);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 4U, DN_BSearchType_LowerBound);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 5);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 0U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 0);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 1U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 2);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 2U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 4);

        search = DN_BSearchU32(array, DN_ArrayCountU(array), 3U, DN_BSearchType_UpperBound);
        DN_TestVerifyExpr(&result, !search.found);
        DN_TestVerifyUSizeEq(&result, search.index, 5);
      }
    }

    // NOTE: IArray
    {
      for (DN_TestScopeF(&result, "[IArray] Make item")) {
        struct CustomArray {
          int     *data;
          DN_USize count;
          DN_USize max;
        };

        int         array_buffer[16];
        struct CustomArray array = DN_ZeroInit;
        array.data        = array_buffer;
        array.max         = DN_ArrayCountU(array_buffer);

        int *item = DN_IArrayMake(&array, DN_ZMem_Yes);
        DN_TestVerifyExpr(&result, item != NULL);
        DN_TestVerifyUSizeEq(&result, array.count, 1);
      }
    }

    // NOTE: Array
    {
      for (DN_TestScopeF(&result, "[Array] Positive count, middle of array, stable erase")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 3, 2, DN_ArrayErase_Stable);
        int                 expected[] = {0, 1, 2, 5, 6, 7, 8, 9};
        DN_TestVerifyUSizeEq(&result, erase, 2);
        DN_TestVerifyUSizeEq(&result, size, 8);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Negative count, middle of array, stable erase")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 5, -3, DN_ArrayErase_Stable);
        int                 expected[] = {0, 1, 5, 6, 7, 8, 9};
        DN_TestVerifyUSizeEq(&result, erase, 3);
        DN_TestVerifyUSizeEq(&result, size, 7);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] count = -1, stable erase")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 5, -1, DN_ArrayErase_Stable);
        int                 expected[] = {0, 1, 2, 3, 5, 6, 7, 8, 9};
        DN_TestVerifyUSizeEq(&result, erase, 1);
        DN_TestVerifyUSizeEq(&result, size, 9);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Positive count, unstable erase")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 3, 2, DN_ArrayErase_Unstable);
        int                 expected[] = {0, 1, 2, 8, 9, 5, 6, 7};
        DN_TestVerifyUSizeEq(&result, erase, 2);
        DN_TestVerifyUSizeEq(&result, size, 8);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Negative count, unstable erase")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 5, -3, DN_ArrayErase_Unstable);
        int                 expected[] = {0, 1, 7, 8, 9, 5, 6};
        DN_TestVerifyUSizeEq(&result, erase, 3);
        DN_TestVerifyUSizeEq(&result, size, 7);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Edge case - begin_index at start, negative count")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 0, -2, DN_ArrayErase_Stable);
        int                 expected[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_TestVerifyUSizeEq(&result, erase, 0);
        DN_TestVerifyUSizeEq(&result, size, 10);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Edge case - begin_index at end, positive count")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 9, 2, DN_ArrayErase_Stable);
        int                 expected[] = {0, 1, 2, 3, 4, 5, 6, 7, 8};
        DN_TestVerifyUSizeEq(&result, erase, 1);
        DN_TestVerifyUSizeEq(&result, size, 9);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Invalid input - count = 0")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 5, 0, DN_ArrayErase_Stable);
        int                 expected[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_TestVerifyUSizeEq(&result, erase, 0);
        DN_TestVerifyUSizeEq(&result, size, 10);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Invalid input - null data")) {
        DN_USize            size  = 10;
        DN_USize            erase = DN_ArrayEraseRange(NULL, &size, sizeof(int), 5, 2, DN_ArrayErase_Stable);
        DN_TestVerifyUSizeEq(&result, erase, 0);
        DN_TestVerifyUSizeEq(&result, size, 10);
      }

      for (DN_TestScopeF(&result, "[Array] Invalid input - null size")) {
        int                 arr[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            erase = DN_ArrayEraseRange(arr, NULL, sizeof(arr[0]), 5, 2, DN_ArrayErase_Stable);
        DN_TestVerifyUSizeEq(&result, erase, 0);
      }

      for (DN_TestScopeF(&result, "[Array] Invalid input - empty array")) {
        int                 arr[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size  = 0;
        DN_USize            erase = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 5, 2, DN_ArrayErase_Stable);
        DN_TestVerifyUSizeEq(&result, erase, 0);
        DN_TestVerifyUSizeEq(&result, size, 0);
      }

      for (DN_TestScopeF(&result, "[Array] Out-of-bounds begin_index")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 15, 2, DN_ArrayErase_Stable);
        int                 expected[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_TestVerifyUSizeEq(&result, erase, 0);
        DN_TestVerifyUSizeEq(&result, size, 10);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Stable erase second-to-last element")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 8, 1, DN_ArrayErase_Stable);
        int                 expected[] = {0, 1, 2, 3, 4, 5, 6, 7, 9};
        DN_TestVerifyUSizeEq(&result, erase, 1);
        DN_TestVerifyUSizeEq(&result, size, 9);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Stable erase first element")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 0, 1, DN_ArrayErase_Stable);
        int                 expected[] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_TestVerifyUSizeEq(&result, erase, 1);
        DN_TestVerifyUSizeEq(&result, size, 9);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Caller loop erases evens and visits every odd")) {
        int      arr[]  = {0, 1, 2, 3, 4};
        DN_USize size   = 5;
        DN_USize visits = 0;
        for (DN_USize index = 0; index < size; index++) {
          if (arr[index] % 2 == 0) {
            DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), index, 1, DN_ArrayErase_Stable);
            index--;
            continue;
          }
          visits++;
        }
        int expected[] = {1, 3};
        DN_TestVerifyUSizeEq(&result, visits, 2);
        DN_TestVerifyUSizeEq(&result, size, 2);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Negative count erases to start")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 3, -3, DN_ArrayErase_Stable);
        int                 expected[] = {3, 4, 5, 6, 7, 8, 9};
        DN_TestVerifyUSizeEq(&result, erase, 3);
        DN_TestVerifyUSizeEq(&result, size, 7);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Unstable erase overlapping tail")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 6, 3, DN_ArrayErase_Unstable);
        int                 expected[] = {0, 1, 2, 3, 4, 5, 9};
        DN_TestVerifyUSizeEq(&result, erase, 3);
        DN_TestVerifyUSizeEq(&result, size, 7);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Positive count clamps at end")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 8, DN_ISIZE_MAX, DN_ArrayErase_Stable);
        int                 expected[] = {0, 1, 2, 3, 4, 5, 6, 7};
        DN_TestVerifyUSizeEq(&result, erase, 2);
        DN_TestVerifyUSizeEq(&result, size, 8);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Negative count handles DN_ISIZE_MIN")) {
        int                 arr[]      = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize            size       = 10;
        DN_USize            erase      = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 5, DN_ISIZE_MIN, DN_ArrayErase_Stable);
        int                 expected[] = {5, 6, 7, 8, 9};
        DN_TestVerifyUSizeEq(&result, erase, 5);
        DN_TestVerifyUSizeEq(&result, size, 5);
        DN_TestVerifyExpr(&result, DN_Memcmp(arr, expected, size * sizeof(arr[0])) == 0);
      }

      for (DN_TestScopeF(&result, "[Array] Positive count erases whole array from start")) {
        int      arr[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        DN_USize size  = 10;
        DN_USize erase = DN_ArrayEraseRange(arr, &size, sizeof(arr[0]), 0, DN_ISIZE_MAX, DN_ArrayErase_Stable);
        DN_TestVerifyUSizeEq(&result, erase, 10);
        DN_TestVerifyUSizeEq(&result, size, 0);
      }
    }

    // NOTE: M4
    {
      for (DN_TestScopeF(&result, "[M4] Simple translate and scale matrix")) {
        DN_M4 translate  = DN_M4TranslateF(1, 2, 3);
        DN_M4 scale      = DN_M4ScaleF(2, 2, 2);
        DN_M4 mul_result = DN_M4Mul(translate, scale);

        const DN_M4 EXPECT = {
            {
             {2, 0, 0, 0},
             {0, 2, 0, 0},
             {0, 0, 2, 0},
             {1, 2, 3, 1},
             }
        };

        DN_TestVerifyExprF(&result,
                           memcmp(mul_result.columns, EXPECT.columns, sizeof(EXPECT)) == 0,
                           "\nresult =\n%s\nexpected =\n%s",
                           DN_M4ColumnMajorString(mul_result).data,
                           DN_M4ColumnMajorString(EXPECT).data);
      }
    }

    // NOTE: OS
    #if DN_WITH_OS
    {
      for (DN_TestScopeF(&result, "[OS] Generate secure RNG 32 bytes")) {
        char const ZERO[32]  = DN_ZeroInit;
        char       buf[32]   = DN_ZeroInit;
        DN_Os_GenBytesSecure(buf, DN_ArrayCountU(buf));
        DN_TestVerifyExpr(&result, DN_Memcmp(buf, ZERO, DN_ArrayCountU(buf)) != 0);
      }

      for (DN_TestScopeF(&result, "[OS] Query executable directory")) {
        DN_TcScratch scratch = DN_TcScratchBeginArena(&arena_, 1);
        DN_Str8      os_result = DN_Os_ExeDir(&scratch.arena);
        DN_TestVerifyExpr(&result, os_result.count > 0);
        DN_TestVerifyExprF(&result, DN_Os_PathIsDir(os_result), "result(%zu): %.*s", os_result.count, DN_Str8PrintFmt(os_result));
        DN_TcScratchEnd(&scratch);
      }

      for (DN_TestScopeF(&result, "[OS] DN_Os_PerfCounterNow")) {
        uint64_t os_result = DN_Os_PerfCounterNow();
        DN_TestVerifyExpr(&result, os_result != 0);
      }

      for (DN_TestScopeF(&result, "[OS] Consecutive ticks are ordered")) {
        uint64_t a = DN_Os_PerfCounterNow();
        uint64_t b = DN_Os_PerfCounterNow();
        DN_TestVerifyExprF(&result, b >= a, "a: %" PRIu64 ", b: %" PRIu64, a, b);
      }

      for (DN_TestScopeF(&result, "[OS] Ticks to time are a correct order of magnitude")) {
        uint64_t a  = DN_Os_PerfCounterNow();
        uint64_t b  = DN_Os_PerfCounterNow();
        DN_F64   s  = DN_Os_PerfCounterS(a, b);
        DN_F64   ms = DN_Os_PerfCounterMs(a, b);
        DN_F64   us = DN_Os_PerfCounterUs(a, b);
        DN_F64   ns = DN_Os_PerfCounterNs(a, b);
        DN_TestVerifyF64LessThanEq(&result, s, ms);
        DN_TestVerifyF64LessThanEq(&result, ms, us);
        DN_TestVerifyF64LessThanEq(&result, us, ns);
      }

      for (DN_TestScopeF(&result, "[OS] Make directory recursive \"abcd/efgh\"")) {
        DN_TestVerifyExprF(&result, DN_Os_PathMakeDir(DN_Str8Lit("abcd/efgh")), "Failed to make directory");
        DN_TestVerifyExprF(&result, DN_Os_PathIsDir(DN_Str8Lit("abcd")), "Directory was not made");
        DN_TestVerifyExprF(&result, DN_Os_PathIsDir(DN_Str8Lit("abcd/efgh")), "Subdirectory was not made");
        DN_TestVerifyExprF(&result, DN_Os_PathIsFile(DN_Str8Lit("abcd")) == false, "This function should only return true for files");
        DN_TestVerifyExprF(&result, DN_Os_PathIsFile(DN_Str8Lit("abcd/efgh")) == false, "This function should only return true for files");
        DN_TestVerifyExprF(&result, DN_Os_PathDelete(DN_Str8Lit("abcd/efgh")), "Failed to delete directory");
        DN_TestVerifyExprF(&result, DN_Os_PathDelete(DN_Str8Lit("abcd")), "Failed to cleanup directory");
      }

      for (DN_TestScopeF(&result, "[OS] File write, read, copy, move and delete")) {
        DN_Str8 const SRC_FILE     = DN_Str8Lit("dn_result_file");
        DN_B32        write_result = DN_Os_FileWriteAll(SRC_FILE, DN_Str8Lit("1234"), NULL);
        DN_TestVerifyExpr(&result, write_result);
        DN_TestVerifyExpr(&result, DN_Os_PathIsFile(SRC_FILE));

        DN_TcScratch scratch = DN_TcScratchBeginArena(&arena_, 1);
        DN_Str8      read_file = DN_Os_FileReadAllArena(&scratch.arena, SRC_FILE, NULL);
        DN_TestVerifyExprF(&result, read_file.count > 0, "Failed to load file");
        DN_TestVerifyExprF(&result, read_file.count == 4, "File read wrong amount of bytes (%zu)", read_file.count);
        DN_TestVerifyStr8EqF(&result, read_file, DN_Str8Lit("1234"), "Read %zu bytes instead of the expected 4: '%.*s'", read_file.count, DN_Str8PrintFmt(read_file));

        DN_Str8 const COPY_FILE   = DN_Str8Lit("dn_result_file_copy");
        DN_B32        copy_result = DN_Os_FileCopy(SRC_FILE, COPY_FILE, true, NULL);
        DN_TestVerifyExpr(&result, copy_result);
        DN_TestVerifyExpr(&result, DN_Os_PathIsFile(COPY_FILE));

        DN_Str8 const MOVE_FILE   = DN_Str8Lit("dn_result_file_move");
        DN_B32        move_result = DN_Os_FileMove(COPY_FILE, MOVE_FILE, true, NULL);
        DN_TestVerifyExpr(&result, move_result);
        DN_TestVerifyExpr(&result, DN_Os_PathIsFile(MOVE_FILE));
        DN_TestVerifyExprF(&result, DN_Os_PathIsFile(COPY_FILE) == false, "Moving a file should remove the original");

        DN_B32 delete_src_file   = DN_Os_PathDelete(SRC_FILE);
        DN_B32 delete_moved_file = DN_Os_PathDelete(MOVE_FILE);
        DN_TestVerifyExpr(&result, delete_src_file);
        DN_TestVerifyExpr(&result, delete_moved_file);

        DN_B32 delete_non_existent_src_file   = DN_Os_PathDelete(SRC_FILE);
        DN_B32 delete_non_existent_moved_file = DN_Os_PathDelete(MOVE_FILE);
        DN_TestVerifyExpr(&result, delete_non_existent_moved_file == false);
        DN_TestVerifyExpr(&result, delete_non_existent_src_file == false);
        DN_TcScratchEnd(&scratch);
      }

      for (DN_TestScopeF(&result, "[OS] Wait timeout")) {
        DN_OsSemaphore sem = DN_Os_SemaphoreInit(0);

        DN_U64                   begin       = DN_Os_PerfCounterNow();
        DN_OsSemaphoreWaitResult wait_result = DN_Os_SemaphoreWait(&sem, 100);
        DN_U64                   end         = DN_Os_PerfCounterNow();
        DN_TestVerifyUSizeEqF(&result, wait_result, DN_OsSemaphoreWaitResult_Timeout, "Received wait result %zu", wait_result);
        DN_F64 elapsed_ms = DN_Os_PerfCounterMs(begin, end);
        DN_TestVerifyExprF(&result, elapsed_ms >= 80 && elapsed_ms <= 120, "Expected to sleep for ~100ms, slept %f ms", elapsed_ms);
        DN_Os_SemaphoreDeinit(&sem);
      }

      for (DN_TestScopeF(&result, "[OS] Wait success")) {
        DN_OsSemaphore sem = DN_Os_SemaphoreInit(0);

        DN_Os_SemaphoreIncrement(&sem, 1);
        DN_OsSemaphoreWaitResult wait_result = DN_Os_SemaphoreWait(&sem, 0);
        DN_TestVerifyUSizeEqF(&result, wait_result, DN_OsSemaphoreWaitResult_Success, "Received wait result %zu", wait_result);
        DN_Os_SemaphoreDeinit(&sem);
      }

      for (DN_TestScopeF(&result, "[OS] Lock mutex")) {
        DN_OsMutex mutex = DN_Os_MutexInit();

        DN_Os_MutexLock(&mutex);
        DN_Os_MutexUnlock(&mutex);
        DN_Os_MutexDeinit(&mutex);
      }

      for (DN_TestScopeF(&result, "[OS] Lock and timeout condition variable")) {
        DN_OsMutex             mutex = DN_Os_MutexInit();
        DN_OsConditionVariable cv    = DN_Os_ConditionVariableInit();

        DN_U64 begin = DN_Os_PerfCounterNow();
        DN_Os_ConditionVariableWait(&cv, &mutex, 100);
        DN_U64 end        = DN_Os_PerfCounterNow();
        DN_F64 elapsed_ms = DN_Os_PerfCounterMs(begin, end);
        DN_TestVerifyExprF(&result, elapsed_ms >= 99 && elapsed_ms <= 120, "Expected to sleep for ~100ms, slept %f ms", elapsed_ms);
        DN_Os_MutexDeinit(&mutex);
        DN_Os_ConditionVariableDeinit(&cv);
      }
    }
    #endif // #if DN_WITH_OS

    // NOTE: Rect
    {
      for (DN_TestScopeF(&result, "[Rect] No intersection")) {
        DN_Rect a  = DN_RectFrom2V2(DN_V2F32From1N(0), DN_V2F32From2N(100, 100));
        DN_Rect b  = DN_RectFrom2V2(DN_V2F32From2N(200, 0), DN_V2F32From2N(200, 200));
        DN_Rect ab = DN_RectIntersection(a, b);

        DN_V2F32 ab_max = DN_V2F32Add(ab.pos, ab.size);
        DN_TestVerifyExprF(&result,
                           ab.pos.x == 0 && ab.pos.y == 0 && ab_max.x == 0 && ab_max.y == 0,
                           "ab = { min.x = %.2f, min.y = %.2f, max.x = %.2f. max.y = %.2f }",
                           ab.pos.x, ab.pos.y, ab_max.x, ab_max.y);
      }

      for (DN_TestScopeF(&result, "[Rect] A's min intersects B")) {
        DN_Rect a  = DN_RectFrom2V2(DN_V2F32From2N(50, 50), DN_V2F32From2N(100, 100));
        DN_Rect b  = DN_RectFrom2V2(DN_V2F32From2N(0, 0), DN_V2F32From2N(100, 100));
        DN_Rect ab = DN_RectIntersection(a, b);

        DN_V2F32 ab_max = DN_V2F32Add(ab.pos, ab.size);
        DN_TestVerifyExprF(&result,
                           ab.pos.x == 50 && ab.pos.y == 50 && ab_max.x == 100 && ab_max.y == 100,
                           "ab = { min.x = %.2f, min.y = %.2f, max.x = %.2f. max.y = %.2f }",
                           ab.pos.x, ab.pos.y, ab_max.x, ab_max.y);
      }

      for (DN_TestScopeF(&result, "[Rect] B's min intersects A")) {
        DN_Rect a  = DN_RectFrom2V2(DN_V2F32From2N(0, 0), DN_V2F32From2N(100, 100));
        DN_Rect b  = DN_RectFrom2V2(DN_V2F32From2N(50, 50), DN_V2F32From2N(100, 100));
        DN_Rect ab = DN_RectIntersection(a, b);

        DN_V2F32 ab_max = DN_V2F32Add(ab.pos, ab.size);
        DN_TestVerifyExprF(&result,
                           ab.pos.x == 50 && ab.pos.y == 50 && ab_max.x == 100 && ab_max.y == 100,
                           "ab = { min.x = %.2f, min.y = %.2f, max.x = %.2f. max.y = %.2f }",
                           ab.pos.x, ab.pos.y, ab_max.x, ab_max.y);
      }

      for (DN_TestScopeF(&result, "[Rect] A's max intersects B")) {
        DN_Rect a  = DN_RectFrom2V2(DN_V2F32From2N(-50, -50), DN_V2F32From2N(100, 100));
        DN_Rect b  = DN_RectFrom2V2(DN_V2F32From2N(0, 0), DN_V2F32From2N(100, 100));
        DN_Rect ab = DN_RectIntersection(a, b);

        DN_V2F32 ab_max = DN_V2F32Add(ab.pos, ab.size);
        DN_TestVerifyExprF(&result,
                           ab.pos.x == 0 && ab.pos.y == 0 && ab_max.x == 50 && ab_max.y == 50,
                           "ab = { min.x = %.2f, min.y = %.2f, max.x = %.2f. max.y = %.2f }",
                           ab.pos.x, ab.pos.y, ab_max.x, ab_max.y);
      }

      for (DN_TestScopeF(&result, "[Rect] B's max intersects A")) {
        DN_Rect a  = DN_RectFrom2V2(DN_V2F32From2N(0, 0), DN_V2F32From2N(100, 100));
        DN_Rect b  = DN_RectFrom2V2(DN_V2F32From2N(-50, -50), DN_V2F32From2N(100, 100));
        DN_Rect ab = DN_RectIntersection(a, b);

        DN_V2F32 ab_max = DN_V2F32Add(ab.pos, ab.size);
        DN_TestVerifyExprF(&result,
                           ab.pos.x == 0 && ab.pos.y == 0 && ab_max.x == 50 && ab_max.y == 50,
                           "ab = { min.x = %.2f, min.y = %.2f, max.x = %.2f. max.y = %.2f }",
                           ab.pos.x, ab.pos.y, ab_max.x, ab_max.y);
      }

      for (DN_TestScopeF(&result, "[Rect] B contains A")) {
        DN_Rect a  = DN_RectFrom2V2(DN_V2F32From2N(25, 25), DN_V2F32From2N(25, 25));
        DN_Rect b  = DN_RectFrom2V2(DN_V2F32From2N(0, 0), DN_V2F32From2N(100, 100));
        DN_Rect ab = DN_RectIntersection(a, b);

        DN_V2F32 ab_max = DN_V2F32Add(ab.pos, ab.size);
        DN_TestVerifyExprF(&result,
                           ab.pos.x == 25 && ab.pos.y == 25 && ab_max.x == 50 && ab_max.y == 50,
                           "ab = { min.x = %.2f, min.y = %.2f, max.x = %.2f. max.y = %.2f }",
                           ab.pos.x, ab.pos.y, ab_max.x, ab_max.y);
      }

      for (DN_TestScopeF(&result, "[Rect] A contains B")) {
        DN_Rect a  = DN_RectFrom2V2(DN_V2F32From2N(0, 0), DN_V2F32From2N(100, 100));
        DN_Rect b  = DN_RectFrom2V2(DN_V2F32From2N(25, 25), DN_V2F32From2N(25, 25));
        DN_Rect ab = DN_RectIntersection(a, b);

        DN_V2F32 ab_max = DN_V2F32Add(ab.pos, ab.size);
        DN_TestVerifyExprF(&result,
                           ab.pos.x == 25 && ab.pos.y == 25 && ab_max.x == 50 && ab_max.y == 50,
                           "ab = { min.x = %.2f, min.y = %.2f, max.x = %.2f. max.y = %.2f }",
                           ab.pos.x, ab.pos.y, ab_max.x, ab_max.y);
      }

      for (DN_TestScopeF(&result, "[Rect] A equals B")) {
        DN_Rect a  = DN_RectFrom2V2(DN_V2F32From2N(0, 0), DN_V2F32From2N(100, 100));
        DN_Rect b  = a;
        DN_Rect ab = DN_RectIntersection(a, b);

        DN_V2F32 ab_max = DN_V2F32Add(ab.pos, ab.size);
        DN_TestVerifyExprF(&result,
                           ab.pos.x == 0 && ab.pos.y == 0 && ab_max.x == 100 && ab_max.y == 100,
                           "ab = { min.x = %.2f, min.y = %.2f, max.x = %.2f. max.y = %.2f }",
                           ab.pos.x, ab.pos.y, ab_max.x, ab_max.y);
      }
    }

    // NOTE: Strings
    {
      for (DN_TestScopeF(&result, "[Strings] Str8 literal")) {
        DN_Str8 string = DN_Str8Lit("AB");
        DN_TestVerifyUSizeEqF(&result, string.count, 2, "size: %zu", string.count);
        DN_TestVerifyExprF(&result, string.data[0] == 'A', "string[0]: %c", string.data[0]);
        DN_TestVerifyExprF(&result, string.data[1] == 'B', "string[1]: %c", string.data[1]);
      }

      for (DN_TestScopeF(&result, "[Strings] C-string length")) {
        DN_USize size = DN_CStr8Count("hello");
        DN_TestVerifyUSizeEqF(&result, size, 5, "size=%zu", size);
      }

      char arena_base[512];
      for (DN_TestScopeF(&result, "[Strings] Format from arena")) {
        DN_MemList* mem   = DN_MemListFromBuffer(arena_base, sizeof(arena_base), DN_MemListFlags_Nil);
        DN_Arena    arena = DN_ArenaFromMemList(mem);
        DN_Str8  str8   = DN_Str8FmtArena(&arena, "Foo Bar %d", 5);
        DN_Str8  expect = DN_Str8Lit("Foo Bar 5");
        DN_TestVerifyStr8EqF(&result, str8, expect, "str8=%.*s", DN_Str8PrintFmt(str8), DN_Str8PrintFmt(expect));
      }

      for (DN_TestScopeF(&result, "[Strings] Format from pool")) {
        DN_MemList* mem   = DN_MemListFromBuffer(arena_base, sizeof(arena_base), DN_MemListFlags_Nil);
        DN_Arena    arena = DN_ArenaFromMemList(mem);
        DN_Pool    pool  = DN_PoolFromArena(&arena, 0);
        DN_Str8    str8   = DN_Str8FmtPool(&pool, "Foo Bar %d", 5);
        DN_Str8    expect = DN_Str8Lit("Foo Bar 5");
        DN_TestVerifyStr8EqF(&result, str8, expect, "str8=%.*s", DN_Str8PrintFmt(str8), DN_Str8PrintFmt(expect));
      }

      for (DN_TestScopeF(&result, "[Strings] Str8x32 from U64")) {
        DN_Str8x32 str8   = DN_Str8x32FromU64(123456, ' ');
        DN_Str8    expect = DN_Str8Lit("123 456");
        DN_TestVerifyStr8EqF(&result, DN_Str8FromStruct(&str8), expect, "buf_str8=%.*s, expect=%.*s", DN_Str8PrintFmt(str8), DN_Str8PrintFmt(expect));
      }

      for (DN_TestScopeF(&result, "[Strings] Initialise with format string")) {
        DN_TcScratch scratch = DN_TcScratchBeginArena(&arena_, 1);
        DN_Str8      string  = DN_Str8FmtArena(&scratch.arena, "%s", "AB");
        DN_TestVerifyUSizeEqF(&result, string.count, 2, "size: %zu", string.count);
        DN_TestVerifyExprF(&result, string.data[0] == 'A', "string[0]: %c", string.data[0]);
        DN_TestVerifyExprF(&result, string.data[1] == 'B', "string[1]: %c", string.data[1]);
        DN_TestVerifyExprF(&result, string.data[2] == 0, "string[2]: %c", string.data[2]);
        DN_TcScratchEnd(&scratch);
      }

      for (DN_TestScopeF(&result, "[Strings] Copy string")) {
        DN_TcScratch scratch = DN_TcScratchBeginArena(&arena_, 1);
        DN_Str8      string  = DN_Str8Lit("AB");
        DN_Str8      copy    = DN_Str8FromStr8Arena(string, &scratch.arena);
        DN_TestVerifyUSizeEqF(&result, copy.count, 2, "size: %zu", copy.count);
        DN_TestVerifyExprF(&result, copy.data[0] == 'A', "copy[0]: %c", copy.data[0]);
        DN_TestVerifyExprF(&result, copy.data[1] == 'B', "copy[1]: %c", copy.data[1]);
        DN_TestVerifyExprF(&result, copy.data[2] == 0, "copy[2]: %c", copy.data[2]);
        DN_TcScratchEnd(&scratch);
      }

      for (DN_TestScopeF(&result, "[Strings] Trim whitespace around string")) {
        DN_Str8 string = DN_Str8TrimWhitespaceAround(DN_Str8Lit(" AB "));
        DN_TestVerifyStr8EqF(&result, string, DN_Str8Lit("AB"), "[string=%.*s]", DN_Str8PrintFmt(string));
      }

      for (DN_TestScopeF(&result, "[Strings] Allocate string from arena")) {
        DN_TcScratch scratch = DN_TcScratchBeginArena(&arena_, 1);
        DN_Str8      string  = DN_Str8AllocArena(2, DN_ZMem_No, &scratch.arena);
        DN_TestVerifyUSizeEqF(&result, string.count, 2, "size: %zu", string.count);
        DN_TcScratchEnd(&scratch);
      }

      for (DN_TestScopeF(&result, "[Strings] Trim prefix with matching prefix")) {
        DN_Str8 input      = DN_Str8Lit("nft/abc");
        DN_Str8 str_result = DN_Str8TrimPrefixSensitive(input, DN_Str8Lit("nft/"));
        DN_TestVerifyStr8EqF(&result, str_result, DN_Str8Lit("abc"), "%.*s", DN_Str8PrintFmt(str_result));
      }

      for (DN_TestScopeF(&result, "[Strings] Trim prefix with non matching prefix")) {
        DN_Str8 input      = DN_Str8Lit("nft/abc");
        DN_Str8 str_result = DN_Str8TrimPrefixSensitive(input, DN_Str8Lit(" ft/"));
        DN_TestVerifyStr8EqF(&result, str_result, input, "%.*s", DN_Str8PrintFmt(str_result));
      }

      for (DN_TestScopeF(&result, "[Strings] Trim suffix with matching suffix")) {
        DN_Str8 input      = DN_Str8Lit("nft/abc");
        DN_Str8 str_result = DN_Str8TrimSuffixSensitive(input, DN_Str8Lit("abc"));
        DN_TestVerifyStr8EqF(&result, str_result, DN_Str8Lit("nft/"), "%.*s", DN_Str8PrintFmt(str_result));
      }

      for (DN_TestScopeF(&result, "[Strings] Trim suffix with non matching suffix")) {
        DN_Str8 input      = DN_Str8Lit("nft/abc");
        DN_Str8 str_result = DN_Str8TrimSuffixSensitive(input, DN_Str8Lit("ab"));
        DN_TestVerifyStr8EqF(&result, str_result, input, "%.*s", DN_Str8PrintFmt(str_result));
      }

      for (DN_TestScopeF(&result, "[Strings] Is all digits fails on non-digit string")) {
        DN_Str8IsResult str_result = DN_Str8Is(DN_Str8Lit("@123string"), DN_Str8IsFlags_Digits);
        DN_TestVerifyExpr(&result, !str_result.success);
      }

      for (DN_TestScopeF(&result, "[Strings] Is all digits fails on NULL")) {
        DN_Str8IsResult str_result = DN_Str8Is(DN_Str8FromPtr(NULL, 0), DN_Str8IsFlags_Digits);
        DN_TestVerifyExpr(&result, !str_result.success);
      }

      for (DN_TestScopeF(&result, "[Strings] Is all digits fails on string w/ 0 size")) {
        char const buf[]           = "@123string";
        DN_Str8IsResult str_result = DN_Str8Is(DN_Str8FromPtr(buf, 0), DN_Str8IsFlags_Digits);
        DN_TestVerifyExpr(&result, !str_result.success);
      }

      for (DN_TestScopeF(&result, "[Strings] Is all digits success")) {
        DN_Str8IsResult str_result = DN_Str8Is(DN_Str8Lit("23"), DN_Str8IsFlags_Digits);
        DN_TestVerifyExpr(&result, str_result.success);
      }

      for (DN_TestScopeF(&result, "[Strings] Is all digits fails on whitespace")) {
        DN_Str8IsResult str_result = DN_Str8Is(DN_Str8Lit("23 "), DN_Str8IsFlags_Digits);
        DN_TestVerifyExpr(&result, !str_result.success);
      }

      // NOTE: DN_Str8BSplit
      {
        DN_Str8 delimiter = DN_Str8Lit("/");
        DN_Str8 input     = DN_Str8Lit("abcdef");
        for (DN_TestScopeF(&result, "[Strings] Binary split \"%.*s\" with \"%.*s\"", DN_Str8PrintFmt(input), DN_Str8PrintFmt(delimiter))) {
          DN_Str8BSplitResult split = DN_Str8BSplit(input, delimiter);
          DN_TestVerifyStr8EqF(&result, split.lhs, DN_Str8Lit("abcdef"), "[lhs=%.*s]", DN_Str8PrintFmt(split.lhs));
          DN_TestVerifyStr8EqF(&result, split.rhs, DN_Str8Lit(""), "[rhs=%.*s]", DN_Str8PrintFmt(split.rhs));
        }

        input = DN_Str8Lit("abc/def");
        for (DN_TestScopeF(&result, "[Strings] Binary split \"%.*s\" with \"%.*s\"", DN_Str8PrintFmt(input), DN_Str8PrintFmt(delimiter))) {
          DN_Str8BSplitResult split = DN_Str8BSplit(input, delimiter);
          DN_TestVerifyStr8EqF(&result, split.lhs, DN_Str8Lit("abc"), "[lhs=%.*s]", DN_Str8PrintFmt(split.lhs));
          DN_TestVerifyStr8EqF(&result, split.rhs, DN_Str8Lit("def"), "[rhs=%.*s]", DN_Str8PrintFmt(split.rhs));
        }

        input = DN_Str8Lit("/abcdef");
        for (DN_TestScopeF(&result, "[Strings] Binary split \"%.*s\" with \"%.*s\"", DN_Str8PrintFmt(input), DN_Str8PrintFmt(delimiter))) {
          DN_Str8BSplitResult split = DN_Str8BSplit(input, delimiter);
          DN_TestVerifyStr8EqF(&result, split.lhs, DN_Str8Lit(""), "[lhs=%.*s]", DN_Str8PrintFmt(split.lhs));
          DN_TestVerifyStr8EqF(&result, split.rhs, DN_Str8Lit("abcdef"), "[rhs=%.*s]", DN_Str8PrintFmt(split.rhs));
        }

        delimiter = DN_Str8Lit("-=-");
        input     = DN_Str8Lit("123-=-456");
        for (DN_TestScopeF(&result, "[Strings] Binary split \"%.*s\" with \"%.*s\"", DN_Str8PrintFmt(input), DN_Str8PrintFmt(delimiter))) {
          DN_Str8BSplitResult split = DN_Str8BSplit(input, delimiter);
          DN_TestVerifyStr8EqF(&result, split.lhs, DN_Str8Lit("123"), "[lhs=%.*s]", DN_Str8PrintFmt(split.lhs));
          DN_TestVerifyStr8EqF(&result, split.rhs, DN_Str8Lit("456"), "[rhs=%.*s]", DN_Str8PrintFmt(split.rhs));
        }
      }

      // NOTE: DN_I64FromStr8
      for (DN_TestScopeF(&result, "[Strings] To I64: Convert empty string")) {
        DN_I64FromResult str_result = DN_I64FromStr8(DN_Str8Lit(""));
        DN_TestVerifyExpr(&result, str_result.success);
        DN_TestVerifyExpr(&result, str_result.value == 0);
      }

      for (DN_TestScopeF(&result, "[Strings] To I64: Convert \"1\"")) {
        DN_I64FromResult str_result = DN_I64FromStr8(DN_Str8Lit("1"));
        DN_TestVerifyExpr(&result, str_result.success);
        DN_TestVerifyExpr(&result, str_result.value == 1);
      }

      for (DN_TestScopeF(&result, "[Strings] To I64: Convert \"-0\"")) {
        DN_I64FromResult str_result = DN_I64FromStr8(DN_Str8Lit("-0"));
        DN_TestVerifyExpr(&result, str_result.success);
        DN_TestVerifyExpr(&result, str_result.value == 0);
      }

      for (DN_TestScopeF(&result, "[Strings] To I64: Convert \"-1\"")) {
        DN_I64FromResult str_result = DN_I64FromStr8(DN_Str8Lit("-1"));
        DN_TestVerifyExpr(&result, str_result.success);
        DN_TestVerifyExpr(&result, str_result.value == -1);
      }

      for (DN_TestScopeF(&result, "[Strings] To I64: Convert \"1.2\"")) {
        DN_I64FromResult str_result = DN_I64FromStr8(DN_Str8Lit("1.2"));
        DN_TestVerifyExpr(&result, !str_result.success);
        DN_TestVerifyExpr(&result, str_result.value == 1);
      }

      for (DN_TestScopeF(&result, "[Strings] To I64: Convert \"1,234\"")) {
        DN_I64FromResult str_result = DN_I64FromStr8Delimiter(DN_Str8Lit("1,234"), DN_Str8Lit(","));
        DN_TestVerifyExpr(&result, str_result.success);
        DN_TestVerifyExpr(&result, str_result.value == 1234);
      }

      for (DN_TestScopeF(&result, "[Strings] To I64: Convert \"1,2\"")) {
        DN_I64FromResult str_result = DN_I64FromStr8Delimiter(DN_Str8Lit("1,2"), DN_Str8Lit(","));
        DN_TestVerifyExpr(&result, str_result.success);
        DN_TestVerifyExpr(&result, str_result.value == 12);
      }

      for (DN_TestScopeF(&result, "[Strings] To I64: Convert \"12a3\"")) {
        DN_I64FromResult str_result = DN_I64FromStr8(DN_Str8Lit("12a3"));
        DN_TestVerifyExpr(&result, !str_result.success);
        DN_TestVerifyExpr(&result, str_result.value == 12);
      }

      // NOTE: DN_U64FromStr8
      for (DN_TestScopeF(&result, "[Strings] To U64: Convert empty string")) {
        DN_U64FromResult str_result = DN_U64FromStr8(DN_Str8Lit(""));
        DN_TestVerifyExpr(&result, str_result.success);
        DN_TestVerifyExprF(&result, str_result.value == 0, "result: %" PRIu64, str_result.value);
      }

      for (DN_TestScopeF(&result, "[Strings] To U64: Convert \"1\"")) {
        DN_U64FromResult str_result = DN_U64FromStr8(DN_Str8Lit("1"));
        DN_TestVerifyExpr(&result, str_result.success);
        DN_TestVerifyExprF(&result, str_result.value == 1, "result: %" PRIu64, str_result.value);
      }

      for (DN_TestScopeF(&result, "[Strings] To U64: Convert \"-0\"")) {
        DN_U64FromResult str_result = DN_U64FromStr8(DN_Str8Lit("-0"));
        DN_TestVerifyExpr(&result, !str_result.success);
        DN_TestVerifyExprF(&result, str_result.value == 0, "result: %" PRIu64, str_result.value);
      }

      for (DN_TestScopeF(&result, "[Strings] To U64: Convert \"-1\"")) {
        DN_U64FromResult str_result = DN_U64FromStr8(DN_Str8Lit("-1"));
        DN_TestVerifyExpr(&result, !str_result.success);
        DN_TestVerifyExprF(&result, str_result.value == 0, "result: %" PRIu64, str_result.value);
      }

      for (DN_TestScopeF(&result, "[Strings] To U64: Convert \"1.2\"")) {
        DN_U64FromResult str_result = DN_U64FromStr8(DN_Str8Lit("1.2"));
        DN_TestVerifyExpr(&result, !str_result.success);
        DN_TestVerifyExprF(&result, str_result.value == 1, "result: %" PRIu64, str_result.value);
      }

      for (DN_TestScopeF(&result, "[Strings] To U64: Convert \"1,234\"")) {
        DN_U64FromResult str_result = DN_U64FromStr8Delimiter(DN_Str8Lit("1,234"), DN_Str8Lit(","));
        DN_TestVerifyExpr(&result, str_result.success);
        DN_TestVerifyExprF(&result, str_result.value == 1234, "result: %" PRIu64, str_result.value);
      }

      for (DN_TestScopeF(&result, "[Strings] To U64: Convert \"1,2\"")) {
        DN_U64FromResult str_result = DN_U64FromStr8Delimiter(DN_Str8Lit("1,2"), DN_Str8Lit(","));
        DN_TestVerifyExpr(&result, str_result.success);
        DN_TestVerifyExprF(&result, str_result.value == 12, "result: %" PRIu64, str_result.value);
      }

      for (DN_TestScopeF(&result, "[Strings] To U64: Convert \"12a3\"")) {
        DN_U64FromResult str_result = DN_U64FromStr8(DN_Str8Lit("12a3"));
        DN_TestVerifyExpr(&result, !str_result.success);
        DN_TestVerifyExprF(&result, str_result.value == 12, "result: %" PRIu64, str_result.value);
      }

      // NOTE: DN_Str8Find
      for (DN_TestScopeF(&result, "[Strings] Find char is not in buffer")) {
        DN_Str8           buf        = DN_Str8Lit("836a35becd4e74b66a0d6844d51f1a63018c7ebc44cf7e109e8e4bba57eefb55");
        DN_Str8           find       = DN_Str8Lit("2");
        DN_Str8FindResult str_result = DN_Str8FindStr8(buf, find, DN_Str8EqCase_Sensitive);
        DN_TestVerifyExpr(&result, !str_result.found);
        DN_TestVerifyUSizeEq(&result, str_result.index, 0);
        DN_TestVerifyExpr(&result, str_result.match.data == NULL);
        DN_TestVerifyUSizeEq(&result, str_result.match.count, 0);
      }

      for (DN_TestScopeF(&result, "[Strings] Find char is in buffer")) {
        DN_Str8           buf        = DN_Str8Lit("836a35becd4e74b66a0d6844d51f1a63018c7ebc44cf7e109e8e4bba57eefb55");
        DN_Str8           find       = DN_Str8Lit("6");
        DN_Str8FindResult str_result = DN_Str8FindStr8(buf, find, DN_Str8EqCase_Sensitive);
        DN_TestVerifyExpr(&result, str_result.found);
        DN_TestVerifyUSizeEq(&result, str_result.index, 2);
        DN_TestVerifyExpr(&result, str_result.match.data[0] == '6');
      }

      // NOTE: DN_Str8FileNameFromPath
      for (DN_TestScopeF(&result, "[Strings] File name from Windows path")) {
        DN_Str8 buf        = DN_Str8Lit("C:\\ABC\\str_result.exe");
        DN_Str8 str_result = DN_Str8FileNameFromPath(buf);
        DN_TestVerifyStr8EqF(&result, str_result, DN_Str8Lit("str_result.exe"), "%.*s", DN_Str8PrintFmt(str_result));
      }

      for (DN_TestScopeF(&result, "[Strings] File name from Linux path")) {
        DN_Str8 buf        = DN_Str8Lit("/ABC/str_result.exe");
        DN_Str8 str_result = DN_Str8FileNameFromPath(buf);
        DN_TestVerifyStr8EqF(&result, str_result, DN_Str8Lit("str_result.exe"), "%.*s", DN_Str8PrintFmt(str_result));
      }

      for (DN_TestScopeF(&result, "[Strings] Trim prefix")) {
        DN_Str8 prefix     = DN_Str8Lit("@123");
        DN_Str8 buf        = DN_Str8Lit("@123string");
        DN_Str8 str_result = DN_Str8TrimPrefixSensitive(buf, prefix);
        DN_TestVerifyStr8Eq(&result, str_result, DN_Str8Lit("string"));
      }

      // NOTE: DN_Str8TruncMiddle
      for (DN_TestScopeF(&result, "[Strings] TruncMiddlePtr: Short string is not truncated")) {
        DN_Str8            str      = DN_Str8Lit("Hello");
        DN_Str8            trunc    = DN_Str8Lit("...");
        char               dest[64] = DN_ZeroInit;
        DN_Str8TruncResult res      = DN_Str8TruncMiddlePtr(str, 5, trunc, dest, sizeof(dest));
        DN_TestVerifyExpr(&result, !res.truncated);
        DN_TestVerifyUSizeEq(&result, res.count_req, 5);
        DN_TestVerifyStr8EqF(&result, res.str8, DN_Str8Lit("Hello"), "%.*s", DN_Str8PrintFmt(res.str8));
      }

      for (DN_TestScopeF(&result, "[Strings] TruncMiddlePtr: Exact boundary is not truncated")) {
        DN_Str8            str      = DN_Str8Lit("HelloWorld");
        DN_Str8            trunc    = DN_Str8Lit("...");
        char               dest[64] = DN_ZeroInit;
        DN_Str8TruncResult res      = DN_Str8TruncMiddlePtr(str, 5, trunc, dest, sizeof(dest));
        DN_TestVerifyExpr(&result, !res.truncated);
        DN_TestVerifyUSizeEq(&result, res.count_req, 10);
        DN_TestVerifyStr8EqF(&result, res.str8, DN_Str8Lit("HelloWorld"), "%.*s", DN_Str8PrintFmt(res.str8));
      }

      for (DN_TestScopeF(&result, "[Strings] TruncMiddlePtr: Long string is truncated in the middle")) {
        DN_Str8            str      = DN_Str8Lit("HelloBeautifulWorld");
        DN_Str8            trunc    = DN_Str8Lit("...");
        char               dest[64] = DN_ZeroInit;
        DN_Str8TruncResult res      = DN_Str8TruncMiddlePtr(str, 5, trunc, dest, sizeof(dest));
        DN_TestVerifyExpr(&result, res.truncated);
        DN_TestVerifyUSizeEq(&result, res.count_req, 13);
        DN_TestVerifyStr8EqF(&result, res.str8, DN_Str8Lit("Hello...World"), "%.*s", DN_Str8PrintFmt(res.str8));
      }

      for (DN_TestScopeF(&result, "[Strings] TruncMiddlePtr: Empty truncator concatenates head and tail")) {
        DN_Str8            str      = DN_Str8Lit("HelloBeautifulWorld");
        DN_Str8            trunc    = DN_Str8Lit("");
        char               dest[64] = DN_ZeroInit;
        DN_Str8TruncResult res      = DN_Str8TruncMiddlePtr(str, 5, trunc, dest, sizeof(dest));
        DN_TestVerifyExpr(&result, res.truncated);
        DN_TestVerifyUSizeEq(&result, res.count_req, 10);
        DN_TestVerifyStr8EqF(&result, res.str8, DN_Str8Lit("HelloWorld"), "%.*s", DN_Str8PrintFmt(res.str8));
      }

      for (DN_TestScopeF(&result, "[Strings] TruncMiddlePtr: side_size of 0 returns just truncator")) {
        DN_Str8            str      = DN_Str8Lit("HelloWorld");
        DN_Str8            trunc    = DN_Str8Lit("...");
        char               dest[64] = DN_ZeroInit;
        DN_Str8TruncResult res      = DN_Str8TruncMiddlePtr(str, 0, trunc, dest, sizeof(dest));
        DN_TestVerifyExpr(&result, res.truncated);
        DN_TestVerifyUSizeEq(&result, res.count_req, 3);
        DN_TestVerifyStr8EqF(&result, res.str8, DN_Str8Lit("..."), "%.*s", DN_Str8PrintFmt(res.str8));
      }

      for (DN_TestScopeF(&result, "[Strings] TruncMiddlePtr: Null dest calculates size without writing")) {
        DN_Str8            str   = DN_Str8Lit("HelloBeautifulWorld");
        DN_Str8            trunc = DN_Str8Lit("...");
        DN_Str8TruncResult res   = DN_Str8TruncMiddlePtr(str, 5, trunc, NULL, 0);
        DN_TestVerifyExpr(&result, res.truncated);
        DN_TestVerifyUSizeEq(&result, res.count_req, 13);
        DN_TestVerifyExpr(&result, res.str8.data == NULL);
      }

      for (DN_TestScopeF(&result, "[Strings] TruncMiddlePtr: count_req is consistent between dry-run and actual")) {
        DN_Str8            str      = DN_Str8Lit("HelloBeautifulWorld");
        DN_Str8            trunc    = DN_Str8Lit("...");
        DN_Str8TruncResult dry      = DN_Str8TruncMiddlePtr(str, 5, trunc, NULL, 0);
        char               dest[64] = DN_ZeroInit;
        DN_Str8TruncResult actual   = DN_Str8TruncMiddlePtr(str, 5, trunc, dest, sizeof(dest));
        DN_TestVerifyUSizeEq(&result, dry.count_req, actual.count_req);
        DN_TestVerifyExpr(&result, dry.truncated == actual.truncated);
      }

      for (DN_TestScopeF(&result, "[Strings] TruncMiddlePtr: Minimum buffer size is sufficient")) {
        DN_Str8            str      = DN_Str8Lit("HelloBeautifulWorld");
        DN_Str8            trunc    = DN_Str8Lit("...");
        char               dest[14] = DN_ZeroInit;
        DN_Str8TruncResult res      = DN_Str8TruncMiddlePtr(str, 5, trunc, dest, sizeof(dest));
        DN_TestVerifyExpr(&result, res.truncated);
        DN_TestVerifyUSizeEq(&result, res.count_req, 13);
        DN_TestVerifyStr8EqF(&result, res.str8, DN_Str8Lit("Hello...World"), "%.*s", DN_Str8PrintFmt(res.str8));
      }

      for (DN_TestScopeF(&result, "[Strings] TruncMiddlePtr: Single character side size")) {
        DN_Str8            str      = DN_Str8Lit("HelloBeautifulWorld");
        DN_Str8            trunc    = DN_Str8Lit("...");
        char               dest[64] = DN_ZeroInit;
        DN_Str8TruncResult res      = DN_Str8TruncMiddlePtr(str, 1, trunc, dest, sizeof(dest));
        DN_TestVerifyExpr(&result, res.truncated);
        DN_TestVerifyUSizeEq(&result, res.count_req, 5);
        DN_TestVerifyStr8EqF(&result, res.str8, DN_Str8Lit("H...d"), "%.*s", DN_Str8PrintFmt(res.str8));
      }

      for (DN_TestScopeF(&result, "[Strings] TruncMiddlePtr: Large side_size falls back to copy")) {
        DN_Str8            str      = DN_Str8Lit("Hello");
        DN_Str8            trunc    = DN_Str8Lit("...");
        char               dest[64] = DN_ZeroInit;
        DN_Str8TruncResult res      = DN_Str8TruncMiddlePtr(str, 100, trunc, dest, sizeof(dest));
        DN_TestVerifyExpr(&result, !res.truncated);
        DN_TestVerifyUSizeEq(&result, res.count_req, 5);
        DN_TestVerifyStr8EqF(&result, res.str8, DN_Str8Lit("Hello"), "%.*s", DN_Str8PrintFmt(res.str8));
      }

      for (DN_TestScopeF(&result, "[Strings] TruncMiddle: Arena wrapper allocates and truncates correctly")) {
        DN_TcScratch scratch = DN_TcScratchBeginArena(&arena_, 1);
        DN_Str8            str     = DN_Str8Lit("HelloBeautifulWorld");
        DN_Str8            trunc   = DN_Str8Lit("...");
        DN_Str8TruncResult res     = DN_Str8TruncMiddle(str, 5, trunc, &scratch.arena);
        DN_TestVerifyExpr(&result, res.truncated);
        DN_TestVerifyUSizeEq(&result, res.count_req, 13);
        DN_TestVerifyStr8EqF(&result, res.str8, DN_Str8Lit("Hello...World"), "%.*s", DN_Str8PrintFmt(res.str8));
        DN_TestVerifyExpr(&result, res.str8.data[res.str8.count] == '\0');
        DN_TcScratchEnd(&scratch);
      }
    }

    // NOTE: Win
    #if defined(DN_PLATFORM_WIN32)
    {
      DN_TcScratch scratch = DN_TcScratchBeginArena(&arena_, 1);
      DN_Str8      input8  = DN_Str8Lit("String");
      DN_Str16     input16 = DN_Literal(DN_Str16){(wchar_t *)(L"String"), sizeof(L"String") / sizeof(L"String"[0]) - 1};

      for (DN_TestScopeF(&result, "[Win] Str8 to Str16")) {
        DN_Str16 str_result = DN_Os_W32Str16FromStr8Arena(&scratch.arena, input8);
        DN_TestVerifyExpr(&result, DN_Str16Eq(str_result, input16));
      }

      for (DN_TestScopeF(&result, "[Win] Str16 to Str8")) {
        DN_Str8 str_result = DN_Os_W32Str8FromStr16Arena(&scratch.arena, input16);
        DN_TestVerifyStr8Eq(&result, str_result, input8);
      }

      for (DN_TestScopeF(&result, "[Win] Str16 to Str8: Null terminates string")) {
        int   size_required = DN_Os_W32Str8FromStr16Buffer(input16, NULL, 0);
        char *string        = DN_ArenaNewArray(&scratch.arena, char, size_required + 1, DN_ZMem_No);

        DN_Memset(string, 'Z', size_required + 1);

        int        size_returned = DN_Os_W32Str8FromStr16Buffer(input16, string, size_required + 1);
        char const EXPECTED[]    = {'S', 't', 'r', 'i', 'n', 'g', 0};

        DN_TestVerifyUSizeEqF(&result, size_required, size_returned, "string_size: %d, result: %d", size_required, size_returned);
        DN_TestVerifyUSizeEqF(&result, size_returned, DN_ArrayCountU(EXPECTED) - 1, "string_size: %d, expected: %zu", size_returned, DN_ArrayCountU(EXPECTED) - 1);
        DN_TestVerifyExpr(&result, DN_Memcmp(EXPECTED, string, sizeof(EXPECTED)) == 0);
      }

      for (DN_TestScopeF(&result, "[Win] Str16 to Str8: Arena null terminates string")) {
        DN_Str8    string8       = DN_Os_W32Str8FromStr16Arena(&scratch.arena, input16);
        int        size_returned = DN_Os_W32Str8FromStr16Buffer(input16, NULL, 0);
        char const EXPECTED[]    = {'S', 't', 'r', 'i', 'n', 'g', 0};

        DN_TestVerifyUSizeEqF(&result, DN_Cast(int) string8.count, size_returned, "string_size: %d, result: %d", DN_Cast(int) string8.count, size_returned);
        DN_TestVerifyUSizeEqF(&result, DN_Cast(int) string8.count, DN_ArrayCountU(EXPECTED) - 1, "string_size: %d, expected: %zu", DN_Cast(int) string8.count, DN_ArrayCountU(EXPECTED) - 1);
        DN_TestVerifyExpr(&result, DN_Memcmp(EXPECTED, string8.data, sizeof(EXPECTED)) == 0);
      }

      DN_TcScratchEnd(&scratch);
    }
    #endif // DN_PLATFORM_WIN32

    // NOTE: NET
    #if DN_WITH_NET
    {
      typedef struct NETEntry NETEntry;
      struct NETEntry
      {
        DN_Str8         label;
        DN_NetInterface net_interface;
      };

      NETEntry entries[2]    = DN_ZeroInit;
      DN_USize entries_count = 0;

      {
        #if defined(DN_PLATFORM_EMSCRIPTEN)
        NETEntry *entry      = entries + entries_count++;
        entry->label         = DN_Str8Lit("[NET] Emscripten");
        entry->net_interface = DN_Net_EmcInterface();
        #endif
      }

      {
        #if DN_WITH_NET_CURL
        NETEntry *entry      = entries + entries_count++;
        entry->label         = DN_Str8Lit("[NET] CURL");
        entry->net_interface = DN_Net_CurlInterface();
        #endif
      }

      for (DN_ForItSize(entry_it, NETEntry, entries, entries_count)) {
        NETEntry *entry                  = entry_it.data;
        DN_Arena  arena                  = DN_ArenaFromHeap(DN_Megabytes(1), DN_Kilobytes(64), DN_MemListFlags_Nil, DN_Os_HeapInitVirtual(), "NET request");
        DN_Str8   remote_ws_server_url   = DN_Str8Lit("wss://echo.websocket.org");
        DN_Str8   remote_http_server_url = DN_Str8Lit("https://google.com");

        DN_USize         net_base_size = DN_Megabytes(1);
        char            *net_base      = DN_ArenaNewArray(&arena, char, net_base_size, DN_ZMem_Yes);
        DN_NetCore       net           = DN_ZeroInit;
        DN_NetInterface *net_interface = &entry->net_interface;
        net_interface->init(&net, net_base, net_base_size);

        DN_U64 arena_reset_p = DN_MemListPos(arena.mem);
        for (DN_TestScopeF(&result, "%.*s: WaitForResponse HTTP GET request", DN_Str8PrintFmt(entry->label))) {
          DN_NetRequestHandle request  = net_interface->do_http(&net, remote_http_server_url, DN_Str8Lit("GET"), NULL);
          DN_NetResponse      response = net_interface->wait_for_response(request, &arena, UINT32_MAX);
          DN_TestVerifyUSizeNotEq      (&result, response.http_status,      0);
          DN_TestVerifyUSizeEq         (&result, response.state,            DN_NetResponseState_HTTP);
          DN_TestVerifyUSizeEq         (&result, response.error_str8.count, 0);
          DN_TestVerifyUSizeGreaterThan(&result, response.body.count,       0);
        }

        for (DN_TestScopeF(&result, "%.*s: WaitForResponse HTTP POST request", DN_Str8PrintFmt(entry->label))) {
          net_interface->do_http(&net, remote_http_server_url, DN_Str8Lit("POST"), NULL);
          DN_NetResponse response = net_interface->wait_for_any_response(&net, &arena, UINT32_MAX);
          DN_TestVerifyUSizeNotEq      (&result, response.http_status,      0);
          DN_TestVerifyUSizeEq         (&result, response.state,            DN_NetResponseState_HTTP);
          DN_TestVerifyUSizeEq         (&result, response.error_str8.count, 0);
          DN_TestVerifyUSizeGreaterThan(&result, response.body.count,       0);
        }

        for (DN_TestScopeF(&result, "%.*s: WaitForResponse WS request", DN_Str8PrintFmt(entry->label))) {
          DN_NetRequestHandle request       = net_interface->do_ws(&net, remote_ws_server_url);
          DN_USize const      WS_TIMEOUT_MS = 16;

          // NOTE: Wait for WS connection to open
          for (bool done = false; !done; DN_MemListPopTo(arena.mem, arena_reset_p)) {
            DN_NetResponse response = net_interface->wait_for_response(request, &arena, WS_TIMEOUT_MS);
            if (response.state == DN_NetResponseState_Nil) // NOTE: Timeout
              continue;
            DN_TestVerifyUSizeEqF(&result, response.state, DN_NetResponseState_WSOpen, "ERROR: %.*s", DN_Str8PrintFmt(response.error_str8));
            done = true;
          }

          // NOTE: Receive the initial text from the echo server
          for (bool done = false; !done; DN_MemListPopTo(arena.mem, arena_reset_p)) {
            DN_NetResponse response = net_interface->wait_for_response(request, &arena, WS_TIMEOUT_MS);
            if (response.state == DN_NetResponseState_Nil) // NOTE: Timeout
              continue;
            DN_TestVerifyUSizeEqF(&result, response.state, DN_NetResponseState_WSText, "ERROR: %.*s", DN_Str8PrintFmt(response.error_str8));
            net_interface->do_ws_send(request, DN_Str8Lit(""), DN_NetWSSend_Close);
            done = true;
          }

          // NOTE: Expect to hear the close
          for (bool done = false; !done; DN_MemListPopTo(arena.mem, arena_reset_p)) {
            DN_NetResponse response = net_interface->wait_for_response(request, &arena, WS_TIMEOUT_MS);
            if (response.state == DN_NetResponseState_Nil) // NOTE: Timeout
              continue;
            if (response.state == DN_NetResponseState_Error)
            DN_TestVerifyUSizeEqF(&result, response.state, DN_NetResponseState_WSClose, "ERROR: %.*s", DN_Str8PrintFmt(response.error_str8));
            done = true;
          }
        }
        net_interface->deinit(&net);
        DN_MemListDeinit(arena.mem);
      }
    }
    #endif // #if DN_WITH_NET
  }
  return result;
}
DN_MSVC_WARNING_POP
#endif // #if DN_WITH_TESTS

static DN_Str8 DN_GlobalMemSnapshotStagedTrace_(DN_HTable *staged_intern, DN_Str8 trace)
{
  DN_Str8 result = {};
  if (!trace.count || !staged_intern || staged_intern->max == 0 || !staged_intern->kvs)
    return result;

  DN_U32                        hash = DN_Murmur3Hash(/*seed=*/ 0, trace.data, DN_Cast(int) trace.count);
  DN_GlobalMemDebuggerStr8Ref *ref   = DN_Cast(DN_GlobalMemDebuggerStr8Ref *) DN_HTableValueFromFind(staged_intern, &hash);
  if (ref)
    result = ref->str8;
  return result;
}

DN_API DN_GlobalMemSnapshot DN_GlobalMemSnapshotMake(DN_GlobalMemDebugger *debugger)
{
  DN_GlobalMemSnapshot result = DN_ZeroInit;
  if (!debugger || !debugger->enabled)
    return result;
  if (!DN_GlobalMemDebuggerReentrancyBegin_())
    return result;

  // NOTE: Size a single reservation up front so the snapshot is one contiguous block with one free.
  // The size is derived from the debugger's allocated bookkeeping (table capacities/counts, tracked
  // string bytes) plus a cheap walk over the registered memory lists. The heap is virtual, so this
  // is address space only; commit happens lazily as we build.
  DN_USize alloc_count     = 0;
  DN_USize alloc_max       = 0;
  DN_USize intern_max      = 0;
  DN_U64   intern_bytes    = 0;
  DN_U64   callsite_bytes  = 0;
  DN_U64   sum_blocks      = 0;
  DN_U64   sum_allocs      = 0;
  DN_U64   sum_label_bytes = 0;
  DN_USize mem_list_count  = 0;
  DN_USize mem_list_max    = 0;

  DN_TicketMutexBegin(&debugger->alloc_table_mutex);
  {
    alloc_count    = debugger->alloc_table.count;
    alloc_max      = debugger->alloc_table.max;
    intern_max     = debugger->stack_trace_string_intern_table.max;
    intern_bytes   = debugger->alloc_table_bytes_allocated_for_stack_traces;
    callsite_bytes = debugger->alloc_table_bytes_allocated_for_heap_callsite_strings;
  }
  DN_TicketMutexEnd(&debugger->alloc_table_mutex);

  DN_TicketMutexBegin(&debugger->mem_list_mutex);
  {
    mem_list_count = debugger->mem_list_table.count;
    mem_list_max   = debugger->mem_list_table.max;
    for (DN_ForItSize(it, DN_GlobalMemListKV, debugger->mem_list_kvs, debugger->mem_list_table.max)) {
      DN_GlobalMemListKV *kv = it.data;
      if (!DN_HTableHashIsValue(kv->hash))
        continue;
      DN_MemList const *mem_list = kv->key;
      sum_blocks      += mem_list->stats.info.blocks;
      sum_allocs      += kv->value.allocs_count;
      sum_label_bytes += mem_list->label.count + 1;
    }
  }
  DN_TicketMutexEnd(&debugger->mem_list_mutex);

  DN_U64 reserve  = DN_ARENA_HEADER_SIZE;
  reserve        += DN_Cast(DN_U64) alloc_max * sizeof(DN_GlobalMemSnapshotPtrData);
  reserve        += DN_Cast(DN_U64) alloc_max * sizeof(void *) * DN_GlobalMemDebuggerAllocType_Count;
  reserve        += DN_Cast(DN_U64) alloc_max * 3; // NOTE: NUL terminators for empty call-site strings.
  reserve        += DN_Cast(DN_U64) intern_max * sizeof(DN_GlobalMemDebuggerStringInternKV);
  reserve        += intern_bytes;
  reserve        += callsite_bytes;
  reserve        += DN_Cast(DN_U64) mem_list_max * sizeof(DN_GlobalMemListSnapshot);
  reserve        += DN_Cast(DN_U64) mem_list_max * sizeof(void *);
  reserve        += sum_blocks * sizeof(DN_MemStats);
  reserve        += sum_allocs * (sizeof(DN_GlobalMemListAllocsByStackTraceKV) + sizeof(void *)) * 3;
  reserve        += sum_label_bytes;
  reserve        += reserve / 4 + DN_Megabytes(1); // NOTE: Margin for alignment, pools and table growth.

  DN_Arena snap = DN_ArenaFromHeap(reserve, DN_Kilobytes(64), DN_MemListFlags_NoGrow, debugger->snapshot_heap, "DN Memory Debugger Snapshot");
  if (!snap.mem) {
    DN_GlobalMemDebuggerReentrancyEnd_();
    return result;
  }
  result.storage = snap;

  // NOTE: Stage one copy of each interned stack trace so alloc/mem-list entries reference a single
  // copy instead of duplicating trace strings per entry. The staged table is a raw copy of the intern
  // kvs with the string pointers patched to point into the snapshot block.
  DN_GlobalMemDebuggerStringInternKV *staged_intern_kvs = NULL;
  DN_HTable                           staged_intern     = DN_ZeroInit;
  DN_TicketMutexBegin(&debugger->alloc_table_mutex);
  {
    if (intern_max) {
      staged_intern_kvs = DN_ArenaNewArrayZ(&snap, DN_GlobalMemDebuggerStringInternKV, intern_max);
      if (staged_intern_kvs) {
        DN_Memcpy(staged_intern_kvs, debugger->stack_trace_string_intern_table_kvs, intern_max * sizeof(*staged_intern_kvs));
        for (DN_ForIndexU(index, intern_max)) {
          if (!DN_HTableHashIsValue(staged_intern_kvs[index].hash))
            continue;
          staged_intern_kvs[index].value.str8 = DN_Str8FromStr8Arena(staged_intern_kvs[index].value.str8, &snap);
        }
        staged_intern        = debugger->stack_trace_string_intern_table;
        staged_intern.kvs    = DN_Cast(void **) &staged_intern_kvs;
        staged_intern.flags &= ~DN_HTableFlags_UsingHeap;
      }
    }

    DN_USize count_req = alloc_count;
    result.count       = 0;
    result.data        = DN_ArenaNewArrayZ(&snap, DN_GlobalMemSnapshotPtrData, count_req);
    if (result.data) {
      for (DN_ForItSize(it, DN_GlobalMemDebuggerKV, debugger->alloc_table_kvs, debugger->alloc_table.max)) {
        DN_GlobalMemDebuggerKV *kv = it.data;
        if (!DN_HTableHashIsValue(kv->hash))
          continue;

        DN_GlobalMemDebuggerPtrData const *alloc = &kv->value;
        if (alloc->flags & DN_GlobalMemDebuggerPtrFlag_Freed) {
          result.freed_count++;
          for (DN_ForIndexU(type, DN_GlobalMemDebuggerAllocType_Count))
            result.freed_bytes[type] += alloc->freed_bytes[type];
          continue;
        }

        DN_GlobalMemSnapshotPtrData *data = DN_PArrayMakeZ(result.data, &result.count, count_req);
        if (!data)
          break;
        data->ptr   = alloc->ptr;
        data->flags = alloc->flags;
        DN_CArrayCopy(data->bytes, alloc->bytes);

        data->call_site = alloc->call_site;
        if (debugger->flags & DN_GlobalMemDebuggerFlags_HeapAllocCallSiteStrings) {
          data->call_site.name     = DN_Str8FromStr8Arena(data->call_site.name, &snap);
          data->call_site.file     = DN_Str8FromStr8Arena(data->call_site.file, &snap);
          data->call_site.function = DN_Str8FromStr8Arena(data->call_site.function, &snap);
        }

        data->stack_trace = DN_GlobalMemSnapshotStagedTrace_(&staged_intern, alloc->stack_trace);
        for (DN_ForIndexU(type, DN_GlobalMemDebuggerAllocType_Count))
          result.active_bytes[type] += data->bytes[type];
      }
    }
  }
  DN_TicketMutexEnd(&debugger->alloc_table_mutex);

  DN_Pool *pool = DN_ArenaNewZ(&snap, DN_Pool);
  if (pool)
    *pool = DN_PoolFromArena(&snap, 0);

  result.mem_lists       = DN_ArenaNewArrayZ(&snap, DN_GlobalMemListSnapshot, mem_list_count);
  result.mem_lists_count = 0;
  if (result.mem_lists) {
    DN_TicketMutexBegin(&debugger->mem_list_mutex);
    for (DN_ForItSize(it, DN_GlobalMemListKV, debugger->mem_list_kvs, debugger->mem_list_table.max)) {
      DN_GlobalMemListKV *kv = it.data;
      if (!DN_HTableHashIsValue(kv->hash))
        continue;
      DN_GlobalMemListSnapshot *snapshot = DN_PArrayMakeZ(result.mem_lists, &result.mem_lists_count, mem_list_count);
      if (!snapshot)
        break;

      DN_MemList const *mem_list = kv->key;
      snapshot->mem_list         = *mem_list;
      snapshot->mem_list.label   = DN_Str8FromStr8Arena(snapshot->mem_list.label, &snap);
      // NOTE: Wasted is the reserved-but-unused space of every block except the current (tail) block,
      // which the bump allocator can never reclaim. Computed here while the blocks are still live.
      snapshot->wasted = mem_list->curr
                  ? (mem_list->stats.info.reserve - mem_list->stats.info.used) - (mem_list->curr->reserve - mem_list->curr->used)
                  : 0;

      // NOTE: Snapshot the block chain (tail -> head) while the blocks are still live.
      DN_USize block_count = 0;
      for (DN_MemBlock const *block = mem_list->curr; block; block = block->prev)
        block_count++;

      snapshot->blocks       = DN_ArenaNewArrayZ(&snap, DN_MemStats, block_count);
      snapshot->blocks_count = 0;
      if (snapshot->blocks) {
        for (DN_MemBlock const *block = mem_list->curr; block; block = block->prev) {
          DN_MemStats *block_stats  = &snapshot->blocks[snapshot->blocks_count++];
          block_stats->info.used    = block->used;
          block_stats->info.commit  = block->commit;
          block_stats->info.reserve = block->reserve;
          block_stats->info.blocks  = 1;
        }
      }

      DN_GlobalMemList *mem_list_entry = &kv->value;
      if (pool) {
        DN_HTableInitArgs table_args    = DN_HTableInitArgsDefault(DN_GlobalMemListAllocsByStackTraceKV, snapshot->allocs_by_stack_trace_kvs, hash, key_stack_trace_hash, value);
        snapshot->allocs_by_stack_trace = DN_HTableInitPoolAssert(table_args, pool, DN_HTableDeallocPoolOnDeinit_No);

        for (DN_TicketMutexScope(&mem_list_entry->alloc_mutex)) {
          for (DN_ForItSize(alloc_it, DN_GlobalMemListAlloc, mem_list_entry->allocs, mem_list_entry->allocs_count)) {
            DN_GlobalMemListAlloc const *alloc           = alloc_it.data;
            DN_U32                                   stack_trace_key = alloc->stack_trace.count
                ? DN_Murmur3Hash(/*seed=*/ 0, alloc->stack_trace.data, DN_Cast(int) alloc->stack_trace.count)
                : DN_GlobalMemDebuggerCallSiteHash_(alloc->call_site);
            DN_HTableAddResult add_result = DN_HTableMake(&snapshot->allocs_by_stack_trace, &stack_trace_key);
            DN_Assert(add_result.success);

            // NOTE: `slot.value` points at the KV's value member, not at the KV itself.
            DN_GlobalMemListAlloc *dest = DN_Cast(DN_GlobalMemListAlloc *) add_result.slot.value;
            if (!add_result.existed) {
              *dest             = *alloc;
              dest->size        = 0;
              dest->alloc_size  = 0;
              dest->hit_count   = 0;
              dest->stack_trace = DN_GlobalMemSnapshotStagedTrace_(&staged_intern, alloc->stack_trace);
            }
            dest->size       += alloc->size;
            dest->alloc_size += alloc->alloc_size;
            dest->hit_count++;
          }
        }

        // NOTE: Flatten the groups into an array sorted by total alloc_size descending for the UI.
        DN_USize group_count    = snapshot->allocs_by_stack_trace.count;
        snapshot->allocs_sorted = DN_ArenaNewArrayZ(&snap, DN_GlobalMemListAllocsByStackTraceKV *, group_count);
        snapshot->allocs_count  = 0;
        if (snapshot->allocs_sorted) {
          for (DN_ForItSize(group_it, DN_GlobalMemListAllocsByStackTraceKV, snapshot->allocs_by_stack_trace_kvs, snapshot->allocs_by_stack_trace.max)) {
            DN_GlobalMemListAllocsByStackTraceKV *group_kv = group_it.data;
            if (!DN_HTableHashIsValue(group_kv->hash))
              continue;
            snapshot->allocs_sorted[snapshot->allocs_count++] = group_kv;
          }
          DN_QSort(snapshot->allocs_sorted, snapshot->allocs_count, NULL, DN_GlobalMemMemListAllocsByStackTraceKVQSortCompareAllocSizeGT);
        }
      }
    }
    DN_TicketMutexEnd(&debugger->mem_list_mutex);
  }

  // NOTE: The reservation is an upper bound, so these should always succeed. They catch a future
  // underestimation of the reservation before it silently produces a truncated snapshot.
  DN_Assert(alloc_count == 0 || result.data != NULL);
  DN_Assert(mem_list_count == 0 || result.mem_lists != NULL);
  DN_Assert(mem_list_count == 0 || pool != NULL);

  // NOTE: Build the sorted pointer arrays the UI uses. They live in the snapshot block too.
  for (DN_ForIndexU(type, DN_GlobalMemDebuggerAllocType_Count)) {
    DN_GlobalMemSnapshotPtrData **ptrs = NULL;
    if (result.count) {
      ptrs = DN_ArenaNewArrayZ(&snap, DN_GlobalMemSnapshotPtrData *, result.count);
      if (ptrs) {
        for (DN_ForIndexU(index, result.count))
          ptrs[index] = &result.data[index];
        DN_GlobalMemDebuggerAllocType sort_type = DN_Cast(DN_GlobalMemDebuggerAllocType) type;
        DN_QSort(ptrs, result.count, &sort_type, DN_GlobalMemSnapshotPtrDataQSortCompareBytesGT);
      }
    }
    result.sorted_ptrs[type] = ptrs;
  }

  if (result.mem_lists_count) {
    DN_GlobalMemListSnapshot **ptrs = DN_ArenaNewArrayZ(&snap, DN_GlobalMemListSnapshot *, result.mem_lists_count);
    if (ptrs) {
      for (DN_ForIndexU(index, result.mem_lists_count))
        ptrs[index] = &result.mem_lists[index];
      DN_QSort(ptrs, result.mem_lists_count, NULL, DN_GlobalMemMemListSnapshotQSortCompareCommitGT);
    }
    result.sorted_mem_lists = ptrs;
  }

  DN_GlobalMemDebuggerReentrancyEnd_();
  return result;
}

DN_API void DN_GlobalMemSnapshotFree(DN_GlobalMemSnapshot *snapshot)
{
  if (!snapshot || !snapshot->storage.mem)
    return;
  DN_ArenaDeinit(&snapshot->storage);
  *snapshot = DN_ZeroInit;
}

DN_API bool DN_GlobalMemMemListSnapshotQSortCompareCommitGT(void const *lhs, void const *rhs, void *user_context)
{
  (void)user_context;
  DN_GlobalMemListSnapshot const *lhs_it = *DN_Cast(DN_GlobalMemListSnapshot const * const *) lhs;
  DN_GlobalMemListSnapshot const *rhs_it = *DN_Cast(DN_GlobalMemListSnapshot const * const *) rhs;
  bool                                  result = lhs_it->mem_list.stats.info.commit > rhs_it->mem_list.stats.info.commit;
  return result;
}

DN_API bool DN_GlobalMemMemListAllocsByStackTraceKVQSortCompareAllocSizeGT(void const *lhs, void const *rhs, void *user_context)
{
  (void)user_context;
  DN_GlobalMemListAllocsByStackTraceKV const *lhs_it = *DN_Cast(DN_GlobalMemListAllocsByStackTraceKV const * const *) lhs;
  DN_GlobalMemListAllocsByStackTraceKV const *rhs_it = *DN_Cast(DN_GlobalMemListAllocsByStackTraceKV const * const *) rhs;
  bool                                             result = lhs_it->value.alloc_size > rhs_it->value.alloc_size;
  return result;
}

DN_API bool DN_GlobalMemSnapshotPtrDataQSortComparePtrLT(void const *lhs, void const *rhs, void *user_context)
{
  (void)user_context;
  DN_GlobalMemSnapshotPtrData const *lhs_it = DN_Cast(DN_GlobalMemSnapshotPtrData *) lhs;
  DN_GlobalMemSnapshotPtrData const *rhs_it = DN_Cast(DN_GlobalMemSnapshotPtrData *) rhs;
  bool                               result = DN_Cast(DN_UPtr) lhs_it->ptr < DN_Cast(DN_UPtr) rhs_it->ptr;
  return result;
}

DN_API bool DN_GlobalMemSnapshotPtrDataQSortCompareBytesLT(void const *lhs, void const *rhs, void *user_context)
{
  DN_GlobalMemSnapshotPtrData const *lhs_it = *DN_Cast(DN_GlobalMemSnapshotPtrData * const *) lhs;
  DN_GlobalMemSnapshotPtrData const *rhs_it = *DN_Cast(DN_GlobalMemSnapshotPtrData * const *) rhs;
  DN_GlobalMemDebuggerAllocType      type   = *DN_Cast(DN_GlobalMemDebuggerAllocType *) user_context;
  bool                               result =  lhs_it->bytes[type] < rhs_it->bytes[type];
  return result;
}

DN_API bool DN_GlobalMemSnapshotPtrDataQSortCompareBytesGT(void const *lhs, void const *rhs, void *user_context)
{
  DN_GlobalMemSnapshotPtrData const *lhs_it = *DN_Cast(DN_GlobalMemSnapshotPtrData * const *) lhs;
  DN_GlobalMemSnapshotPtrData const *rhs_it = *DN_Cast(DN_GlobalMemSnapshotPtrData * const *) rhs;
  DN_GlobalMemDebuggerAllocType      type   = *DN_Cast(DN_GlobalMemDebuggerAllocType *) user_context;
  bool                               result = lhs_it->bytes[type] > rhs_it->bytes[type];
  return result;
}

DN_API void DN_GlobalMemDebuggerAlloc_(DN_GlobalMemDebugger *debugger, void *ptr, DN_USize reserve, DN_USize commit, bool leak_permitted, DN_CallSite call_site)
{
  if (!ptr || !debugger)
    return;

  // NOTE: Fast path. Stack-trace capture is expensive, so avoid it entirely when tracking is
  // already off. This is re-checked again after the capture below to handle concurrent shutdown.
  if (!debugger->enabled)
    return;
  if (!debugger->alloc_table.kvs)
    return;
  if (!DN_GlobalMemDebuggerReentrancyBegin_())
    return;

  // NOTE: Capture and string-intern the stack-trace before taking the alloc table lock (the intern
  // table is guarded by it internally).
  DN_Str8 stack_trace = DN_GlobalMemDebuggerStackTraceNow_(debugger, 3 /*skip*/);

  DN_TicketMutexBegin(&debugger->alloc_table_mutex);

  // NOTE: The trace must be captured before this lock because StackTraceNow_ interns through this
  // same mutex. Shutdown clears the enabled flag before resetting, so a capture that raced with
  // shutdown must release its interned trace and bail instead of being recorded in the new session.
  if (!debugger->enabled) {
    DN_GlobalMemDebuggerStackTraceStringInternDel_(debugger, stack_trace);
    DN_TicketMutexEnd(&debugger->alloc_table_mutex);
    DN_GlobalMemDebuggerReentrancyEnd_();
    return;
  }

  DN_HTable*         alloc_table = &debugger->alloc_table;
  DN_UPtr            uptr        = DN_Cast(DN_UPtr)ptr;
  DN_HTableAddResult alloc_entry = DN_HTableMake(alloc_table, &uptr);
  DN_Assert(alloc_entry.success);

  DN_GlobalMemDebuggerPtrData* alloc       = DN_Cast(DN_GlobalMemDebuggerPtrData *)alloc_entry.slot.value;
  if (alloc_entry.existed) {
    if ((alloc->flags & DN_GlobalMemDebuggerPtrFlag_Freed) == 0) {
      DN_Str8x32 alloc_size     = DN_Str8x32FromByteCountU64Auto(alloc->bytes[DN_GlobalMemDebuggerAllocType_Commit]);
      DN_Str8x32 new_alloc_size = DN_Str8x32FromByteCountU64Auto(commit);
      DN_AssertAlwaysF(
          alloc->flags & DN_GlobalMemDebuggerPtrFlag_Freed,
          "This pointer is already in the leak tracker, however it has not been freed yet. This "
          "same pointer is being ask to be tracked twice in the allocation table, e.g. one if its "
          "previous free calls has not being marked freed with an equivalent call to "
          "DN_GlobalMemDebuggerDealloc()\n"
          "\n"
          "The pointer (0x%p) originally allocated %.*s at:\n"
          "\n"
          "%.*s\n"
          "\n"
          "The pointer is allocating %.*s again at:\n"
          "\n"
          "%.*s\n",
          ptr,
          DN_Str8PrintFmt(alloc_size),
          DN_Str8PrintFmt(alloc->stack_trace),
          DN_Str8PrintFmt(new_alloc_size),
          DN_Str8PrintFmt(stack_trace));
    }

    // NOTE: Pointer was reused, clean up the prior entry. The interned stack-trace strings are
    // released by the intern-table decrement below.

    // NOTE: Strings inside the callsite are c-string literals stored in the data segment. So no deep
    // copy is needed. But if you are dynamically loading and unloading libraries at runtime then
    // these c-strings can become pointers to wiped memory once unloaded. The user can specify a flag
    // to heap allocate these strings.
    if (debugger->flags & DN_GlobalMemDebuggerFlags_HeapAllocCallSiteStrings) {
      DN_GlobalMemDebuggerCallsiteHeapBytesDel_(debugger, alloc->call_site);
      if (alloc->call_site.name.count)
        DN_HeapDealloc(&debugger->heap, alloc->call_site.name.data,     alloc->call_site.name.count + 1);
      if (alloc->call_site.file.count)
        DN_HeapDealloc(&debugger->heap, alloc->call_site.file.data,     alloc->call_site.file.count + 1);
      if (alloc->call_site.function.count)
        DN_HeapDealloc(&debugger->heap, alloc->call_site.function.data, alloc->call_site.function.count + 1);
    }

    DN_GlobalMemDebuggerStackTraceStringInternDel_(debugger, alloc->stack_trace);
    DN_GlobalMemDebuggerStackTraceStringInternDel_(debugger, alloc->freed_stack_trace);
    *alloc = DN_Literal(DN_GlobalMemDebuggerPtrData)DN_ZeroInit;
  }

  alloc->ptr                                          = ptr;
  alloc->bytes[DN_GlobalMemDebuggerAllocType_Reserve] = reserve;
  alloc->bytes[DN_GlobalMemDebuggerAllocType_Commit]  = commit;
  alloc->stack_trace                                  = stack_trace;
  alloc->call_site                                    = call_site;

  if (debugger->flags & DN_GlobalMemDebuggerFlags_HeapAllocCallSiteStrings) {
    DN_Allocator heap_allocator = DN_AllocatorFromHeap(&debugger->heap);
    alloc->call_site.name       = DN_Str8FromStr8Allocator(alloc->call_site.name, heap_allocator);
    alloc->call_site.file       = DN_Str8FromStr8Allocator(alloc->call_site.file, heap_allocator);
    alloc->call_site.function   = DN_Str8FromStr8Allocator(alloc->call_site.function, heap_allocator);
    DN_GlobalMemDebuggerCallsiteHeapBytesAdd_(debugger, alloc->call_site);
  }

  alloc->flags |= leak_permitted ? DN_GlobalMemDebuggerPtrFlag_LeakPermitted : 0;
  DN_TicketMutexEnd(&debugger->alloc_table_mutex);
  DN_GlobalMemDebuggerReentrancyEnd_();
}

DN_API void DN_GlobalMemDebuggerDealloc_(DN_GlobalMemDebugger *debugger, void *ptr)
{
  if (!ptr || !debugger)
    return;
  if (!debugger->enabled)
    return;
  if (!debugger->alloc_table.kvs)
    return;
  if (!DN_GlobalMemDebuggerReentrancyBegin_())
    return;

  DN_HTable* alloc_table = &debugger->alloc_table;
  DN_UPtr    uptr        = DN_Cast(DN_UPtr)ptr;

  // NOTE: If we do not have a complete view of allocations, avoid capturing a stack trace for a
  // pointer that we are going to ignore anyway.
  if (DN_BitIsNotSet(debugger->flags, DN_GlobalMemDebuggerFlags_AssertOnUntrackedDeallocs)) {
    DN_TicketMutexBegin(&debugger->alloc_table_mutex);
    bool known = DN_HTableValueFromFind(alloc_table, &uptr) != NULL;
    DN_TicketMutexEnd(&debugger->alloc_table_mutex);
    if (!known) {
      DN_GlobalMemDebuggerReentrancyEnd_();
      return;
    }
  }

  // NOTE: Capture and string-intern the stack-trace before taking the alloc table lock (the intern
  // table is guarded by it internally).
  DN_Str8 stack_trace = DN_GlobalMemDebuggerStackTraceNow_(debugger, 3 /*skip*/);

  DN_TicketMutexBegin(&debugger->alloc_table_mutex);

  DN_GlobalMemDebuggerPtrData* alloc = DN_Cast(DN_GlobalMemDebuggerPtrData *)DN_HTableValueFromFind(alloc_table, &uptr);
  if (!alloc && DN_BitIsNotSet(debugger->flags, DN_GlobalMemDebuggerFlags_AssertOnUntrackedDeallocs)) {
    DN_TicketMutexEnd(&debugger->alloc_table_mutex);
    DN_GlobalMemDebuggerReentrancyEnd_();
    return;
  }
  DN_AssertAlwaysF(alloc,
                   "Allocated pointer can not be removed as it does not exist in the "
                   "allocation table. When this memory was allocated, the pointer was "
                   "not added to the allocation table [ptr=%p]",
                   ptr);
  if (!alloc) {
    DN_TicketMutexEnd(&debugger->alloc_table_mutex);
    DN_GlobalMemDebuggerReentrancyEnd_();
    return;
  }

  if (alloc->flags & DN_GlobalMemDebuggerPtrFlag_Freed) {
    DN_Str8x32 freed_size = DN_Str8x32FromByteCountU64Auto(alloc->freed_bytes[DN_GlobalMemDebuggerAllocType_Commit]);
    DN_AssertAlwaysF((alloc->flags & DN_GlobalMemDebuggerPtrFlag_Freed) == 0,
                   "Double free detected, pointer to free was already marked "
                   "as freed. Either the pointer was reallocated but not "
                   "traced, or, the pointer was freed twice.\n"
                   "\n"
                   "The pointer (0x%p) originally allocated %.*s at:\n"
                   "\n"
                   "%.*s\n"
                   "\n"
                   "The pointer was freed at:\n"
                   "\n"
                   "%.*s\n"
                   "\n"
                   "The pointer is being freed again at:\n"
                   "\n"
                   "%.*s\n",
                   ptr,
                   DN_Str8PrintFmt(freed_size),
                   DN_Str8PrintFmt(alloc->stack_trace),
                   DN_Str8PrintFmt(alloc->freed_stack_trace),
                   DN_Str8PrintFmt(stack_trace));
  }

  DN_Assert(alloc->freed_stack_trace.count == 0);
  alloc->flags |= DN_GlobalMemDebuggerPtrFlag_Freed;
  for (DN_ForIndexU(type, DN_GlobalMemDebuggerAllocType_Count))
    alloc->freed_bytes[type] = alloc->bytes[type];
  alloc->freed_stack_trace = stack_trace;
  DN_TicketMutexEnd(&debugger->alloc_table_mutex);
  DN_GlobalMemDebuggerReentrancyEnd_();
}

DN_API void DN_GlobalMemDebuggerDump_(DN_GlobalMemDebugger *debugger)
{
  if (!debugger || !debugger->enabled)
    return;
  if (!DN_GlobalMemDebuggerReentrancyBegin_())
    return;

  DN_U64 leak_count   = 0;
  DN_U64 leaked_bytes = 0;
  for (DN_ForItSize(it, DN_GlobalMemDebuggerKV, debugger->alloc_table_kvs, debugger->alloc_table.max)) {
    DN_GlobalMemDebuggerKV *kv = it.data;
    if (!DN_HTableHashIsValue(kv->hash))
      continue;

    DN_GlobalMemDebuggerPtrData *alloc = &kv->value;
    bool          alloc_leaked   = (alloc->flags & DN_GlobalMemDebuggerPtrFlag_Freed) == 0;
    bool          leak_permitted = (alloc->flags & DN_GlobalMemDebuggerPtrFlag_LeakPermitted);
    if (alloc_leaked && !leak_permitted) {
      leaked_bytes += alloc->bytes[DN_GlobalMemDebuggerAllocType_Reserve];
      leak_count++;
      DN_Str8x32 reserve_size = DN_Str8x32FromByteCountU64Auto(alloc->bytes[DN_GlobalMemDebuggerAllocType_Reserve]);
      DN_Str8x32 commit_size = DN_Str8x32FromByteCountU64Auto(alloc->bytes[DN_GlobalMemDebuggerAllocType_Commit]);
      DN_LogWarningF(
          "Pointer (0x%p) leaked %.*s (commit: %.*s) at:\n"
          "%.*s",
          alloc->ptr,
          DN_Str8PrintFmt(reserve_size),
          DN_Str8PrintFmt(commit_size),
          DN_Str8PrintFmt(alloc->stack_trace));
    }
  }

  if (leak_count) {
    DN_Str8x32 leak_size = DN_Str8x32FromByteCountU64Auto(leaked_bytes);
    DN_LogWarningF("There were %I64u leaked allocations totalling %.*s", leak_count, DN_Str8PrintFmt(leak_size));
  }

  DN_GlobalMemDebuggerReentrancyEnd_();
}

#if DN_WITH_OS
#if defined(DN_PLATFORM_POSIX)
#include <sys/sysinfo.h> // get_nprocs
#include <unistd.h>      // getpagesize
#endif

DN_API DN_Str8 DN_Os_Str8FromStr8BuilderHeap(DN_Str8Builder const *builder)
{
  DN_Str8 result = DN_ZeroInit;
  if (!builder || builder->string_size <= 0 || builder->count <= 0)
    return result;

  result.data = DN_Cast(char *) DN_Os_MemAlloc(builder->string_size + 1, DN_ZMem_No);
  if (!result.data)
    return result;

  for (DN_Str8Link *link = builder->head; link; link = link->next) {
    DN_Memcpy(result.data + result.count, link->string.data, link->string.count);
    result.count += link->string.count;
  }

  result.data[result.count] = 0;
  DN_Assert(result.count == builder->string_size);
  return result;
}

DN_API void DN_Os_LogPrintFV(DN_LogTypeParam type, void *user_data, DN_CallSite call_site, DN_LogFlags flags, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_OsCore *os       = DN_Cast(DN_OsCore *)user_data;
  DN_OsLogger *logger = &os->logger;
  DN_Os_LoggerFV(logger, type, call_site, flags, fmt, args);
}

DN_API void DN_Os_LogPrintF(DN_LogTypeParam type, void *user_data, DN_CallSite call_site, DN_LogFlags flags, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Os_LogPrintFV(type, user_data, call_site, flags, fmt, args);
  va_end(args);
}

static void DN_Os_LoggerSetFilePathNoMutex_(DN_OsLogger *logger, DN_Pool *pool, DN_Str8 file_path)
{
  if (logger->file_path.data) {
    DN_AssertF(DN_MemListOwnsPtr(pool->arena->mem, logger->file_path.data),
               "If there's a pre-existing file path set in the logger, it must be deallocated by "
               " the caller and cleared. If it has been previously allocated with the exact same "
               " pool was allocated with the same pool then we will deallocate it for you.");
    DN_PoolDealloc(pool, logger->file_path.data);
    logger->file_path = DN_Literal(DN_Str8)DN_ZeroInit;
  }
  DN_Os_FileClose(&logger->file);
  logger->file_path = DN_Str8PathFmtOsPool(pool, "%.*s", DN_Str8PrintFmt(file_path)).value;

  // NOTE: Clear the sticky file error flag if it was set
  logger->flags &= ~DN_OsLoggerFlags_FileError;
}

DN_API void DN_Os_LoggerSetFilePath(DN_OsLogger *logger, DN_Pool *pool, DN_Str8 file_path)
{
  DN_TicketMutexBegin(&logger->file_mutex);
  DN_Os_LoggerSetFilePathNoMutex_(logger, pool, file_path);
  DN_TicketMutexEnd(&logger->file_mutex);
}

static void DN_Os_DoLogFileSetupAndRotation_(DN_OsLogger *logger)
{
  DN_TcScratch scratch = DN_TcScratchBeginArena(NULL, 0);
  DN_Str8 error        = DN_ZeroInit;
  DN_TicketMutexBegin(&logger->file_mutex);
  if (logger->flags & DN_OsLoggerFlags_File) {

    // NOTE: Set a default file path to log to if it's not been set yet
    if (logger->file_path.count == 0) {
      DN_Str8      exe_dir           = DN_Os_ExeDir(&scratch.arena);
      DN_Str8      default_file_path = DN_Str8PathFmtOsArena(&scratch.arena, "%.*s/dn.log", DN_Str8PrintFmt(exe_dir)).value;
      DN_Os_LoggerSetFilePathNoMutex_(logger, DN_TcMainPool(), default_file_path);
    }

    // NOTE Rotate the log file if the criteria is met
    if (DN_BitIsNotSet(logger->flags, DN_OsLoggerFlags_FileError) && logger->rotate_every_n_bytes && logger->rotate_count) {
      DN_Assert(logger->file_path.count);
      DN_Assert(logger->rotate_every_n_bytes > 0);

      DN_OsPathInfo file_info = DN_Os_PathInfo(logger->file_path);
      bool needs_rotate       = file_info.size >= logger->rotate_every_n_bytes;
      if (needs_rotate) {
        DN_Os_FileClose(&logger->file);
        DN_Os_FileRotate(logger->file_path, logger->rotate_count, DN_Str8Lit("."), DN_OsFileRotateFlags_Nil);
      }

      // NOTE: After rotating, check the file size of the log file we will write to again. If the
      // file size is still greater than the rotate size, then there was an error when we
      // attempted to rotate the logs. Set the sticky file flag error to disable to logger and
      // inform the user.
      if (needs_rotate) {
        DN_OsPathInfo recheck_file_info = DN_Os_PathInfo(logger->file_path);
        if (recheck_file_info.size >= logger->rotate_every_n_bytes) {
          logger->flags |= DN_OsLoggerFlags_FileError;
          error          = DN_Str8FmtArena(&scratch.arena, "Rotating of log files failed at (%.*s). Logging to disk is disabled", DN_Str8PrintFmt(logger->file_path));
        }
      }
    }

    // NOTE: Open the file requested by the logger if it hasn't been opened yet
    if (DN_BitIsNotSet(logger->flags, DN_OsLoggerFlags_FileError)) {
      if (!logger->file.handle && !logger->file.error) {
        DN_OsPathInfo file_path_info  = DN_Os_PathInfo(logger->file_path);
        if (file_path_info.exists && file_path_info.type != DN_OsPathInfoType_File) {
          logger->flags |= DN_OsLoggerFlags_FileError;
          error          = DN_Str8FmtArena(&scratch.arena, "File path to log to (%.*s) exists but is not a writable file. Logging to disk is disabled.", DN_Str8PrintFmt(logger->file_path));
        }

        if (DN_BitIsNotSet(logger->flags, DN_OsLoggerFlags_FileError))
          logger->file = DN_Os_FileOpen(logger->file_path, DN_OsFileOpen_OpenAlways, DN_OsFileAccess_AppendOnly, NULL);
      }
    }

    // NOTE: Set the sticky error flag on the file if opening failed. The sticky flag ensures we
    // only notify the user once of a file open failure per unique base file path
    if (DN_BitIsNotSet(logger->flags, DN_OsLoggerFlags_FileError)) {
      if (logger->file.error) {
        logger->flags |= DN_OsLoggerFlags_FileError;
        error          = DN_Str8FmtArena(&scratch.arena, "Failed to open file (%.*s) for logging. Logging to disk is disabled", DN_Str8PrintFmt(logger->file_path));
      }
    }
  }
  DN_TicketMutexEnd(&logger->file_mutex);

  // NOTE: Error is logged outside of the mutex since logging will recurse back into the OS logger
  if (error.count)
    DN_LogWarningF("%.*s", DN_Str8PrintFmt(error));
  DN_TcScratchEnd(&scratch);
}

DN_API void DN_Os_LoggerFV(DN_OsLogger *logger, DN_LogTypeParam type, DN_CallSite call_site, DN_LogFlags flags, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_Os_DoLogFileSetupAndRotation_(logger);
  bool print_prefix                          = DN_BitIsNotSet(flags, DN_LogFlags_NoPrefix);
  char             prefix_buffer[128]        = DN_ZeroInit;
  DN_LogPrefixSize prefix_size               = DN_ZeroInit;
  char             prefix_colour_buffer[128] = DN_ZeroInit;
  DN_LogPrefixSize prefix_colour_size        = DN_ZeroInit;
  if (print_prefix) {
    // NOTE: Generate 2 variants of the style (colour and colour-less) for printing the prefix of
    // the log line
    DN_LogStyle style_colour = DN_ZeroInit;
    style_colour.bold        = DN_LogBold_Yes;
    style_colour.colour      = true;
    if (type.is_u32_enum) {
      switch (type.u32) {
        case DN_LogType_Debug:   style_colour.colour = false; style_colour.bold = DN_LogBold_No; break;
        case DN_LogType_Info:    style_colour.g = 0x87; style_colour.b = 0xff; break;
        case DN_LogType_Warning: style_colour.r = 0xff; style_colour.g = 0xff; break;
        case DN_LogType_Error:   style_colour.r = 0xff;                        break;
      }
    }

    DN_LogStyle style = style_colour;
    style.colour      = false;

    // NOTE: Build the log prefix
    DN_Date    os_date  = DN_Os_DateLocalTimeNow();
    DN_LogDate log_date = DN_ZeroInit;
    log_date.year       = os_date.year;
    log_date.month      = os_date.month;
    log_date.day        = os_date.day;
    log_date.hour       = os_date.hour;
    log_date.minute     = os_date.minutes;
    log_date.second     = os_date.seconds;
    prefix_size         = DN_LogMakePrefix(style, type, call_site, log_date, prefix_buffer, DN_ArrayCountU(prefix_buffer));
    prefix_colour_size  = DN_LogMakePrefix(style_colour, type, call_site, log_date, prefix_colour_buffer, DN_ArrayCountU(prefix_colour_buffer));
  }

  // NOTE: Log to disk. Note that a file handle that error-ed is a no-op in these functions so no
  // extra branching is needed to handle that.
  va_list args_copy;
  va_copy(args_copy, args);
  DN_TicketMutexBegin(&logger->file_mutex);
  {
    if (print_prefix) {
      DN_Os_FileWrite(&logger->file, DN_Str8FromPtr(prefix_buffer, prefix_size.count), NULL);
      DN_Os_FileWriteF(&logger->file, NULL, "%*s ", DN_Cast(int) prefix_size.padding, "");
    }
    DN_Os_FileWriteFV(&logger->file, NULL, fmt, args_copy);
    if (!DN_BitIsSet(flags, DN_LogFlags_NoNewLine))
      DN_Os_FileWrite(&logger->file, DN_Str8Lit("\n"), NULL);
  }
  DN_TicketMutexEnd(&logger->file_mutex);
  va_end(args_copy);

  DN_TicketMutexBegin(&logger->mutex);
  if (DN_BitIsNotSet(logger->flags, DN_OsLoggerFlags_NoOutput)) {
    if (print_prefix) {
      if (DN_BitIsSet(logger->flags, DN_OsLoggerFlags_NoColour))
        DN_Os_PrintF(DN_OsPrintDest_Err, "%.*s%*s ", DN_Cast(int) prefix_size.count, prefix_buffer, DN_Cast(int) prefix_size.padding, "");
      else
        DN_Os_PrintF(DN_OsPrintDest_Err, "%.*s%*s ", DN_Cast(int) prefix_colour_size.count, prefix_colour_buffer, DN_Cast(int) prefix_colour_size.padding, "");
    }

    if (DN_BitIsSet(flags, DN_LogFlags_NoNewLine))
      DN_Os_PrintFV(DN_OsPrintDest_Err, fmt, args);
    else
      DN_Os_PrintLnFV(DN_OsPrintDest_Err, fmt, args);
  }
  DN_TicketMutexEnd(&logger->mutex);
}

DN_API void DN_Os_LoggerF(DN_OsLogger *logger, DN_LogTypeParam type, DN_CallSite call_site, DN_LogFlags flags, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Os_LoggerFV(logger, type, call_site, flags, fmt, args);
  va_end(args);
}

DN_API void DN_Os_SetLogPrintFuncToOS()
{
  DN_Core *dn = DN_Get();
  DN_LogSetPrintFunc(DN_Os_LogPrintFV, &dn->os);
}

DN_API void *DN_Os_HeapBasicAlloc(DN_USize size)
{
  void *result = DN_Os_MemAlloc(size, DN_ZMem_Yes);
  return result;
}

DN_API void DN_Os_HeapBasicDealloc(void *ptr, DN_USize size)
{
  DN_Os_MemDealloc(ptr, size);
}

DN_API DN_Heap DN_Os_HeapInitBasic()
{
  DN_Heap result = DN_HeapInitBasic(DN_Os_HeapBasicAlloc, DN_Os_HeapBasicDealloc);
  return result;
}

DN_API DN_Heap DN_Os_HeapInitVirtual()
{
  DN_Core *dn = DN_Get();
  DN_Assert(dn->init_flags & DN_InitFlags_OS);
  DN_Assert(dn->os.page_size);
  DN_Heap result = DN_HeapInitVirtual(dn->os.page_size, DN_Os_MemReserve, DN_Os_MemCommit, DN_Os_MemRelease);
  return result;
}

DN_API DN_Heap DN_Os_HeapInitDefault()
{
  DN_Heap result = DN_ZeroInit;
  #if defined(DN_PLATFORM_EMSCRIPTEN)
    result = DN_Os_HeapInitBasic();
  #else
    result = DN_Os_HeapInitVirtual();
  #endif
  return result;
}

DN_API DN_Arena DN_Os_ArenaFromHeapVirtualCallSite(DN_U64 reserve, DN_U64 commit, DN_MemListFlags flags, DN_CallSite call_site)
{
  DN_Heap heap    = DN_Os_HeapInitVirtual();
  DN_Arena result = DN_ArenaFromHeapCallSite(reserve, commit, flags, heap, call_site);
  return result;
}

DN_API DN_Arena DN_Os_ArenaFromHeapBasicCallSite(DN_U64 size, DN_MemListFlags flags, DN_CallSite call_site)
{
  DN_Heap heap    = DN_Os_HeapInitBasic();
  DN_Arena result = DN_ArenaFromHeapCallSite(/*reserve=*/ size, /*commit=*/ size, flags, heap, call_site);
  return result;
}

// NOTE: Date
DN_API DN_Str8x32 DN_Os_DateLocalTimeStr8(DN_Date time, char date_seperator, char hms_seperator)
{
  DN_Str8x32 result = DN_Str8x32FromFmt("%hu%c%02hhu%c%02hhu %02hhu%c%02hhu%c%02hhu",
                                        time.year,
                                        date_seperator,
                                        time.month,
                                        date_seperator,
                                        time.day,
                                        time.hour,
                                        hms_seperator,
                                        time.minutes,
                                        hms_seperator,
                                        time.seconds);
  return result;
}

DN_API DN_Str8x32 DN_Os_DateLocalTimeStr8Now(char date_seperator, char hms_seperator)
{
  DN_Date    time   = DN_Os_DateLocalTimeNow();
  DN_Str8x32 result = DN_Os_DateLocalTimeStr8(time, date_seperator, hms_seperator);
  return result;
}

DN_API DN_Str8 DN_Os_ExeDir(DN_Arena *arena)
{
  DN_Str8 result = DN_ZeroInit;
  if (!arena)
    return result;
  DN_TcScratch        scratch      = DN_TcScratchBeginArena(&arena, 1);
  DN_Str8             exe_path     = DN_Os_ExePath(&scratch.arena);
  DN_Str8             seperators[] = {DN_Str8Lit("/"), DN_Str8Lit("\\")};
  DN_Str8BSplitResult split        = DN_Str8BSplitLastArray(exe_path, seperators, DN_ArrayCountU(seperators));
  result                           = DN_Str8FromStr8Arena(split.lhs, arena);
  DN_TcScratchEnd(&scratch);
  return result;
}

DN_API void DN_Os_OpenInDefaultApp(DN_Str8 url)
{
  #if defined(DN_PLATFORM_WIN32)
  DN_TcScratch scratch = DN_TcScratchBeginArena(NULL, 0);
  DN_Str16 url16       = DN_Os_W32Str16FromStr8Arena(&scratch.arena, url);
  ShellExecuteW(0, L"open", (WCHAR *)url16.data, 0, 0, SW_SHOWNORMAL);
  DN_TcScratchEnd(&scratch);
  #else
  (void)url;
  DN_AssertInvalidCodePathF("Unimplemented");
  #endif
}

DN_API bool DN_Os_OnceEveryS(DN_U64 *next_tick, DN_U64 interval_s)
{
  DN_U64 now_ticks         = DN_Os_PerfCounterNow();
  DN_U64 interval_as_ticks = interval_s * DN_Os_PerfCounterFrequency();
  bool result              = DN_OnceEveryTick(next_tick, now_ticks, interval_as_ticks);
  return result;
}

DN_API DN_F64 DN_Os_PerfCounterS(uint64_t begin, uint64_t end)
{
  uint64_t frequency = DN_Os_PerfCounterFrequency();
  uint64_t ticks     = end - begin;
  DN_F64   result    = ticks / DN_Cast(DN_F64) frequency;
  return result;
}

DN_API DN_F64 DN_Os_PerfCounterMs(uint64_t begin, uint64_t end)
{
  uint64_t frequency = DN_Os_PerfCounterFrequency();
  uint64_t ticks     = end - begin;
  DN_F64   result    = (ticks * 1000) / DN_Cast(DN_F64) frequency;
  return result;
}

DN_API DN_F64 DN_Os_PerfCounterUs(uint64_t begin, uint64_t end)
{
  uint64_t frequency = DN_Os_PerfCounterFrequency();
  uint64_t ticks     = end - begin;
  DN_F64   result    = (ticks * 1000000) / DN_Cast(DN_F64) frequency;
  return result;
}

DN_API DN_F64 DN_Os_PerfCounterNs(uint64_t begin, uint64_t end)
{
  uint64_t frequency = DN_Os_PerfCounterFrequency();
  uint64_t ticks     = end - begin;
  DN_F64   result    = (ticks * 1000000000) / DN_Cast(DN_F64) frequency;
  return result;
}

DN_API DN_OsTimer DN_Os_TimerBegin()
{
  DN_OsTimer result = DN_ZeroInit;
  result.start      = DN_Os_PerfCounterNow();
  return result;
}

DN_API void DN_Os_TimerEnd(DN_OsTimer *timer)
{
  timer->end = DN_Os_PerfCounterNow();
}

DN_API DN_F64 DN_Os_TimerS(DN_OsTimer timer)
{
  DN_F64 result = DN_Os_PerfCounterS(timer.start, timer.end);
  return result;
}

DN_API DN_F64 DN_Os_TimerMs(DN_OsTimer timer)
{
  DN_F64 result = DN_Os_PerfCounterMs(timer.start, timer.end);
  return result;
}

DN_API DN_F64 DN_Os_TimerUs(DN_OsTimer timer)
{
  DN_F64 result = DN_Os_PerfCounterUs(timer.start, timer.end);
  return result;
}

DN_API DN_F64 DN_Os_TimerNs(DN_OsTimer timer)
{
  DN_F64 result = DN_Os_PerfCounterNs(timer.start, timer.end);
  return result;
}

DN_API DN_U64 DN_Os_EstimateTscPerSecond(DN_U64 duration_ms_to_gauge_tsc_frequency)
{
  DN_U64 os_frequency      = DN_Os_PerfCounterFrequency();
  DN_U64 os_target_elapsed = duration_ms_to_gauge_tsc_frequency * os_frequency / 1000ULL;
  DN_U64 tsc_begin         = DN_CpuTscNow();
  DN_U64 result            = 0;
  if (tsc_begin) {
    DN_U64 os_elapsed = 0;
    for (uint64_t os_begin = DN_Os_PerfCounterNow(); os_elapsed < os_target_elapsed;)
      os_elapsed = DN_Os_PerfCounterNow() - os_begin;
    DN_U64 tsc_end     = DN_CpuTscNow();
    DN_U64 tsc_elapsed = tsc_end - tsc_begin;
    result             = tsc_elapsed / os_elapsed * os_frequency;
  }
  return result;
}

DN_API bool DN_Os_FileRotate(DN_Str8 base_file_path, DN_USize rotate_count, DN_Str8 suffix, DN_OsFileRotateFlags flags)
{
  // NOTE: Loop through all the rotated files from [rotate_count-1..0]. The rotated file at
  // `rotate_count-1` (if it exists) gets deleted and `rotate_count-2` gets moved into
  // `rotate_count-1` and so forth.
  bool result  = true;
  if (rotate_count) {
    if (rotate_count == 1) {
      // NOTE: Rotate count of 1 just means that the base file should be deleted essentially unless
      // the keep base flag is set.
      if (DN_BitIsNotSet(flags, DN_OsFileRotateFlags_KeepBaseFile))
        DN_Os_PathDelete(base_file_path);
    } else {
      DN_TcScratch scratch = DN_TcScratchBeginArena(NULL, 0);
      for (DN_USize offset = 0; offset < (rotate_count - 1); offset++) {
        DN_USize const file_index      = rotate_count - (offset + 1);
        bool           last_file_index = file_index - 1 == 0;
        DN_AssertF(file_index != 0, "This index should never hits zero, we iterate in reverse and stop 1 before the last one");

        DN_Str8       file_path           = DN_Str8FmtArena(&scratch.arena, "%.*s%.*s%zu", DN_Str8PrintFmt(base_file_path), DN_Str8PrintFmt(suffix), file_index);
        DN_Str8       prev_file_path      = last_file_index ? base_file_path : DN_Str8FmtArena(&scratch.arena, "%.*s%.*s%zu", DN_Str8PrintFmt(base_file_path), DN_Str8PrintFmt(suffix), file_index - 1);
        DN_OsPathInfo file_path_info      = DN_Os_PathInfo(file_path);
        DN_OsPathInfo prev_file_path_info = DN_Os_PathInfo(prev_file_path);

        if (file_path_info.type == DN_OsPathInfoType_Directory || prev_file_path_info.type == DN_OsPathInfoType_Directory) {
          result = false;
          break;
        }

        if (prev_file_path_info.exists) {
          if (last_file_index && (flags & DN_OsFileRotateFlags_KeepBaseFile))
            result &= DN_Os_FileCopy(prev_file_path, file_path, /*overwrite=*/true, NULL);
          else
            result &= DN_Os_FileMove(prev_file_path, file_path, /*overwrite=*/true, NULL);
        }
      }
      DN_TcScratchEnd(&scratch);
    }
  }
  return result;
}

DN_API bool DN_Os_FileWrite(DN_OsFile *file, DN_Str8 buffer, DN_ErrSink *error)
{
  bool result = DN_Os_FileWritePtr(file, buffer.data, buffer.count, error);
  return result;
}

typedef struct DN_OsFileWriteChunker_ DN_OsFileWriteChunker_;
struct DN_OsFileWriteChunker_
{
  DN_ErrSink *err;
  DN_OsFile  *file;
  bool        success;
};

static char *DN_Os_FileWriteChunker_(const char *buf, void *user, int len)
{
  DN_OsFileWriteChunker_ *chunker = DN_Cast(DN_OsFileWriteChunker_ *)user;
  chunker->success                = DN_Os_FileWritePtr(chunker->file, buf, len, chunker->err);
  char *result                    = chunker->success ? DN_Cast(char *) buf : NULL;
  return result;
}

DN_API bool DN_Os_FileWriteFV(DN_OsFile *file, DN_ErrSink *error, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  bool result = false;
  if (!file || !fmt)
    return result;

  DN_OsFileWriteChunker_ chunker = DN_ZeroInit;
  chunker.err                    = error;
  chunker.file                   = file;
  char buffer[STB_SPRINTF_MIN];
  STB_SPRINTF_DECORATE(vsprintfcb)(DN_Os_FileWriteChunker_, &chunker, buffer, fmt, args);

  result = chunker.success;
  return result;
}

DN_API bool DN_Os_FileWriteF(DN_OsFile *file, DN_ErrSink *error, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  bool result = DN_Os_FileWriteFV(file, error, fmt, args);
  va_end(args);
  return result;
}

DN_API DN_Str8 DN_Os_FileReadAll(DN_Allocator allocator, DN_Str8 path, DN_ErrSink *err)
{
  // NOTE: Query file size
  DN_Str8       result    = DN_ZeroInit;
  DN_OsPathInfo path_info = DN_Os_PathInfo(path);
  if (!path_info.exists) {
    DN_ErrSinkAppendF(err, 1, "File does not exist/could not be queried for reading '%.*s'", DN_Str8PrintFmt(path));
    return result;
  }
  // NOTE: Allocate
  DN_Arena       temp_arena    = DN_ZeroInit;
  DN_MemListTemp temp_mem_list = DN_ZeroInit;
  DN_Allocator   sub_allocator = DN_ZeroInit;
  switch (allocator.type) {
    case DN_AllocatorType_Nil: break;

    case DN_AllocatorType_Arena: {
      temp_arena    = DN_ArenaTempBeginFromArena(DN_Cast(DN_Arena *)allocator.context);
      sub_allocator = DN_AllocatorFromArena(&temp_arena);
    } break;

    case DN_AllocatorType_MemList: {
      temp_mem_list = DN_MemListTempBegin(DN_Cast(DN_MemList *)allocator.context);
      sub_allocator = DN_AllocatorFromMemList(temp_mem_list.mem);
    } break;

    case DN_AllocatorType_Heap: /*FALLTHRU*/
    case DN_AllocatorType_Pool: /*FALLTHRU*/
    case DN_AllocatorType_MemAlloc: {
      sub_allocator = allocator;
    } break;
  }

  result = DN_Str8AllocAllocator(path_info.size, DN_ZMem_No, sub_allocator);
  if (!result.data) {
    DN_Str8x32 bytes_str = DN_Str8x32FromByteCountU64Auto(path_info.size);
    DN_ErrSinkAppendF(err, 1 /*err_code*/, "Failed to allocate %.*s for reading file '%.*s'", DN_Str8PrintFmt(bytes_str), DN_Str8PrintFmt(path));
    return result;
  }

  // NOTE: Read all
  DN_OsFile     file   = DN_Os_FileOpen(path, DN_OsFileOpen_OpenIfExist, DN_OsFileAccess_Read, err);
  DN_OsFileRead read   = DN_Os_FileRead(&file, result.data, result.count, err);
  bool          failed = file.error || !read.success;

  switch (allocator.type) {
    case DN_AllocatorType_Nil: break;

    case DN_AllocatorType_Arena: {
      DN_ArenaTempEnd(&temp_arena, failed ? DN_ArenaReset_Yes : DN_ArenaReset_No);
    } break;

    case DN_AllocatorType_MemList: {
      if (failed)
        DN_MemListTempEnd(temp_mem_list);
    } break;

    case DN_AllocatorType_Heap: /*FALLTHRU*/
    case DN_AllocatorType_Pool: /*FALLTHRU*/
    case DN_AllocatorType_MemAlloc: {
      if (failed)
        DN_AllocatorDealloc(sub_allocator, result.data, result.count + 1);
    } break;
  }

  if (failed)
    result = DN_Literal(DN_Str8)DN_ZeroInit;

  DN_Os_FileClose(&file);
  return result;
}

DN_API DN_Str8 DN_Os_FileReadAllArena(DN_Arena *arena, DN_Str8 path, DN_ErrSink *err)
{
  DN_Allocator allocator = DN_AllocatorFromArena(arena);
  DN_Str8 result         = DN_Os_FileReadAll(allocator, path, err);
  return result;
}

DN_API DN_Str8 DN_Os_FileReadAllPool(DN_Pool *pool, DN_Str8 path, DN_ErrSink *err)
{
  DN_Allocator allocator = DN_AllocatorFromPool(pool);
  DN_Str8 result         = DN_Os_FileReadAll(allocator, path, err);
  return result;
}

DN_API bool DN_Os_FileWriteAll(DN_Str8 path, DN_Str8 buffer, DN_ErrSink *error)
{
  DN_OsFile file   = DN_Os_FileOpen(path, DN_OsFileOpen_CreateAlways, DN_OsFileAccess_Write, error);
  bool      result = DN_Os_FileWrite(&file, buffer, error);
  DN_Os_FileClose(&file);
  return result;
}

DN_API bool DN_Os_FileWriteAllFV(DN_Str8 file_path, DN_ErrSink *error, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_TcScratch scratch = DN_TcScratchBeginArena(NULL, 0);
  DN_Str8      buffer  = DN_Str8FmtVArena(&scratch.arena, fmt, args);
  bool         result  = DN_Os_FileWriteAll(file_path, buffer, error);
  DN_TcScratchEnd(&scratch);
  return result;
}

DN_API bool DN_Os_FileWriteAllF(DN_Str8 file_path, DN_ErrSink *error, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  bool result = DN_Os_FileWriteAllFV(file_path, error, fmt, args);
  va_end(args);
  return result;
}

DN_API bool DN_Os_FileWriteAllSafe(DN_Str8 path, DN_Str8 buffer, DN_ErrSink *error)
{
  DN_TcScratch scratch  = DN_TcScratchBeginArena(NULL, 0);
  DN_Str8      tmp_path = DN_Str8FmtArena(&scratch.arena, "%.*s.tmp", DN_Str8PrintFmt(path));
  if (!DN_Os_FileWriteAll(tmp_path, buffer, error)) {
    DN_TcScratchEnd(&scratch);
    return false;
  }
  if (!DN_Os_FileCopy(tmp_path, path, true /*overwrite*/, error)) {
    DN_TcScratchEnd(&scratch);
    return false;
  }
  if (!DN_Os_PathDelete(tmp_path)) {
    DN_TcScratchEnd(&scratch);
    return false;
  }
  DN_TcScratchEnd(&scratch);
  return true;
}

DN_API bool DN_Os_FileWriteAllSafeFV(DN_Str8 path, DN_ErrSink *error, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_TcScratch scratch = DN_TcScratchBeginArena(NULL, 0);
  DN_Str8      buffer  = DN_Str8FmtVArena(&scratch.arena, fmt, args);
  bool         result  = DN_Os_FileWriteAllSafe(path, buffer, error);
  DN_TcScratchEnd(&scratch);
  return result;
}

DN_API bool DN_Os_FileWriteAllSafeF(DN_Str8 path, DN_ErrSink *error, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  bool result = DN_Os_FileWriteAllSafeFV(path, error, fmt, args);
  return result;
}

DN_API DN_Str8 DN_Os_Str8FromPathInfoType(DN_OsPathInfoType type)
{
  DN_Str8 result = DN_Str8Lit("BAD PATH INFO TYPE");
  switch(type) {
    case DN_OsPathInfoType_Unknown:   result = DN_Str8Lit("Unknown");   break;
    case DN_OsPathInfoType_Directory: result = DN_Str8Lit("Directory"); break;
    case DN_OsPathInfoType_File:      result = DN_Str8Lit("File");      break;
  }
  return result;
}

DN_API bool DN_Os_PathIsOlderThan(DN_Str8 path, DN_Str8 check_against)
{
  DN_OsPathInfo file_info          = DN_Os_PathInfo(path);
  DN_OsPathInfo check_against_info = DN_Os_PathInfo(check_against);
  bool          result             = !file_info.exists || file_info.last_write_time_in_s < check_against_info.last_write_time_in_s;
  return result;
}

DN_API DN_OsPathResult DN_Os_PathRelativeTo(DN_Arena *arena, DN_Str8 from, DN_Str8 to)
{
  DN_OsPathResult result = DN_ZeroInit;
#if defined(DN_OS_WIN32)
  DN_TcScratch scratch = DN_TcScratchBeginArena(&arena, 1);
  DN_Str16     from16  = DN_Os_W32Str16FromStr8Arena(&scratch.arena, from);
  DN_Str16     to16    = DN_Os_W32Str16FromStr8Arena(&scratch.arena, to);

  DN_OsPathInfo from_info      = DN_Os_PathInfo(from);
  DN_OsPathInfo to_info        = DN_Os_PathInfo(to);
  DWORD         from_attribute = from_info.type == DN_OsPathInfoType_Directory ? FILE_ATTRIBUTE_DIRECTORY : 0;
  DWORD         to_attribute   = to_info.type == DN_OsPathInfoType_Directory ? FILE_ATTRIBUTE_DIRECTORY : 0;

  wchar_t relative_path[1024];
  relative_path[0] = 0;

  result.success = PathRelativePathToW(relative_path, from16.data, from_attribute, to16.data, to_attribute);
  if (result.success)
    result.path = DN_Os_W32Str8FromStr16Arena(arena, DN_Str16FromPtr(relative_path, DN_CStr16Count(relative_path)));
  DN_TcScratchEnd(&scratch);
#else
  DN_AssertInvalidCodePathF("Unimplemented");
#endif
  return result;
}

DN_API bool DN_Os_PathIsRelative(DN_Str8 path)
{
  bool result = false;
#if defined(DN_OS_WIN32)
  DN_TcScratch scratch = DN_TcScratchBeginArena(NULL, 0);
  DN_Str16     path16  = DN_Os_W32Str16FromStr8Arena(&scratch.arena, path);
  result               = PathIsRelativeW(path16.data);
  DN_TcScratchEnd(&scratch);
#else
  DN_AssertInvalidCodePathF("Unimplemented");
#endif
  return result;
}

DN_API bool DN_Os_PathWatchFileHasChanged(DN_OsPathWatchFile *watch, DN_Str8 path, DN_OsPathWatchFileAcceptChange accept)
{
  DN_OsPathInfo info = DN_Os_PathInfo(path);
  bool write_dirtied = watch->prev.last_write_time_in_s != info.last_write_time_in_s;
  bool size_dirtied  = watch->prev.size                 != info.size;
  bool result        = write_dirtied || size_dirtied;
  if (result) {
    if (accept == DN_OsPathWatchFileAcceptChange_Yes)
      watch->prev = info;
    else
      watch->candidate = info;
  }
  return result;
}

DN_API void DN_Os_PathWatchFileAcceptChange(DN_OsPathWatchFile *watch)
{
  watch->prev = watch->candidate;
}

DN_API DN_OsExecArgs DN_Os_ExecArgsDefault()
{
  DN_OsExecArgs result  = DN_ZeroInit;
  result.flags         |= DN_OsExecFlags_SaveOutput;
  return result;
}

DN_API DN_OsExecResult DN_Os_Exec(DN_Str8Slice cmd_line, DN_OsExecArgs args, DN_Arena *arena, DN_ErrSink *error)
{
  DN_OsExecAsyncHandle async_handle = DN_Os_ExecAsync(cmd_line, args, error);
  DN_OsExecResult      result       = DN_Os_ExecWait(async_handle, arena, error);
  return result;
}

DN_API DN_OsExecResult DN_Os_ExecOrAbort(DN_Str8Slice cmd_line, DN_OsExecArgs args, DN_Arena *arena)
{
  DN_ErrSink     *error  = DN_TcErrSinkBegin(DN_ErrSinkMode_Nil);
  DN_OsExecResult result = DN_Os_Exec(cmd_line, args, arena, error);
  if (result.os_error_code)
    DN_ErrSinkEndExitIfErrorF(error, result.os_error_code, "OS failed to execute the requested command returning the error code %u", result.os_error_code);

  if (result.exit_code)
    DN_ErrSinkEndExitIfErrorF(error, result.exit_code, "OS executed command and returned non-zero exit code %u", result.exit_code);
  DN_ErrSinkEndIgnore(error);
  return result;
}

DN_API void DN_Os_WindowMaximise(DN_OsWindow *window, DN_OsWindowMaximise maximise)
{
  DN_OsWindowMaximise is_maximised = DN_Os_WindowIsMaximised(window);
  if (is_maximised != maximise) {
    DN_OsWindowShow show = DN_OsWindowShow_Nil;
    switch (maximise) {
      case DN_OsWindowMaximise_No:  show = DN_OsWindowShow_Restore; break;
      case DN_OsWindowMaximise_Yes: show = DN_OsWindowShow_Maximise; break;
    }
    DN_Os_WindowShow(window, show);
  }
}

DN_API void DN_Os_WindowMinimise(DN_OsWindow *window, DN_OsWindowMinimise minimise)
{
  DN_OsWindowMinimise is_minimised = DN_Os_WindowIsMinimised(window);
  if (is_minimised != minimise) {
    DN_OsWindowShow show = DN_OsWindowShow_Nil;
    switch (minimise) {
      case DN_OsWindowMinimise_No:  show = DN_OsWindowShow_Restore; break;
      case DN_OsWindowMinimise_Yes: show = DN_OsWindowShow_Minimise; break;
    }
    DN_Os_WindowShow(window, show);
  }
}

DN_API void DN_Os_WindowTransparentOverlaySetup(DN_OsWindow *window, bool transparent)
{
  #if defined(DN_PLATFORM_WIN32)
  HWND hwnd = window ? DN_Cast(HWND) window->handle : NULL;
  if (hwnd) {
    LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (transparent) {
      // NOTE: A layered window is required for `WS_EX_TRANSPARENT` to pass mouse input through to
      // the window underneath
      SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex_style | WS_EX_LAYERED);

      // NOTE: Normally, parts of a window outside the client area are composed as the
      // non-client/frame. Extending the frame across the entire client area makes DWM treat the
      // whole window as composited content. DWM then uses the alpha channel of the rendered
      // backbuffer when blending with the desktop
      MARGINS margins = {-1, -1, -1, -1};
      DwmExtendFrameIntoClientArea(hwnd, &margins);
    } else {
      SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex_style & ~WS_EX_LAYERED);
      MARGINS margins = {0, 0, 0, 0};
      DwmExtendFrameIntoClientArea(hwnd, &margins);
    }
  }
  #elif defined(DN_PLATFORM_EMSCRIPTEN)
  DN_AssertInvalidCodePath;
  #else
  DN_AssertInvalidCodePath;
  #endif
}

DN_API void DN_Os_WindowAlwaysOnTopSet(DN_OsWindow *window, bool always_on_top)
{
  #if defined(DN_PLATFORM_WIN32)
  HWND hwnd = window ? DN_Cast(HWND) window->handle : NULL;
  if (hwnd)
    SetWindowPos(hwnd, always_on_top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  #elif defined(DN_PLATFORM_EMSCRIPTEN)
  DN_AssertInvalidCodePath;
  #else
  DN_AssertInvalidCodePath;
  #endif
}

DN_API void DN_Os_WindowTaskbarEntrySet(DN_OsWindow *window, bool show)
{
  #if defined(DN_PLATFORM_WIN32)
  HWND hwnd = window ? DN_Cast(HWND) window->handle : NULL;
  if (hwnd) {
    LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (show)
      ex_style = (ex_style | WS_EX_APPWINDOW) & ~WS_EX_TOOLWINDOW;
    else
      ex_style = (ex_style | WS_EX_TOOLWINDOW) & ~WS_EX_APPWINDOW;
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex_style);
    SetWindowPos(hwnd, NULL, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  }
  #elif defined(DN_PLATFORM_EMSCRIPTEN)
  DN_AssertInvalidCodePath;
  #else
  DN_AssertInvalidCodePath;
  #endif
}

DN_API bool DN_Os_TrayIconInit(DN_OsWindow *window, DN_U32 icon_id, DN_U32 callback_message, DN_Str8 tooltip, DN_OsTrayIconCallback *callback, void *user_data)
{
  bool result = false;
  #if defined(DN_PLATFORM_WIN32)
  result = DN_Os_W32TrayIconInit(window, icon_id, callback_message, tooltip, callback, user_data);
  #else
  (void)window;
  (void)icon_id;
  (void)callback_message;
  (void)tooltip;
  (void)callback;
  (void)user_data;
  #endif
  return result;
}

DN_API void DN_Os_TrayIconDeinit()
{
  #if defined(DN_PLATFORM_WIN32)
  DN_Os_W32TrayIconDeinit();
  #endif
}

DN_API void DN_Os_WindowClickPassthroughSet(DN_OsWindow *window, bool pass_through)
{
  #if defined(DN_PLATFORM_WIN32)
  HWND hwnd = window ? DN_Cast(HWND) window->handle : NULL;
  if (hwnd) {
    // NOTE: If pass through is requested, WS_EX_TRANSPARENT ensures that clicks on the client area
    // create a WM message that gets sent to the window behind our application's window.
    LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    ex_style          = pass_through ? (ex_style | WS_EX_TRANSPARENT) : (ex_style & ~WS_EX_TRANSPARENT);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex_style);
  }
  #elif defined(DN_PLATFORM_EMSCRIPTEN)
  DN_AssertInvalidCodePath;
  #else
  DN_AssertInvalidCodePath;
  #endif
}

DN_API bool DN_Os_WindowClientCursorPos(DN_OsWindow *window, DN_V2F32 *out)
{
  bool result = false;
  #if defined(DN_PLATFORM_WIN32)
  HWND hwnd = window ? DN_Cast(HWND) window->handle : NULL;
  POINT point = {};
  if (hwnd && out && GetCursorPos(&point) && ScreenToClient(hwnd, &point)) {
    out->x = DN_Cast(DN_F32) point.x;
    out->y = DN_Cast(DN_F32) point.y;
    result = true;
  }
  #endif
  return result;
}

DN_API void DN_Os_WindowCustomTitlebarSet(DN_OsWindow *window, bool custom_titlebar)
{
  #if defined(DN_PLATFORM_WIN32)
  HWND            hwnd         = window ? DN_Cast(HWND) window->handle : NULL;
  DN_OsW32Core   *w32          = DN_Os_W32GetCore();
  DN_OsW32Window *w32_window   = DN_Os_W32WindowFromHwndMaybeAlloc(w32, hwnd, DN_TcMainArena());
  if (w32_window->custom_title_bar != custom_titlebar) {
    w32_window->custom_title_bar = custom_titlebar;

    // NOTE: We force a NCCALCSIZE message to be sent here which triggers the custom border logic
    // For this to work the windows procedure must be handling NCCALCSIZE and NCHITTEST otherwise this
    // is going to do nothing.
    //
    // For example in sokol you can do something like this to equip a window proc that handles
    // custom titlebars.
    //
    //   HWND hwnd              = DN_Cast(HWND) sapp_win32_get_hwnd();
    //   DN_OsW32Core *w32      = DN_Os_W32GetCore();
    //   w32->fallback_wnd_proc = (WNDPROC)GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
    //   SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)DN_Os_W32WindowProcCustomTitlebarAndTrayIcon);
    //
    // In your code, you should set w32_window->custom_title_bar_rect_that_is_draggable to the
    // region of the title bar that can be dragged to move the window around (excluding any buttons
    // or controls that shouldn't respond to this interaction).
    SetWindowPos(w32_window->hwnd, NULL, 0, 0, 0, 0,
                 SWP_FRAMECHANGED |      // Recalculate frame (triggers WM_NCCALCSIZE)
                 SWP_NOMOVE |        // Don't move window
                 SWP_NOSIZE |        // Don't resize window
                 SWP_NOZORDER |      // Don't change Z order
                 SWP_NOACTIVATE |    // Don't activate window
                 SWP_NOOWNERZORDER); // Don't change owner Z order

    if (w32_window->custom_title_bar) {
      // NOTE: Call DwmExtendFrameIntoClientArea with the margins (-1,-1,-1,-1), which, magically,
      // does, something, related to how windows treats the borders. LLM says it enables DWM
      // shadow/composition.
      //
      // From Freya Holmer
      // https://discord.com/channels/239737791225790464/1294659776449609788/1294661218513977445
      MARGINS margins = {-1, -1, -1, -1};
      DwmExtendFrameIntoClientArea(w32_window->hwnd, &margins);
    }
  }
  #elif defined(DN_PLATFORM_EMSCRIPTEN)
  #else
  DN_AssertInvalidCodePath;
  #endif
}

static void DN_Os_ThreadExecute_(void *user_context)
{
  DN_OsThread *thread = DN_Cast(DN_OsThread *) user_context;

  // NOTE: Wait on the semaphore, the thread that initiated the thread is going to retrieve the
  // thread ID, then set it the value on `thread->thread_id` pointer then increment this semaphore
  // to unblock this thread.
  //
  // This semaphore is deleted in the caller's thread when we unblock them by signalling the
  // semaphore below this.
  DN_Os_SemaphoreWait(&thread->thread_exec_wait_for_thread_id_sem, DN_Os_SEMAPHORE_INFINITE_TIMEOUT);

  // NOTE: Setup thread context (TLS) _after_ thread ID is setup.
  DN_TcInitFromHeap(&thread->context, thread->thread_id, thread->tc_init_args, DN_Os_HeapInitDefault());

  // NOTE: Once all initialisation is done, if the thread is to be detached, make a copy of the
  // thread pointer because the caller is not guaranteeing to keep the thread pointer alive (they
  // can throw away the DN_OsThread since they want to detach the thread)
  //
  // Note that the caller _cannot_ throw away the thread pointer until we increment the semaphore
  // below as the OS implementation _should_ be sleeping on that semaphore.
  if (thread->flags & DN_OsThreadFlags_Detached)
    thread = DN_ArenaNewCopy(thread->context.main_arena, DN_OsThread, thread);

  // NOTE: Equip the pointers into TLS only _after_ the thread context is copied (if it was
  // detached) to avoid potential dangling ref in the TLS.
  DN_TcEquip(&thread->context);
  if (thread->is_lane_set) {
    DN_Os_TcThreadLaneEquip(thread->lane);
    DN_Os_ThreadSetNameFmt("L%02zu/%02zu T%zu", thread->lane.index, thread->lane.count, thread->thread_id);
  } else {
    DN_Os_ThreadSetNameFmt("T%zu", thread->lane.index, thread->lane.count, thread->thread_id);
  }

  // NOTE: Now we can increment the semaphore that the caller's thread is waiting on now that we've
  // safely initialised the thread's contents and made a copy if necessary.
  DN_Os_SemaphoreIncrement(&thread->caller_wait_for_thread_init_to_finish_sem, 1);

  // NOTE: Run the user's code
  thread->func(thread);

  // NOTE: If we're detached, it's this thread's responsibility to cleanup itself. In the platform
  // layer it should have closed any references to the thread so we should just need to cleanup the
  // TLS.
  if (thread->flags & DN_OsThreadFlags_Detached) {
    #if !defined(DN_PLATFORM_WIN32)
    // NOTE: Cleanup the semaphore since we're detached, all left-over resources need to be cleaned
    // up ourselves.
    DN_Os_SemaphoreDeinit(&thread->join_done_sem);
    #endif
    DN_TcDeinit(&thread->context, DN_TcDeinitArenas_Yes);
  } else {
    #if !defined(DN_PLATFORM_WIN32)
    DN_Os_SemaphoreIncrement(&thread->join_done_sem, 1); // NOTE: Signal for DN_Os_ThreadJoin waits on this.
    #endif
  }
}

static void DN_Os_ThreadPreInit_(DN_OsThread *thread, DN_OsThreadFunc *func, DN_OsThreadLane *lane, DN_OsThreadInitArgs init_args, void *user_context)
{
  if (thread) {
    thread->func                                      = func;
    thread->user_context                              = user_context;
    thread->thread_exec_wait_for_thread_id_sem        = DN_Os_SemaphoreInit(0 /*initial_count*/);
    thread->caller_wait_for_thread_init_to_finish_sem = DN_Os_SemaphoreInit(0 /*initial_count*/);
#if !defined(DN_PLATFORM_WIN32)
    thread->join_done_sem                             = DN_Os_SemaphoreInit(0 /*initial_count*/);
#endif
    thread->tc_init_args                              = init_args.tc_args;
    thread->flags                                     = init_args.flags;
    if (lane) {
      thread->is_lane_set = true;
      thread->lane        = *lane;
    }
  }
}

static void DN_Os_ThreadPostInit_(DN_OsThread *thread, bool result)
{
  // NOTE: Ensure that thread_id is set before 'thread->func' is called.
  if (result) {
    // NOTE: Unblock the thread executor now that thread_id and flags have been set
    DN_Os_SemaphoreIncrement(&thread->thread_exec_wait_for_thread_id_sem, 1);

    // NOTE: Wait for the thread to finish initialising before we leave
    DN_Os_SemaphoreWait(&thread->caller_wait_for_thread_init_to_finish_sem,
                        DN_Os_SEMAPHORE_INFINITE_TIMEOUT);
  }

  // NOTE: Clean up the semaphores
  DN_Os_SemaphoreDeinit(&thread->thread_exec_wait_for_thread_id_sem);
  DN_Os_SemaphoreDeinit(&thread->caller_wait_for_thread_init_to_finish_sem);

  if (!result) {
    #if !defined(DN_PLATFORM_WIN32)
    DN_Os_SemaphoreDeinit(&thread->join_done_sem);
    #endif
    *thread = DN_Literal(DN_OsThread)DN_ZeroInit;
  }
}

DN_API DN_OsThreadInitArgs DN_Os_ThreadInitArgsDefault()
{
  DN_OsThreadInitArgs result = DN_ZeroInit;
  result.tc_args             = DN_TcInitArgsDefault();
  return result;
}

DN_API bool DN_Os_ThreadInit(DN_OsThread *thread, DN_OsThreadFunc *func, DN_OsThreadInitArgs init_args, void *user_context)
{
  bool result = DN_Os_ThreadInitLane(thread, func, NULL, init_args, user_context);
  return result;
}

DN_API void DN_Os_ThreadSetNameFmt(char const *fmt, ...)
{
  DN_TcCore *tls = DN_TcGet();
  va_list args;
  va_start(args, fmt);
  tls->name = DN_Str8x64FromFmtV(fmt, args);
  va_end(args);

  DN_Str8 name = DN_Str8FromPtr(tls->name.data, tls->name.count);
#if defined(DN_PLATFORM_WIN32)
  DN_Os_W32ThreadSetName(name);
#else
  DN_Os_PosixThreadSetName(name);
#endif
}

DN_API DN_OsThreadLane DN_Os_ThreadLaneInit(DN_USize index, DN_USize thread_count, DN_OsBarrier barrier, DN_UPtr *shared_mem)
{
  DN_OsThreadLane result = DN_ZeroInit;
  result.index           = index;
  result.count           = thread_count;
  result.barrier         = barrier;
  result.shared_mem      = shared_mem;
  return result;
}

DN_API void DN_Os_ThreadLaneSync(DN_OsThreadLane *lane, void **ptr_to_share)
{
  if (!lane)
    return;

  // NOTE: Write the pointer into shared memory (if we're the lane producing the data)
  bool sharing = false;
  if (ptr_to_share && *ptr_to_share) {
    DN_Memcpy(lane->shared_mem, ptr_to_share, sizeof(*ptr_to_share));
    sharing = true;
  }

  DN_Os_BarrierWait(&lane->barrier); // NOTE: Ensure sharing lane has completed the write

  // NOTE: Read pointer from shared memory (if we're the other lanes that read the data)
  if (ptr_to_share && !(*ptr_to_share)) {
    sharing = true;
    DN_Memcpy(ptr_to_share, lane->shared_mem, sizeof(*ptr_to_share));
  }

  if (sharing)
    DN_Os_BarrierWait(&lane->barrier); // NOTE: Ensure the reading lanes have completed the read
}

DN_API DN_V2USize DN_Os_ThreadLaneRange(DN_OsThreadLane const *lane, DN_USize values_count)
{
  DN_USize values_per_thread                  = values_count / lane->count;
  DN_USize rem_values                         = values_count % lane->count;
  bool     thread_has_leftovers               = lane->index < rem_values;
  DN_USize leftovers_before_this_thread_index = 0;

  if (thread_has_leftovers)
    leftovers_before_this_thread_index = lane->index;
  else
    leftovers_before_this_thread_index = rem_values;

  DN_USize thread_start_index  = (values_per_thread * lane->index) + leftovers_before_this_thread_index;
  DN_USize thread_values_count = values_per_thread + (thread_has_leftovers ? 1 : 0);

  DN_V2USize result = DN_ZeroInit;
  result.begin      = thread_start_index;
  result.end        = result.begin + thread_values_count;
  return result;
}

DN_API DN_OsThreadLaneway DN_Os_ThreadLanewayFromArgs(DN_OsThread* threads, DN_USize threads_count, DN_UPtr* shared_mem)
{
  DN_OsThreadLaneway result = DN_ZeroInit;
  result.threads            = threads;
  result.threads_count      = threads_count;
  result.shared_mem         = shared_mem;
  result.barrier            = DN_Os_BarrierInit(DN_Cast(DN_U32) result.threads_count);
  return result;
}

DN_API DN_OsThreadLaneway DN_Os_ThreadLanewayFromArena(DN_USize threads_count, DN_Arena* arena)
{
  DN_U64             mem_p      = DN_MemListPos(arena->mem);
  DN_OsThreadLaneway result     = DN_ZeroInit;
  DN_OsThread*       threads    = DN_ArenaNewArray(arena, DN_OsThread, threads_count, DN_ZMem_No);
  DN_UPtr*           shared_mem = DN_ArenaNewZ(arena, DN_UPtr);
  if (threads && shared_mem)
    result = DN_Os_ThreadLanewayFromArgs(threads, threads_count, shared_mem);
  else
    DN_MemListPopTo(arena->mem, mem_p);
  return result;
}

DN_API void DN_Os_ThreadLanewayDispatch(DN_OsThreadLaneway *laneway, DN_OsThreadFunc *entry_point, DN_OsThreadInitArgs init_args, void *user_context)
{
  for (DN_ForItSize(it, DN_OsThread, laneway->threads, laneway->threads_count)) {
    DN_OsThreadLane lane = DN_Os_ThreadLaneInit(it.index, laneway->threads_count, laneway->barrier, laneway->shared_mem);
    DN_Os_ThreadInitLane(it.data, entry_point, &lane, init_args, user_context);
  }
}

DN_API void DN_Os_ThreadLanewayJoin(DN_OsThreadLaneway *laneway, DN_U32 timeout_ms, DN_TcDeinitArenas deinit_arenas)
{
  for (DN_ForItSize(it, DN_OsThread, laneway->threads, laneway->threads_count))
    DN_Os_ThreadJoin(it.data, timeout_ms, deinit_arenas);
  DN_Os_BarrierDeinit(&laneway->barrier);
}

DN_API DN_OsThreadLane *DN_Os_TcThreadLane()
{
  DN_TcCore       *tc     = DN_TcGet();
  DN_OsThreadLane *result = tc ? DN_Cast(DN_OsThreadLane *) tc->lane_opaque : NULL;
  return result;
}

DN_API void DN_Os_TcThreadLaneSync(void **ptr_to_share)
{
  DN_OsThreadLane *lane = DN_Os_TcThreadLane();
  DN_Os_ThreadLaneSync(lane, ptr_to_share);
}

DN_API DN_OsThreadLane DN_Os_TcThreadLaneEquip(DN_OsThreadLane lane)
{
  DN_TcCore       *tc   = DN_TcGet();
  DN_OsThreadLane *curr = DN_Cast(DN_OsThreadLane *) tc->lane_opaque;
  DN_StaticAssert(sizeof(tc->lane_opaque) >= sizeof(DN_OsThreadLane));
  DN_OsThreadLane result = *curr;
  *curr                  = lane;
  return result;
}

static DN_I32 DN_Os_AsyncThreadEntryPoint_(DN_OsThread *thread)
{
  DN_Os_ThreadSetNameFmt("%.*s", DN_Str8PrintFmt(thread->name));
  DN_OsAsyncCore *async = DN_Cast(DN_OsAsyncCore *) thread->user_context;
  DN_Ring      *ring  = &async->ring;
  for (;;) {
    DN_Os_SemaphoreWait(&async->worker_sem, UINT32_MAX);
    if (async->join_threads)
        break;

    DN_OsAsyncTask task = DN_ZeroInit;
    for (DN_Os_MutexScope(&async->ring_mutex)) {
      if (DN_RingHasData(ring, sizeof(task)))
        DN_RingRead(ring, &task, sizeof(task));
    }

    if (task.work.func) {
      DN_Os_ConditionVariableBroadcast(&async->ring_write_cv); // Resume any blocked ring write(s)

      DN_OsAsyncWorkArgs args = DN_ZeroInit;
      args.input            = task.work.input;
      args.thread           = thread;

      DN_AtomicAddU32(&async->busy_threads, 1);
      task.work.func(args);
      DN_AtomicSubU32(&async->busy_threads, 1);

      if (task.completion_sem.handle != 0)
        DN_Os_SemaphoreIncrement(&task.completion_sem, 1);
    }
  }

  return 0;
}

DN_API void DN_Os_AsyncInit(DN_OsAsyncCore *async, char *base, DN_USize base_size, DN_OsThread *threads, DN_U32 threads_size)
{
  DN_Assert(async);
  async->ring.size     = base_size;
  async->ring.base     = base;
  async->ring_mutex    = DN_Os_MutexInit();
  async->ring_write_cv = DN_Os_ConditionVariableInit();
  async->worker_sem    = DN_Os_SemaphoreInit(0);
  async->thread_count  = threads_size;
  async->threads       = threads;
  for (DN_ForIndexU(index, async->thread_count)) {
    DN_OsThread    *thread = async->threads + index;
    DN_Os_ThreadInit(thread, DN_Os_AsyncThreadEntryPoint_, DN_Os_ThreadInitArgsDefault(), async);
  }
}

DN_API void DN_Os_AsyncDeinit(DN_OsAsyncCore *async)
{
  DN_Assert(async);
  DN_AtomicSetValue32(&async->join_threads, true);
  DN_Os_SemaphoreIncrement(&async->worker_sem, async->thread_count);
  for (DN_ForItSize(it, DN_OsThread, async->threads, async->thread_count))
    DN_Os_ThreadJoin(it.data, UINT32_MAX, DN_TcDeinitArenas_Yes);
}

static bool DN_Os_AsyncQueueTask_(DN_OsAsyncCore *async, DN_OsAsyncTask const *task, DN_U64 wait_time_ms) {
  DN_U64 end_time_ms = DN_Os_DateUnixTimeMs() + wait_time_ms;
  bool result = false;
  for (DN_Os_MutexScope(&async->ring_mutex)) {
    for (;;) {
      if (DN_RingHasSpace(&async->ring, sizeof(*task))) {
        DN_RingWriteStruct(&async->ring, task);
        result = true;
        break;
      }
      DN_Os_ConditionVariableWaitUntil(&async->ring_write_cv, &async->ring_mutex, end_time_ms);
      if (DN_Os_DateUnixTimeMs() >= end_time_ms)
        break;
    }
  }

  if (result)
    DN_Os_SemaphoreIncrement(&async->worker_sem, 1); // Flag that a job is available

  return result;
}

DN_API bool DN_Os_AsyncQueueWork(DN_OsAsyncCore *async, DN_OsAsyncWorkFunc *func, void *input, DN_U64 wait_time_ms)
{
  DN_OsAsyncTask task = DN_ZeroInit;
  task.work.func    = func;
  task.work.input   = input;
  bool result       = DN_Os_AsyncQueueTask_(async, &task, wait_time_ms);
  return result;
}

DN_API DN_OsAsyncTask DN_Os_AsyncQueueTask(DN_OsAsyncCore *async, DN_OsAsyncWorkFunc *func, void *input, DN_U64 wait_time_ms)
{
  DN_OsAsyncTask result   = DN_ZeroInit;
  result.work.func      = func;
  result.work.input     = input;
  result.completion_sem = DN_Os_SemaphoreInit(0);
  result.queued         = DN_Os_AsyncQueueTask_(async, &result, wait_time_ms);
  if (!result.queued)
    DN_Os_SemaphoreDeinit(&result.completion_sem);
  return result;
}

DN_API bool DN_Os_AsyncWaitTask(DN_OsAsyncTask *task, DN_U32 timeout_ms)
{
  bool result = true;
  if (!task->queued)
    return result;

  DN_OsSemaphoreWaitResult wait = DN_Os_SemaphoreWait(&task->completion_sem, timeout_ms);
  result                        = wait == DN_OsSemaphoreWaitResult_Success;
  if (result)
    DN_Os_SemaphoreDeinit(&task->completion_sem);
  return result;
}

DN_API DN_LogStyle DN_Os_PrintStyleColour(uint8_t r, uint8_t g, uint8_t b, DN_LogBold bold)
{
  DN_LogStyle result = DN_ZeroInit;
  result.bold          = bold;
  result.colour        = true;
  result.r             = r;
  result.g             = g;
  result.b             = b;
  return result;
}

DN_API DN_LogStyle DN_Os_PrintStyleColourU32(uint32_t rgb, DN_LogBold bold)
{
  uint8_t       r      = (rgb >> 24) & 0xFF;
  uint8_t       g      = (rgb >> 16) & 0xFF;
  uint8_t       b      = (rgb >> 8) & 0xFF;
  DN_LogStyle result = DN_Os_PrintStyleColour(r, g, b, bold);
  return result;
}

DN_API DN_LogStyle DN_Os_PrintStyleBold()
{
  DN_LogStyle result = DN_ZeroInit;
  result.bold          = DN_LogBold_Yes;
  return result;
}

DN_API void DN_Os_Print(DN_OsPrintDest dest, DN_Str8 string)
{
  DN_Assert(dest == DN_OsPrintDest_Out || dest == DN_OsPrintDest_Err);

#if defined(DN_PLATFORM_WIN32)
  // NOTE: Get the output handles from kernel
  static DN_THREAD_LOCAL void *std_out_print_handle     = NULL;
  static DN_THREAD_LOCAL void *std_err_print_handle     = NULL;
  static DN_THREAD_LOCAL bool  std_out_print_to_console = false;
  static DN_THREAD_LOCAL bool  std_err_print_to_console = false;

  if (!std_out_print_handle) {
    unsigned long mode = 0;
    (void)mode;
    std_out_print_handle     = GetStdHandle(STD_OUTPUT_HANDLE);
    std_out_print_to_console = GetConsoleMode(std_out_print_handle, &mode) != 0;

    std_err_print_handle     = GetStdHandle(STD_ERROR_HANDLE);
    std_err_print_to_console = GetConsoleMode(std_err_print_handle, &mode) != 0;
  }

  // NOTE: Select the output handle
  void *print_handle     = std_out_print_handle;
  bool  print_to_console = std_out_print_to_console;
  if (dest == DN_OsPrintDest_Err) {
    print_handle     = std_err_print_handle;
    print_to_console = std_err_print_to_console;
  }

  // NOTE: Write the string
  DN_Assert(string.count < DN_Cast(unsigned long) - 1);
  unsigned long bytes_written = 0;
  (void)bytes_written;
  if (print_to_console) {
    DN_TcScratch scratch = DN_TcScratchBeginArena(NULL, 0);
    DN_Str16 string16    = DN_Os_W32Str16FromStr8Arena(&scratch.arena, string);
    WriteConsoleW(print_handle, string16.data, DN_Cast(unsigned long) string16.count, &bytes_written, NULL);
    DN_TcScratchEnd(&scratch);
  } else {
    WriteFile(print_handle, string.data, DN_Cast(unsigned long) string.count, &bytes_written, NULL);
  }
#else
  fprintf(dest == DN_OsPrintDest_Out ? stdout : stderr, "%.*s", DN_Str8PrintFmt(string));
#endif
}

DN_API void DN_Os_PrintF(DN_OsPrintDest dest, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Os_PrintFV(dest, fmt, args);
  va_end(args);
}

DN_API void DN_Os_PrintFStyle(DN_OsPrintDest dest, DN_LogStyle style, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Os_PrintFVStyle(dest, style, fmt, args);
  va_end(args);
}

DN_API void DN_Os_PrintStyle(DN_OsPrintDest dest, DN_LogStyle style, DN_Str8 string)
{
  if (string.data && string.count) {
    if (style.colour) {
      DN_Str8x32 colour = DN_Str8x32FromAnsiColourCodeU8Rgb(DN_AnsiColourMode_Fg, style.r, style.g, style.b);
      DN_Os_Print(dest, DN_Str8FromStruct(&colour));
    }
    if (style.bold == DN_LogBold_Yes)
      DN_Os_Print(dest, DN_Str8Lit(DN_AnsiCodeBoldLit));
    DN_Os_Print(dest, string);
    if (style.colour || style.bold == DN_LogBold_Yes)
      DN_Os_Print(dest, DN_Str8Lit(DN_AnsiCodeResetLit));
  }
}

static char *DN_Os_PrintVSPrintfChunker_(const char *buf, void *user, int len)
{
  DN_Str8 string = DN_ZeroInit;
  string.data    = DN_Cast(char *) buf;
  string.count   = len;

  DN_OsPrintDest dest = DN_Cast(DN_OsPrintDest) DN_Cast(uintptr_t) user;
  DN_Os_Print(dest, string);
  return (char *)buf;
}

DN_API void DN_Os_PrintFV(DN_OsPrintDest dest, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  char buffer[STB_SPRINTF_MIN];
  STB_SPRINTF_DECORATE(vsprintfcb)
  (DN_Os_PrintVSPrintfChunker_, DN_Cast(void *) DN_Cast(uintptr_t) dest, buffer, fmt, args);
}

DN_API void DN_Os_PrintFVStyle(DN_OsPrintDest dest, DN_LogStyle style, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  if (fmt) {
    if (style.colour) {
      DN_Str8x32 colour = DN_Str8x32FromAnsiColourCodeU8Rgb(DN_AnsiColourMode_Fg, style.r, style.g, style.b);
      DN_Os_Print(dest, DN_Str8FromStruct(&colour));
    }
    if (style.bold == DN_LogBold_Yes)
      DN_Os_Print(dest, DN_Str8Lit(DN_AnsiCodeBoldLit));
    DN_Os_PrintFV(dest, fmt, args);
    if (style.colour || style.bold == DN_LogBold_Yes)
      DN_Os_Print(dest, DN_Str8Lit(DN_AnsiCodeResetLit));
  }
}

DN_API void DN_Os_PrintLn(DN_OsPrintDest dest, DN_Str8 string)
{
  DN_Os_Print(dest, string);
  DN_Os_Print(dest, DN_Str8Lit("\n"));
}

DN_API void DN_Os_PrintLnF(DN_OsPrintDest dest, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Os_PrintLnFV(dest, fmt, args);
  va_end(args);
}

DN_API void DN_Os_PrintLnFV(DN_OsPrintDest dest, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_Os_PrintFV(dest, fmt, args);
  DN_Os_Print(dest, DN_Str8Lit("\n"));
}

DN_API void DN_Os_PrintLnStyle(DN_OsPrintDest dest, DN_LogStyle style, DN_Str8 string)
{
  DN_Os_PrintStyle(dest, style, string);
  DN_Os_Print(dest, DN_Str8Lit("\n"));
}

DN_API void DN_Os_PrintLnFStyle(DN_OsPrintDest dest, DN_LogStyle style, DN_FMT_ATTRIB char const *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  DN_Os_PrintLnFVStyle(dest, style, fmt, args);
  va_end(args);
}

DN_API void DN_Os_PrintLnFVStyle(DN_OsPrintDest dest, DN_LogStyle style, DN_FMT_ATTRIB char const *fmt, va_list args)
{
  DN_Os_PrintFVStyle(dest, style, fmt, args);
  DN_Os_Print(dest, DN_Str8Lit("\n"));
}

#if defined(DN_PLATFORM_POSIX) || defined(DN_PLATFORM_EMSCRIPTEN)
  #include "OS/dn_os_posix.cpp"
#elif defined(DN_PLATFORM_WIN32)
  #include "OS/dn_os_w32.cpp"
#else
  #error Please define a platform e.g. 'DN_PLATFORM_WIN32' to enable the correct implementation for platform APIs
#endif
#endif // DN_WITH_OS

DN_Str8 DN_Net_Str8FromResponseState(DN_NetResponseState state)
{
  DN_Str8 result = DN_ZeroInit;
  switch (state) {
    case DN_NetResponseState_Nil:      result = DN_Str8Lit("Nil");       break;
    case DN_NetResponseState_Error:    result = DN_Str8Lit("Error");     break;
    case DN_NetResponseState_HTTP:     result = DN_Str8Lit("HTTP");      break;
    case DN_NetResponseState_WSOpen:   result = DN_Str8Lit("WS Open");   break;
    case DN_NetResponseState_WSText:   result = DN_Str8Lit("WS Text");   break;
    case DN_NetResponseState_WSBinary: result = DN_Str8Lit("WS Binary"); break;
    case DN_NetResponseState_WSClose:  result = DN_Str8Lit("WS Close");  break;
    case DN_NetResponseState_WSPing:   result = DN_Str8Lit("WS Ping");   break;
    case DN_NetResponseState_WSPong:   result = DN_Str8Lit("WS Pong");   break;
  }
  return result;
}

DN_NetRequest *DN_Net_RequestFromHandle(DN_NetRequestHandle handle)
{
  DN_NetRequest *ptr    = DN_Cast(DN_NetRequest *) handle.handle;
  DN_NetRequest *result = NULL;
  if (ptr && ptr->gen == handle.gen)
    result = ptr;
  return result;
}

DN_NetRequestHandle DN_Net_HandleFromRequest(DN_NetRequest *request)
{
  DN_NetRequestHandle result = DN_ZeroInit;
  if (request) {
    result.handle = DN_Cast(DN_UPtr) request;
    result.gen    = request->gen;
  }
  return result;
}

bool DN_Net_HandleEq(DN_NetRequestHandle lhs, DN_NetRequestHandle rhs)
{
  bool result = lhs.gen == rhs.gen && lhs.handle == rhs.handle;
  return result;
}

bool DN_Net_ResponseHasFailed(DN_NetResponse const* resp)
{
  bool result = false;
  if (resp->type == DN_NetRequestType_HTTP)
    result = resp->state == DN_NetResponseState_Error || resp->http_status >= 400;
  else
    result = resp->state == DN_NetResponseState_Error;
  return result;
}

bool DN_Net_ResponseHasSucceeded(DN_NetResponse const* resp)
{
  bool result = !DN_Net_ResponseHasFailed(resp);
  return result;
}

bool DN_Net_ResponseIsReady(DN_NetResponse const* resp)
{
  bool result = resp && resp->state != DN_NetResponseState_Nil;
  return result;
}

DN_Str8 DN_Net_Str8DiagnosticFromResponse(DN_NetResponse const* resp, DN_Arena *arena)
{
  DN_TcScratch   scratch     = DN_TcScratchBeginArena(&arena, 1);
  DN_Str8Builder builder     = DN_Str8BuilderFromArena(&scratch.arena);
  DN_Str8BuilderAppendF(&builder, "Request (%s", resp->type == DN_NetRequestType_HTTP ? "HTTP" : "WS");
  if (resp->type == DN_NetRequestType_HTTP) {
    if (resp->http_status)
      DN_Str8BuilderAppendF(&builder, " %u", resp->http_status);
  }
  DN_Str8BuilderAppendF(&builder, ")");
  if (resp->body.count || resp->error_str8.count) {
    DN_Str8BuilderAppendRef(&builder, DN_Str8Lit(" reported: "));
    if (resp->body.count)
      DN_Str8BuilderAppendF(&builder, "%.*s", DN_Str8PrintFmt(resp->body));
    if (resp->error_str8.count)
      DN_Str8BuilderAppendF(&builder, "%s%.*s", resp->body.count ? ". " : "", DN_Str8PrintFmt(resp->error_str8));
  }
  DN_Str8 result = DN_Str8FromStr8BuilderArena(&builder, arena);
  DN_TcScratchEnd(&scratch);
  return result;
}

#if DN_WITH_NET
void DN_Net_BaseInit(DN_NetCore *net, char *base, DN_U64 base_size)
{
  net->base           = base;
  net->base_size      = base_size;
  net->mem            = DN_MemListFromBuffer(net->base, net->base_size, DN_MemListFlags_Nil);
  net->arena          = DN_ArenaFromMemList(net->mem);
  net->completion_sem = DN_Os_SemaphoreInit(0);
}

DN_NetRequestHandle DN_Net_SetupRequest(DN_NetRequest *request, DN_Str8 url, DN_Str8 method, DN_NetDoHTTPArgs const *args, DN_NetRequestType type)
{
  // NOTE: Setup request
  DN_Assert(request);
  if (request) {
    if (request->mem && request->mem->curr)
      DN_AssertF(request->arena.mem == NULL,
                 "DN_Net_RequestRecycle should be called on the request before putting it into the "
                 "free-list and reusing it. This is so that we centralise the one place that we "
                 "reinitialise the temp arena for the request into this codepath.");
    else
      request->mem = DN_MemListFromHeap(DN_Megabytes(1), DN_Kilobytes(1), DN_MemListFlags_Nil, DN_Os_HeapInitVirtual(), "DN NET Request MemList");

    request->arena  = DN_ArenaTempBeginFromMemList(request->mem);
    request->type   = type;
    request->gen    = DN_Max(request->gen + 1, 1);
    request->url    = DN_Str8FromStr8Arena(url, &request->arena);
    request->method = DN_Str8FromStr8Arena(DN_Str8TrimWhitespaceAround(method), &request->arena);

    if (args) {
      request->args.flags    = args->flags;
      request->args.username = DN_Str8FromStr8Arena(args->username, &request->arena);
      request->args.password = DN_Str8FromStr8Arena(args->password, &request->arena);
      if (type == DN_NetRequestType_HTTP)
        request->args.payload = DN_Str8FromStr8Arena(args->payload, &request->arena);

      request->args.headers = DN_ArenaNewArray(&request->arena, DN_Str8, args->headers_size, DN_ZMem_No);
      DN_Assert(request->args.headers);
      if (request->args.headers) {
        for (DN_ForItSize(it, DN_Str8, args->headers, args->headers_size))
          request->args.headers[it.index] = DN_Str8FromStr8Arena(*it.data, &request->arena);
        request->args.headers_size = args->headers_size;
      }
    }

    request->completion_sem       = DN_Os_SemaphoreInit(0);
    request->start_response_arena = DN_ArenaTempBeginFromArena(&request->arena);
  }

  DN_NetRequestHandle result = DN_Net_HandleFromRequest(request);
  request->response.request  = result;
  request->response.type     = request->type;
  return result;
}

void DN_Net_RequestRecycle(DN_NetRequest *request)
{
  DN_NetRequest resetter        = DN_ZeroInit;
  resetter.mem                  = request->mem;
  resetter.arena                = request->arena;
  resetter.start_response_arena = request->start_response_arena;
  resetter.gen                  = request->gen + 1;
  DN_Memcpy(resetter.context, request->context, sizeof(resetter.context));
  *request                      = resetter;

  // NOTE: Deallocate the memory used in the request. Note we have to end the start response arena
  // first to satisfy the UAF checker which requires that the temporary memory arenas are ended in
  // the reverse order that they were created in.
  //
  // The arenas are created when `DN_Net_SetupRequest` is called to reuse the request.
  DN_ArenaTempEnd(&request->start_response_arena, DN_ArenaReset_Yes);
  DN_ArenaTempEnd(&request->arena, DN_ArenaReset_Yes);
  request->arena                = DN_Literal(DN_Arena)DN_ZeroInit;
  request->start_response_arena = DN_Literal(DN_Arena)DN_ZeroInit;
}
#endif // #if DN_WITH_NET

#if DN_WITH_NET_CURL
typedef struct DN_NetCurlRequest DN_NetCurlRequest;
struct DN_NetCurlRequest
{
  void              *handle;
  struct curl_slist *slist;
  char               error[CURL_ERROR_SIZE];
  bool               ws_has_more;
  DN_Str8Builder     str8_builder;
};

typedef enum DN_NetCurlRingEventType {
  DN_NetCurlRingEventType_Nil,
  DN_NetCurlRingEventType_DoRequest,
  DN_NetCurlRingEventType_SendWS,
  DN_NetCurlRingEventType_ReceivedWSReceipt,
  DN_NetCurlRingEventType_DeinitRequest,
} DN_NetCurlRingEventType;

typedef struct DN_NetCurlRingEvent_ DN_NetCurlRingEvent_;
struct DN_NetCurlRingEvent_
{
  DN_NetCurlRingEventType type;
  DN_NetRequestHandle     request;
  DN_USize                ws_send_size;
  DN_NetWSSend            ws_send;
};

static DN_NetCurlRequest *DN_Net_CurlRequestFromRequest_(DN_NetRequest *req)
{
  DN_NetCurlRequest *result = req ? DN_Cast(DN_NetCurlRequest *) req->context[0] : 0;
  return result;
}

static DN_NetCore *DN_Net_CurlNetFromRequest(DN_NetRequest *req)
{
  DN_NetCore *result = req ? DN_Cast(DN_NetCore *) req->context[1] : 0;
  return result;
}

static bool DN_Net_CurlRequestIsInList(DN_NetRequest const *first, DN_NetRequest const *find)
{
  bool result = false;
  for (DN_NetRequest const *it = first; !result && it; it = it->next)
    result = find == it;
  return result;
}

static void DN_Net_CurlMarkRequestDone_(DN_NetCore *net, DN_NetRequest *request)
{
  DN_Assert(request);
  DN_Assert(net);
  // NOTE: The done list in CURL is also used as a place to put websocket requests after removing it
  // from the 'ws_list'. By doing this we are stopping the CURL thread from receiving more data on
  // the socket as that thread ticks the list of 'ws_list' sockets for data.
  //
  // Once the caller waited and has received the data from the websocket, the request is put back
  // into the 'ws_list' which then lets the CURL thread start receiving more data for that socket.
  //
  // Since CURL uses a background thread, we do this behind a mutex
  DN_NetCurlCore *curl = DN_Cast(DN_NetCurlCore *)net->context;
  for (DN_Os_MutexScope(&curl->list_mutex)) {
    DN_Assert(DN_Net_CurlRequestIsInList(curl->thread_request_list, request));

    DN_DoublyLLDetach(curl->thread_request_list, request);
    DN_Assert(curl->thread_request_count);
    curl->thread_request_count--;

    DN_DoublyLLAppend(curl->response_list, request);
    curl->response_count++;

    // NOTE: Signal the global completion semaphore (net->completion_sem) and the per-request
    // completion semaphore (request->completion_sem).
    DN_Os_SemaphoreIncrement(&net->completion_sem, 1);
    DN_Os_SemaphoreIncrement(&request->completion_sem, 1);
  }
}

static DN_USize DN_Net_CurlHTTPCallback_(char *payload, DN_USize size, DN_USize count, void *user_data)
{
  DN_NetRequest     *req          = DN_Cast(DN_NetRequest *) user_data;
  DN_NetCurlRequest *curl_req     = DN_Net_CurlRequestFromRequest_(req);
  DN_USize           result       = 0;
  DN_USize           payload_size = size * count;
  if (DN_Str8BuilderAppendBytesCopy(&curl_req->str8_builder, payload, payload_size))
    result = payload_size;
  return result;
}

static int32_t DN_Net_CurlThreadEntryPoint_(DN_OsThread *thread)
{
  DN_NetCore     *net  = DN_Cast(DN_NetCore *) thread->user_context;
  DN_NetCurlCore *curl = DN_Cast(DN_NetCurlCore *) net->context;
  DN_Os_ThreadSetNameFmt("%.*s", DN_Str8PrintFmt(curl->thread.name));

  while (!curl->kill_thread) {
    DN_TcScratch tmem = DN_TcScratchBeginArena(NULL, 0);

    // NOTE: Handle events sitting in the ring queue
    for (bool dequeue_ring = true; dequeue_ring;) {
      DN_NetCurlRingEvent_ event = DN_ZeroInit;
      for (DN_Os_MutexScope(&curl->ring_mutex)) {
        if (DN_RingHasData(&curl->ring, sizeof(event)))
            DN_RingRead(&curl->ring, &event, sizeof(event));
      }

      switch (event.type) {
        case DN_NetCurlRingEventType_Nil: dequeue_ring = false; break;

        case DN_NetCurlRingEventType_DoRequest: {
          DN_NetRequest     *req      = DN_Net_RequestFromHandle(event.request);
          DN_NetCurlRequest *curl_req = DN_Net_CurlRequestFromRequest_(req);
          DN_Assert(req->response.state == DN_NetResponseState_Nil);
          DN_Assert(req->type           != DN_NetRequestType_Nil);

          // NOTE: Attach it to the CURL thread's request list
          for (DN_Os_MutexScope(&curl->list_mutex)) {
            DN_Assert(DN_Net_CurlRequestIsInList(curl->request_list, req));
            DN_DoublyLLDetach(curl->request_list, req);
            DN_Assert(curl->request_count);
            curl->request_count--;
          }
          DN_DoublyLLAppend(curl->thread_request_list, req);
          curl->thread_request_count++;

          // NOTE: Add the connection to CURLM and start ticking it once we finish handling all the
          // ring events
          CURLMcode multi_add = curl_multi_add_handle(curl->thread_curlm, curl_req->handle);
          DN_Assert(multi_add == CURLM_OK);
        } break;

        case DN_NetCurlRingEventType_SendWS: {
          DN_NetRequest     *req      = DN_Net_RequestFromHandle(event.request);
          DN_NetCurlRequest *curl_req = DN_Net_CurlRequestFromRequest_(req);
          DN_Str8 payload = DN_ZeroInit;
          for (DN_Os_MutexScope(&curl->ring_mutex)) {
            DN_Assert(DN_RingHasData(&curl->ring, event.ws_send_size));
            payload = DN_Str8AllocArena(event.ws_send_size, DN_ZMem_No, &tmem.arena);
            DN_RingRead(&curl->ring, payload.data, payload.count);
          }

          DN_U32 curlws_flag = 0;
          switch (event.ws_send) {
            case DN_NetWSSend_Text:   curlws_flag = CURLWS_TEXT; break;
            case DN_NetWSSend_Binary: curlws_flag = CURLWS_BINARY; break;
            case DN_NetWSSend_Close:  curlws_flag = CURLWS_CLOSE; break;
            case DN_NetWSSend_Ping:   curlws_flag = CURLWS_PING; break;
            case DN_NetWSSend_Pong:   curlws_flag = CURLWS_PONG; break;
          }

          DN_Assert(req->type           == DN_NetRequestType_WS);
          DN_Assert(req->response.state >= DN_NetResponseState_WSOpen && req->response.state <= DN_NetResponseState_WSPong);

          DN_USize sent           = 0;
          CURLcode send_result    = curl_ws_send(curl_req->handle, payload.data, payload.count, &sent, 0, curlws_flag);
          DN_AssertF(send_result == CURLE_OK, "Failed to send: %s", curl_easy_strerror(send_result));
          DN_AssertF(sent        == payload.count, "Failed to send all bytes (%zu vs %zu)", sent, payload.count);
        } break;

        case DN_NetCurlRingEventType_ReceivedWSReceipt: {
          DN_NetRequest     *req      = DN_Net_RequestFromHandle(event.request);
          DN_NetCurlRequest *curl_req = DN_Net_CurlRequestFromRequest_(req);
          DN_Assert(req->type == DN_NetRequestType_WS);
          DN_Assert(req->response.state >= DN_NetResponseState_WSOpen && req->response.state <= DN_NetResponseState_WSPong);
          req->response.state = DN_NetResponseState_WSOpen;

          // NOTE: End the temp memory storing the WS data we just read and the user returned to us
          // (we got their receipt back). Then restart the temp memory scope for the next websocket
          // payload
          DN_ArenaTempEnd(&req->start_response_arena, DN_ArenaReset_Yes);
          req->start_response_arena = DN_ArenaTempBeginFromArena(&req->arena);
          curl_req->str8_builder    = DN_Str8BuilderFromArena(&req->start_response_arena);

          for (DN_Os_MutexScope(&curl->list_mutex)) {
            DN_Assert(DN_Net_CurlRequestIsInList(curl->request_list, req));
            DN_DoublyLLDetach(curl->request_list, req);
            DN_Assert(curl->request_count);
            curl->request_count--;
          }
          DN_DoublyLLAppend(curl->thread_request_list, req);
          curl->thread_request_count++;
        } break;

        case DN_NetCurlRingEventType_DeinitRequest: {
          DN_NetRequest     *req      = DN_Net_RequestFromHandle(event.request);
          DN_NetCurlRequest *curl_req = DN_Net_CurlRequestFromRequest_(req);

          DN_Assert(event.request.handle != 0);
          DN_NetRequest *request = DN_Cast(DN_NetRequest *) event.request.handle;

          // NOTE: Detach the request from the deinit list. This brings the request into this
          // thread's provenance, no other threads modifying the deinit list will race with us.
          for (DN_Os_MutexScope(&curl->list_mutex)) {
            DN_Assert(DN_Net_CurlRequestIsInList(curl->deinit_list, request));
            DN_DoublyLLDetach(curl->deinit_list, request);
            DN_Assert(curl->deinit_count);
            curl->deinit_count--;
          }

          // NOTE: Now we can modify the request, release resources
          DN_Os_SemaphoreDeinit(&request->completion_sem);

          curl_multi_remove_handle(curl->thread_curlm, curl_req->handle);
          curl_slist_free_all(curl_req->slist);
          curl_easy_reset(curl_req->handle);

          CURL *copy       = curl_req->handle;
          *curl_req        = DN_Literal(DN_NetCurlRequest)DN_ZeroInit;
          curl_req->handle = copy;

          // NOTE: Zero the struct preserving just the data we need to retain
          DN_Net_RequestRecycle(request);

          // NOTE: Add it to the free list
          for (DN_Os_MutexScope(&curl->list_mutex)) {
            DN_DoublyLLAppend(curl->free_list, request);
            curl->free_count++;
          }
        } break;
      }
    }

    // NOTE: Pump handles
    int       running_handles = 0;
    CURLMcode perform_result  = curl_multi_perform(curl->thread_curlm, &running_handles);
    if (perform_result != CURLM_OK)
      DN_AssertInvalidCodePath;

    // NOTE: Check pump result
    for (;;) {
      int      msgs_in_queue = 0;
      CURLMsg *msg           = curl_multi_info_read(curl->thread_curlm, &msgs_in_queue);
      if (msg) {
        // NOTE: Get request handle
        DN_NetRequest *req = NULL;
        curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, DN_Cast(void **) & req);
        DN_Assert(req);
        DN_Assert(DN_Net_CurlRequestIsInList(curl->thread_request_list, req));

        DN_NetCurlRequest *curl_req = DN_Net_CurlRequestFromRequest_(req);
        DN_Assert(curl_req->handle == msg->easy_handle);

        if (msg->data.result == CURLE_OK) {
          // NOTE: Get HTTP response code
          CURLcode get_result = curl_easy_getinfo(msg->easy_handle, CURLINFO_RESPONSE_CODE, &req->response.http_status);
          if (get_result == CURLE_OK) {
            if (req->type == DN_NetRequestType_HTTP) {
              req->response.state = DN_NetResponseState_HTTP;
            } else {
              DN_Assert(req->type == DN_NetRequestType_WS);
              req->response.state = DN_NetResponseState_WSOpen;
            }
          } else {
            req->response.error_str8 = DN_Str8FmtArena(&req->start_response_arena, "Failed to get HTTP response status (CURL %d): %s", msg->data.result, curl_easy_strerror(get_result));
            req->response.state      = DN_NetResponseState_Error;
          }
        } else {
          DN_USize curl_extended_error_size = DN_CStr8Count(curl_req->error);
          req->response.state               = DN_NetResponseState_Error;
          req->response.error_str8          = DN_Str8FmtArena(&req->start_response_arena,
                                                         "HTTP request '%.*s' failed (CURL %d): %s%s%s%s",
                                                         DN_Str8PrintFmt(req->url),
                                                         msg->data.result,
                                                         curl_easy_strerror(msg->data.result),
                                                         curl_extended_error_size ? " (" : "",
                                                         curl_extended_error_size ? curl_req->error : "",
                                                         curl_extended_error_size ? ")" : "");
        }

        if (req->type == DN_NetRequestType_HTTP || req->response.state == DN_NetResponseState_Error) {
          // NOTE: Remove the request from the multi handle if we're a HTTP request
          // because it typically terminates the connection. In websockets the
          // connection remains in the multi-handle to allow you to send and
          // receive WS data from it.
          //
          // If there's an error (either websocket or HTTP) we will also remove the
          // connection from the multi handle as it failed. One a connection has
          // failed, curl will not poll that connection so there's no point keeping
          // it attached to the multi handle.
          curl_multi_remove_handle(curl->thread_curlm, msg->easy_handle);
        }

        DN_Net_CurlMarkRequestDone_(net, req);
      }

      if (msgs_in_queue == 0)
        break;
    }

    // NOTE: Check websockets
    DN_USize ws_count = 0;
    for (DN_NetRequest *req = curl->thread_request_list; req; req = req->next) {
      DN_Assert(req->type == DN_NetRequestType_WS || req->type == DN_NetRequestType_HTTP);
      if (req->type != DN_NetRequestType_WS || !(req->response.state >= DN_NetResponseState_WSOpen && req->response.state <= DN_NetResponseState_WSPong))
        continue;
      ws_count++;
      const struct curl_ws_frame *meta    = NULL;
      DN_NetCurlRequest   *curl_req       = DN_Net_CurlRequestFromRequest_(req);
      CURLcode             receive_result = CURLE_OK;
      while (receive_result == CURLE_OK) {
        // NOTE: Determine WS payload size received. Note that since we pass in a null pointer CURL
        // will set meta->len to 0 and say that there's meta->bytesleft in the next chunk.
        DN_USize bytes_read = 0;
        receive_result      = curl_ws_recv(curl_req->handle, NULL, 0, &bytes_read, &meta);
        if (receive_result != CURLE_OK)
          continue;
        DN_Assert(meta->len == 0);

        if (meta->flags & CURLWS_TEXT)
          req->response.state = DN_NetResponseState_WSText;

        if (meta->flags & CURLWS_BINARY)
          req->response.state = DN_NetResponseState_WSBinary;

        if (meta->flags & CURLWS_PING)
          req->response.state = DN_NetResponseState_WSPing;

        if (meta->flags & CURLWS_PONG)
          req->response.state = DN_NetResponseState_WSPong;

        if (meta->flags & CURLWS_CLOSE)
          req->response.state = DN_NetResponseState_WSClose;

        curl_req->ws_has_more = meta->flags & CURLWS_CONT;
        if (curl_req->ws_has_more) {
          bool is_text_or_binary = req->response.state == DN_NetResponseState_WSText ||
                                   req->response.state == DN_NetResponseState_WSBinary;
          DN_Assert(is_text_or_binary);
        }

        // NOTE: Allocate and read (we use meta->bytesleft as per comment from initial recv)
        if (meta->bytesleft) {
          DN_Str8 buffer  = DN_Str8AllocArena(meta->bytesleft, DN_ZMem_No, &req->start_response_arena);
          DN_Assert(buffer.count == DN_Cast(DN_USize)meta->bytesleft);
          receive_result  = curl_ws_recv(curl_req->handle, buffer.data, buffer.count, &buffer.count, &meta);
          DN_Assert(buffer.count == DN_Cast(DN_USize)meta->len);
          DN_Str8BuilderAppendRef(&curl_req->str8_builder, buffer);
        }

        // NOTE: There are more bytes coming if meta->bytesleft is set, (e.g. the next chunk. We
        // just read the current chunk).
        //
        //   > If this is not a complete fragment, the bytesleft field informs about how many
        //     additional bytes are expected to arrive before this fragment is complete.
        curl_req->ws_has_more |= meta && meta->bytesleft > 0;
        if (!curl_req->ws_has_more)
          break;
      }

      // NOTE: curl_ws_recv returns CURLE_GOT_NOTHING if the associated connection is closed.
      if (receive_result == CURLE_GOT_NOTHING)
        curl_req->ws_has_more = false;

      // NOTE: We read all the possible bytes that CURL has received for this message, but, there are
      // more bytes left that we will receive on subsequent calls. We will continue to the next
      // request and return back to this one when PumpRequests is called again where hopefully that
      // data has arrived.
      if (curl_req->ws_has_more)
        continue;

      // For CURLE_AGAIN
      //
      //   > Instead of blocking, the function returns CURLE_AGAIN. The correct behavior is then to
      //   > wait for the socket to signal readability before calling this function again.
      //
      // In which case we continue ticking the other sockets and eventually exit once all ticked.
      // Right after this we wait on the CURLM instance which will wake us up again when there's
      // data to be read.
      //
      // if we received data, e.g. state was set to Text, Binary ... e.t.c we bypass this and
      // report it to the user first. When the user waits for the response, they consume the data
      // and then that will reinsert it into request list for CURL to read from the socket again.
      bool received_data = (req->response.state >= DN_NetResponseState_WSText && req->response.state <= DN_NetResponseState_WSPong);
      if (receive_result == CURLE_AGAIN && !received_data)
        continue;

      if (!received_data) {
        if (receive_result == CURLE_GOT_NOTHING) {
          req->response.state = DN_NetResponseState_WSClose;
        } else if (receive_result != CURLE_OK) {
          DN_USize curl_extended_error_size = DN_CStr8Count(curl_req->error);
          req->response.state           = DN_NetResponseState_Error;
          req->response.error_str8      = DN_Str8FmtArena(&req->start_response_arena,
                                                                  "Websocket receive '%.*s' failed (CURL %d): %s%s%s%s",
                                                                  DN_Str8PrintFmt(req->url),
                                                                  receive_result,
                                                                  curl_easy_strerror(receive_result),
                                                                  curl_extended_error_size ? " (" : "",
                                                                  curl_extended_error_size ? curl_req->error : "",
                                                                  curl_extended_error_size ? ")" : "");
        }
      }

      DN_NetRequest *request_copy = req;
      req                         = req->prev;
      DN_Net_CurlMarkRequestDone_(net, request_copy);
      if (!req)
        break;
    }

    DN_I32 sleep_time_ms = ws_count > 0 ? 16 : INT32_MAX;
    curl_multi_poll(curl->thread_curlm, NULL, 0, sleep_time_ms, NULL);
    DN_TcScratchEnd(&tmem);
  }

  return 0;
}

DN_NetInterface DN_Net_CurlInterface()
{
  DN_NetInterface result      = DN_ZeroInit;
  result.init                  = DN_Net_CurlInit;
  result.deinit                = DN_Net_CurlDeinit;
  result.do_http               = DN_Net_CurlDoHTTP;
  result.do_ws                 = DN_Net_CurlDoWS;
  result.do_ws_send            = DN_Net_CurlDoWSSend;
  result.wait_for_response     = DN_Net_CurlWaitForResponse;
  result.wait_for_any_response = DN_Net_CurlWaitForAnyResponse;
  return result;
}

void DN_Net_CurlInit(DN_NetCore *net, char *base, DN_U64 base_size)
{
  DN_Net_BaseInit(net, base, base_size);
  DN_NetCurlCore *curl = DN_ArenaNew(&net->arena, DN_NetCurlCore, DN_ZMem_Yes);
  net->context         = curl;
  net->api             = DN_Net_CurlInterface();

  DN_USize arena_bytes_avail = (net->arena.mem->curr->reserve - net->arena.mem->curr->used);
  curl->ring.size            = arena_bytes_avail / 2;
  curl->ring.base            = DN_Cast(char *) DN_ArenaAlloc(&net->arena, curl->ring.size, /*align*/ 1, DN_ZMem_Yes);
  DN_Assert(curl->ring.base);

  curl->ring_mutex   = DN_Os_MutexInit();
  curl->list_mutex   = DN_Os_MutexInit();
  curl->thread_curlm = DN_Cast(CURLM *) curl_multi_init();

  DN_FmtAppend(curl->thread.name.data, &curl->thread.name.count, sizeof(curl->thread.name.data), "NET (CURL)");
  DN_Os_ThreadInit(&curl->thread, DN_Net_CurlThreadEntryPoint_, DN_Os_ThreadInitArgsDefault(), net);
}

void DN_Net_CurlDeinit(DN_NetCore *net)
{
  DN_NetCurlCore *curl = DN_Cast(DN_NetCurlCore *) net->context;
  curl->kill_thread    = true;
  curl_multi_wakeup(curl->thread_curlm);
  DN_Os_ThreadJoin(&curl->thread, UINT32_MAX, DN_TcDeinitArenas_Yes);
}

static DN_NetRequestHandle DN_Net_CurlDoRequest_(DN_NetCore *net, DN_Str8 url, DN_Str8 method, DN_NetDoHTTPArgs const *args, DN_NetRequestType type)
{
  // NOTE: Allocate the request
  DN_NetCurlCore     *curl_core = DN_Cast(DN_NetCurlCore *) net->context;
  DN_NetRequest      *req       = NULL;
  DN_NetRequestHandle result    = DN_ZeroInit;
  {
    // NOTE: The free list is modified by both the calling thread and the CURLM thread (which ticks
    // all the requests in the background for us)
    for (DN_Os_MutexScope(&curl_core->list_mutex)) {
      req = curl_core->free_list;
      DN_DoublyLLDetach(curl_core->free_list, req);
      if (req) {
        DN_Assert(curl_core->free_count);
        curl_core->free_count--;
      }
    }

    if (req) {
      DN_AssertF(req->mem->curr->used == DN_ARENA_HEADER_SIZE,
                "A reused request from the free-list should have its memory reset essentially to "
                "zero. If this isn't the case then we're leaking memory and have forgotten to "
                "reset the arena before putting the request back into the free list. Request has "
                "used %s.", DN_Str8x32FromByteCountU64Auto(req->mem->curr->used).data);
    } else{
      // NOTE: None in the free list so allocate one
      DN_Os_MutexLock(&curl_core->list_mutex);
      DN_U64 arena_pos            = DN_MemListPos(net->arena.mem);
      req                         = DN_ArenaNewZ(&net->arena, DN_NetRequest);
      DN_NetCurlRequest *curl_req = DN_ArenaNewZ(&net->arena, DN_NetCurlRequest);
      if (!req || !curl_req) {
        DN_MemListPopTo(net->arena.mem, arena_pos);
        DN_Os_MutexUnlock(&curl_core->list_mutex);
        return result;
      }
      DN_Os_MutexUnlock(&curl_core->list_mutex);

      curl_req->handle = DN_Cast(CURL *) curl_easy_init();
      req->context[0]  = DN_Cast(DN_UPtr) curl_req;
    }
  }

  // NOTE: Setup the request
  DN_NetCurlRequest *curl_req = DN_Net_CurlRequestFromRequest_(req);
  {
    result                 = DN_Net_SetupRequest(req, url, method, args, type);
    req->context[1]        = DN_Cast(DN_UPtr) net;
    curl_req->str8_builder = DN_Str8BuilderFromArena(&req->start_response_arena);
  }

  // NOTE: Setup the request for curl API
  {
    CURL *curl = curl_req->handle;
    curl_easy_setopt(curl, CURLOPT_PRIVATE, req);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_req->error);

    // NOTE: Perform request and read all response headers before handing
    // control back to app.
    curl_easy_setopt(curl, CURLOPT_URL, req->url.data);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1);

    // NOTE: Setup response handler
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, DN_Net_CurlHTTPCallback_);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, req);

    // NOTE: Assign HTTP headers
    for (DN_ForItSize(it, DN_Str8, req->args.headers, req->args.headers_size)) {
      DN_Assert(it.data->data[it.data->count] == 0);
      curl_req->slist = curl_slist_append(curl_req->slist, it.data->data);
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, curl_req->slist);

    // NOTE: Setup handle for protocol
    switch (req->type) {
      case DN_NetRequestType_Nil: DN_AssertInvalidCodePath; break;

      case DN_NetRequestType_WS: {
        curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L);
      } break;

      case DN_NetRequestType_HTTP: {
        DN_Str8 const GET  = DN_Str8Lit("GET");
        DN_Str8 const POST = DN_Str8Lit("POST");

        if (DN_Str8EqInsensitive(req->method, GET)) {
          curl_easy_setopt(curl, CURLOPT_HTTPGET, 1);
        } else if (DN_Str8EqInsensitive(req->method, POST)) {
          curl_easy_setopt(curl, CURLOPT_POST, 1);
          if (req->args.payload.count > DN_Gigabytes(2))
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, req->args.payload.count);
          else
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, req->args.payload.count);
          curl_easy_setopt(curl, CURLOPT_COPYPOSTFIELDS, req->args.payload.data);
        } else {
          DN_AssertInvalidCodePathF("Unimplemented");
        }
      } break;
    }

    // NOTE: Handle basic auth
    if (req->args.flags & DN_NetDoHTTPFlags_BasicAuth) {
      if (req->args.username.count && req->args.password.count) {
        DN_Assert(req->args.username.data[req->args.username.count] == 0);
        DN_Assert(req->args.password.data[req->args.password.count] == 0);
        curl_easy_setopt(curl, CURLOPT_USERNAME, req->args.username.data);
        curl_easy_setopt(curl, CURLOPT_PASSWORD, req->args.password.data);
      }
    }

    if (req->args.flags & DN_NetDoHTTPFlags_DisableSSLVerify) {
      // NOTE: Disable peer verification (checks if cert is signed by trusted CA)
      // NOTE: Disable host verification (checks if cert matches hostname)
      curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
      curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }
  }

  // NOTE: Dispatch the request to the CURL thread
  {
    // NOTE: Immediately add the request to the request list so it happens "atomically" in the
    // calling thread. If the calling thread deinitialises this layer before the CURL thread can be
    // pre-empted, we can lose track of this request.
    for (DN_Os_MutexScope(&curl_core->list_mutex)) {
      DN_DoublyLLAppend(curl_core->request_list, req);
      curl_core->request_count++;
    }

    // NOTE: Enqueue request to go into CURL's ring queue. The CURL thread will sleep and wait for
    // bytes to come in for the request and then dump the response into the done list to be consumed
    // via wait for response
    DN_NetCurlRingEvent_ event = DN_ZeroInit;
    event.type                 = DN_NetCurlRingEventType_DoRequest;
    event.request              = result;
    for (DN_Os_MutexScope(&curl_core->ring_mutex)) {
      DN_Assert(DN_RingHasSpace(&curl_core->ring, sizeof(event)));
      DN_RingWriteStruct(&curl_core->ring, &event);
    }

    curl_multi_wakeup(curl_core->thread_curlm);
  }

  return result;
}

DN_NetRequestHandle DN_Net_CurlDoHTTP(DN_NetCore *net, DN_Str8 url, DN_Str8 method, DN_NetDoHTTPArgs const *args)
{
  DN_NetRequestHandle result = DN_Net_CurlDoRequest_(net, url, method, args, DN_NetRequestType_HTTP);
  return result;
}

DN_NetRequestHandle DN_Net_CurlDoWSArgs(DN_NetCore *net, DN_Str8 url, DN_NetDoHTTPArgs const *args)
{
  DN_NetRequestHandle result = DN_Net_CurlDoRequest_(net, url, DN_Str8Lit(""), args, DN_NetRequestType_WS);
  return result;
}

DN_NetRequestHandle DN_Net_CurlDoWS(DN_NetCore *net, DN_Str8 url)
{
  DN_NetRequestHandle result = DN_Net_CurlDoWSArgs(net, url, NULL);
  return result;
}

void DN_Net_CurlDoWSSend(DN_NetRequestHandle handle, DN_Str8 payload, DN_NetWSSend send)
{
  DN_NetRequest *req = DN_Net_RequestFromHandle(handle);
  if (!req)
    return;

  DN_NetCore     *net  = DN_Net_CurlNetFromRequest(req);
  DN_NetCurlCore *curl = DN_Cast(DN_NetCurlCore *) net->context;
  DN_Assert(curl);

  DN_NetCurlRingEvent_ event = DN_ZeroInit;
  event.type                 = DN_NetCurlRingEventType_SendWS;
  event.request              = handle;
  event.ws_send_size         = payload.count;
  event.ws_send              = send;

  for (DN_Os_MutexScope(&curl->ring_mutex)) {
    DN_Assert(DN_RingHasSpace(&curl->ring, sizeof(event) + payload.count));
    DN_RingWriteStruct(&curl->ring, &event);
    DN_RingWrite(&curl->ring, payload.data, payload.count);
  }
  curl_multi_wakeup(curl->thread_curlm);
}

static DN_NetResponse DN_Net_CurlHandleFinishedRequest_(DN_NetCurlCore *curl, DN_NetRequest *req, DN_Arena *arena)
{
  // NOTE: Generate the response, copy out the strings into the user given memory
  DN_NetResponse     result   = req->response;
  DN_NetCurlRequest *curl_req = DN_Net_CurlRequestFromRequest_(req);
  {
    result.body = DN_Str8FromStr8BuilderArena(&curl_req->str8_builder, arena);
    if (result.error_str8.count)
      result.error_str8 = DN_Str8FromStr8Arena(result.error_str8, arena);
  }

  bool continue_ws_request = false;
  if (req->type == DN_NetRequestType_WS &&
      req->response.state != DN_NetResponseState_Error &&
      req->response.state != DN_NetResponseState_WSClose) {
    continue_ws_request = true;
  }

  // NOTE: Put the request into the requisite list
  for (DN_Os_MutexScope(&curl->list_mutex)) {
    // NOTE: Dequeue the request, it _must_ have been in the response list at this point for it to
    // have ben waitable in the first place.
    DN_AssertF(DN_Net_CurlRequestIsInList(curl->response_list, req),
               "A completed response should only signal the completion semaphore when it's in the response list");
    DN_DoublyLLDetach(curl->response_list, req);
    DN_Assert(curl->response_count);
    curl->response_count--;

    // NOTE: A websocket that is continuing to get data should go back into the request list because
    // there's more data to be received. All other requests need to go into the deinit list (so that
    // we keep track of it in the time inbetween it takes for the CURL thread to be scheduled and
    // release the CURL handle from CURLM and release resources e.t.c.)
    if (continue_ws_request) {
      DN_DoublyLLAppend(curl->request_list, req);
      curl->request_count++;
    } else {
      DN_DoublyLLAppend(curl->deinit_list, req);
      curl->deinit_count++;
    }
  }

  // NOTE: Submit the post-request event to the CURL thread
  DN_NetCurlRingEvent_ event = DN_ZeroInit;
  event.request              = DN_Net_HandleFromRequest(req);
  if (continue_ws_request) {
    event.type = DN_NetCurlRingEventType_ReceivedWSReceipt;
  } else {
    // NOTE: Deinit _has_ to be sent to the CURL thread because we need to remove the CURL handle
    // from the CURLM instance and the CURL thread uses the CURLM instance (e.g. CURLM is not thread
    // safe)
    event.type = DN_NetCurlRingEventType_DeinitRequest;
  }

  for (DN_Os_MutexScope(&curl->ring_mutex)) {
    DN_Assert(DN_RingHasSpace(&curl->ring, sizeof(event)));
    DN_RingWriteStruct(&curl->ring, &event);
  }
  curl_multi_wakeup(curl->thread_curlm);

  return result;
}

DN_NetResponse DN_Net_CurlWaitForResponse(DN_NetRequestHandle handle, DN_Arena *arena, DN_U32 timeout_ms)
{
  DN_NetResponse result = DN_ZeroInit;
  DN_NetRequest *req    = DN_Net_RequestFromHandle(handle);
  if (!req)
    return result;

  DN_NetCore     *net  = DN_Cast(DN_NetCore *) req->context[1];
  DN_NetCurlCore *curl = DN_Cast(DN_NetCurlCore *) net->context;
  DN_Assert(curl);

  DN_OsSemaphoreWaitResult wait = DN_Os_SemaphoreWait(&req->completion_sem, timeout_ms);
  if (wait != DN_OsSemaphoreWaitResult_Success)
    return result;

  // NOTE: Decrement the global 'request done' completion semaphore since the user consumed the
  // request individually.
  DN_OsSemaphoreWaitResult net_wait_result = DN_Os_SemaphoreWait(&net->completion_sem, 0 /*timeout_ms*/);
  DN_AssertF(net_wait_result == DN_OsSemaphoreWaitResult_Success, "Wait result was: %zu", DN_Cast(DN_USize) net_wait_result);

  // NOTE: Finish handling the response
  result = DN_Net_CurlHandleFinishedRequest_(curl, req, arena);
  return result;
}

DN_NetResponse DN_Net_CurlWaitForAnyResponse(DN_NetCore *net, DN_Arena *arena, DN_U32 timeout_ms)
{
  DN_NetCurlCore *curl = DN_Cast(DN_NetCurlCore *) net->context;
  DN_Assert(curl);

  DN_NetResponse           result   = DN_ZeroInit;
  DN_OsSemaphoreWaitResult req_wait = DN_Os_SemaphoreWait(&net->completion_sem, timeout_ms);
  if (req_wait != DN_OsSemaphoreWaitResult_Success)
    return result;

  // NOTE: Just grab the handle, handle finished request will dequeue for us
  DN_NetRequestHandle handle = DN_ZeroInit;
  for (DN_Os_MutexScope(&curl->list_mutex)) {
    DN_Assert(curl->response_list);
    handle = DN_Net_HandleFromRequest(curl->response_list);
  }

  // NOTE: Decrement the request's completion semaphore since the user consumed the global semaphore
  DN_NetRequest           *req      = DN_Net_RequestFromHandle(handle);
  DN_OsSemaphoreWaitResult net_wait = DN_Os_SemaphoreWait(&req->completion_sem, 0 /*timeout_ms*/);
  DN_AssertF(net_wait == DN_OsSemaphoreWaitResult_Success, "Wait result was: %zu", DN_Cast(DN_USize) net_wait);

  // NOTE: Finish handling the response
  result = DN_Net_CurlHandleFinishedRequest_(curl, req, arena);
  return result;
}
#endif // #if DN_WITH_NET_CURL

#if DN_WITH_NET_EMSCRIPTEN
#include <emscripten.h>
#include <emscripten/fetch.h>
#include <emscripten/websocket.h>

typedef struct DN_NetEmcWSEvent DN_NetEmcWSEvent;
struct DN_NetEmcWSEvent
{
  DN_NetResponseState state;
  DN_Str8             payload;
  DN_NetEmcWSEvent   *next;
};

typedef struct DN_NetEmcCore DN_NetEmcCore;
struct DN_NetEmcCore
{
  DN_Pool        pool;
  DN_NetRequest *response_list; // Responses received that are to be deqeued via wait for response
  DN_NetRequest *free_list;     // Request pool that new requests will use before allocating
};

typedef struct DN_NetEmcRequest DN_NetEmcRequest;
struct DN_NetEmcRequest
{
  int               socket;
  DN_NetEmcWSEvent *first_event;
  DN_NetEmcWSEvent *last_event;
};

DN_NetInterface DN_Net_EmcInterface()
{
  DN_NetInterface result      = DN_ZeroInit;
  result.init                  = DN_Net_EmcInit;
  result.deinit                = DN_Net_EmcDeinit;
  result.do_http               = DN_Net_EmcDoHTTP;
  result.do_ws                 = DN_Net_EmcDoWS;
  result.do_ws_send            = DN_Net_EmcDoWSSend;
  result.wait_for_response     = DN_Net_EmcWaitForResponse;
  result.wait_for_any_response = DN_Net_EmcWaitForAnyResponse;
  return result;
}

static DN_NetEmcWSEvent *DN_Net_EmcAllocWSEvent_(DN_NetRequest *request)
{
  // NOTE: Allocate the event and attach to the request
  DN_NetEmcRequest *emc_request = DN_Cast(DN_NetEmcRequest *) request->context[1];
  DN_NetEmcWSEvent *result      = DN_ArenaNew(&request->start_response_arena, DN_NetEmcWSEvent, DN_ZMem_Yes);
  DN_Assert(result);
  if (result) {
    if (!emc_request->first_event)
      emc_request->first_event = result;
    if (emc_request->last_event)
      emc_request->last_event->next = result;
    emc_request->last_event = result;
  }
  return result;
}

static void DN_Net_EmcOnRequestDone_(DN_NetCore *net, DN_NetRequest *request)
{
  // NOTE: This may be call multiple times on the same request if we get multiple responses when we
  // yield to the javascript event loop, e.g. the application received multiple WS payloads before
  // it waited and consequently consumed the response from the payload.
  //
  // So if the next pointer is already set, then it should be that the request is already enqueued.
  DN_NetEmcCore *emc = DN_Cast(DN_NetEmcCore *) net->context;
  if (!request->next && !request->prev && request != emc->response_list) {
    request->prev = NULL;
    request->next = emc->response_list;
    if (emc->response_list)
      emc->response_list->prev = request;
    emc->response_list = request;
  }
  DN_Os_SemaphoreIncrement(&net->completion_sem, 1);
  DN_Os_SemaphoreIncrement(&request->completion_sem, 1);
}

static bool DN_Net_EmcWSOnOpen(int eventType, EmscriptenWebSocketOpenEvent const *event, void *user_data)
{
  DN_NetRequest    *req       = DN_Cast(DN_NetRequest *) user_data;
  DN_NetCore       *net       = DN_Cast(DN_NetCore *) req->context[0];
  DN_NetEmcWSEvent *net_event = DN_Net_EmcAllocWSEvent_(req);
  net_event->state            = DN_NetResponseState_WSOpen;
  DN_Net_EmcOnRequestDone_(net, req);
  return true;
}

static bool DN_Net_EmcWSOnMessage(int eventType, const EmscriptenWebSocketMessageEvent *event, void *user_data)
{
  DN_NetRequest    *req       = DN_Cast(DN_NetRequest *) user_data;
  DN_NetCore       *net       = DN_Cast(DN_NetCore *) req->context[0];
  DN_NetEmcWSEvent *net_event = DN_Net_EmcAllocWSEvent_(req);
  net_event->state            = event->isText ? DN_NetResponseState_WSText : DN_NetResponseState_WSBinary;
  if (event->numBytes > 0)
    net_event->payload = DN_Str8FromPtrArena(event->data, event->numBytes, &req->start_response_arena);
  DN_Net_EmcOnRequestDone_(net, req);
  return true;
}

static bool DN_Net_EmcWSOnError(int eventType, EmscriptenWebSocketErrorEvent const *event, void *user_data)
{
  DN_NetRequest    *req       = DN_Cast(DN_NetRequest *) user_data;
  DN_NetCore       *net       = DN_Cast(DN_NetCore *) req->context[0];
  DN_NetEmcWSEvent *net_event = DN_Net_EmcAllocWSEvent_(req);
  net_event->state            = DN_NetResponseState_Error;
  DN_Net_EmcOnRequestDone_(net, req);
  return true;
}

static bool DN_Net_EmcWSOnClose(int eventType, EmscriptenWebSocketCloseEvent const *event, void *user_data)
{
  DN_NetRequest    *req       = DN_Cast(DN_NetRequest *) user_data;
  DN_NetCore       *net       = DN_Cast(DN_NetCore *) req->context[0];
  DN_NetEmcWSEvent *net_event = DN_Net_EmcAllocWSEvent_(req);
  net_event->state            = DN_NetResponseState_WSClose;
  net_event->payload          = DN_Str8FmtArena(&req->start_response_arena,
                                                    "Websocket closed '%.*s': (%u) %s (was %s close)",
                                                    DN_Str8PrintFmt(req->url),
                                                    event->code,
                                                    event->reason,
                                                    event->wasClean ? "clean" : "unclean");
  DN_Net_EmcOnRequestDone_(net, req);
  return true;
}

static void DN_Net_EmcHTTPSuccessCallback(emscripten_fetch_t *fetch)
{
  DN_NetRequest *req        = DN_Cast(DN_NetRequest *) fetch->userData;
  DN_NetCore    *net        = DN_Cast(DN_NetCore *) req->context[0];
  req->response.http_status = fetch->status;
  req->response.state       = DN_NetResponseState_HTTP;
  req->response.body        = DN_Str8FromStr8Arena(DN_Str8FromPtr(fetch->data, fetch->numBytes - 1), &req->arena);
  DN_Net_EmcOnRequestDone_(net, req);
}

static void DN_Net_EmcHTTPFailCallback(emscripten_fetch_t *fetch)
{
  DN_NetRequest *req        = DN_Cast(DN_NetRequest *) fetch->userData;
  DN_NetCore    *net        = DN_Cast(DN_NetCore *) req->context[0];
  req->response.http_status = fetch->status;
  req->response.state       = DN_NetResponseState_Error;
  DN_Net_EmcOnRequestDone_(net, req);
}

static void DN_Net_EmcHTTPProgressCallback(emscripten_fetch_t *fetch)
{
}

void DN_Net_EmcInit(DN_NetCore *net, char *base, DN_U64 base_size)
{
  DN_Net_BaseInit(net, base, base_size);
  DN_NetEmcCore *emc = DN_ArenaNew(&net->arena, DN_NetEmcCore, DN_ZMem_Yes);
  emc->pool          = DN_PoolFromArena(&net->arena, 0);
  net->context       = emc;
}

void DN_Net_EmcDeinit(DN_NetCore *net)
{
  (void)net;
  // TODO: Track all the request handles and clean it up
}

static DN_NetRequest *DN_Net_EmcAllocRequest_(DN_NetCore *net)
{
  // NOTE: Allocate request
  DN_NetEmcCore *emc = DN_Cast(DN_NetEmcCore *) net->context;
  DN_NetRequest *result = emc->free_list;
  if (result) {
    emc->free_list = emc->free_list->next;
    result->next   = NULL;
    DN_Assert(result->prev == NULL);
    if (emc->free_list) {
      DN_Assert(emc->free_list->prev == NULL);
    }
  } else {
    result             = DN_ArenaNew(&net->arena, DN_NetRequest, DN_ZMem_Yes);
    result->context[1] = DN_Cast(DN_UPtr) DN_ArenaNew(&net->arena, DN_NetEmcRequest, DN_ZMem_Yes);
  }

  // NOTE: Setup some emscripten specific data into our request context
  if (result)
    result->context[0] = DN_Cast(DN_UPtr) net;
  return result;
}

DN_NetRequestHandle DN_Net_EmcDoHTTP(DN_NetCore *net, DN_Str8 url, DN_Str8 method, DN_NetDoHTTPArgs const *args)
{
  DN_NetRequest      *req    = DN_Net_EmcAllocRequest_(net);
  DN_NetRequestHandle result = DN_Net_SetupRequest(req, url, method, args, DN_NetRequestType_HTTP);

  // NOTE: Setup the HTTP request via Emscripten
  emscripten_fetch_attr_t fetch_attribs = DN_ZeroInit;
  {
    DN_Assert(req->args.payload.data[req->args.payload.count] == 0);
    DN_Assert(req->url.data[req->url.count] == 0);

    // NOTE: Setup request for emscripten
    emscripten_fetch_attr_init(&fetch_attribs);

    fetch_attribs.requestData     = req->args.payload.data;
    fetch_attribs.requestDataSize = req->args.payload.count;
    DN_Assert(req->method.count < DN_ArrayCountU(fetch_attribs.requestMethod));
    DN_Memcpy(fetch_attribs.requestMethod, req->method.data, req->method.count);
    fetch_attribs.requestMethod[req->method.count] = 0;

    // NOTE: Assign HTTP headers
    if (req->args.headers_size) {
      char **headers = DN_ArenaNewArray(&req->start_response_arena, char *, req->args.headers_size + 1, DN_ZMem_Yes);
      for (DN_ForItSize(it, DN_Str8, req->args.headers, req->args.headers_size)) {
      DN_Assert(it.data->data[it.data->count] == 0);
        headers[it.index] = it.data->data;
      }
      fetch_attribs.requestHeaders = headers;
    }

    // NOTE: Handle basic auth
    if (req->args.flags & DN_NetDoHTTPFlags_BasicAuth) {
      if (req->args.username.count && req->args.password.count) {
        DN_Assert(req->args.username.data[req->args.username.count] == 0);
        DN_Assert(req->args.password.data[req->args.password.count] == 0);
        fetch_attribs.withCredentials = true;
        fetch_attribs.userName        = req->args.username.data;
        fetch_attribs.password        = req->args.password.data;
      }
    }

    // NOTE: It would be nice to use EMSCRIPTEN_FETCH_STREAM_DATA however
    // emscripten has this note on the current version I'm using that this is
    // only supported in Firefox so this is a no-go.
    //
    //   > If passed, the intermediate streamed bytes will be passed in to the
    //   > onprogress() handler. If not specified, the onprogress() handler will still
    //   > be called, but without data bytes.  Note: Firefox only as it depends on
    //   > 'moz-chunked-arraybuffer'.
    fetch_attribs.attributes = EMSCRIPTEN_FETCH_LOAD_TO_MEMORY;
    fetch_attribs.onsuccess  = DN_Net_EmcHTTPSuccessCallback;
    fetch_attribs.onerror    = DN_Net_EmcHTTPFailCallback;
    fetch_attribs.onprogress = DN_Net_EmcHTTPProgressCallback;
    fetch_attribs.userData   = req;
  }

  // NOTE: Dispatch the asynchronous fetch
  emscripten_fetch(&fetch_attribs, req->url.data);
  return result;
}

DN_NetRequestHandle DN_Net_EmcDoWS(DN_NetCore *net, DN_Str8 url)
{
  DN_Assert(emscripten_websocket_is_supported());
  DN_NetRequest      *req    = DN_Net_EmcAllocRequest_(net);
  DN_NetRequestHandle result = DN_Net_SetupRequest(req, url, /*method=*/DN_Str8Lit(""), /*args=*/NULL, DN_NetRequestType_WS);
  if (!req)
    return result;

  // NOTE: Create the websocket request and dispatch it via emscripten
  EmscriptenWebSocketCreateAttributes attr;
  emscripten_websocket_init_create_attributes(&attr);
  attr.url = req->url.data;

  DN_NetEmcRequest *emc_request = DN_Cast(DN_NetEmcRequest *) req->context[1];
  emc_request->socket           = emscripten_websocket_new(&attr);
  DN_Assert(emc_request->socket > 0);
  emscripten_websocket_set_onopen_callback(emc_request->socket, /*userData=*/req, DN_Net_EmcWSOnOpen);
  emscripten_websocket_set_onmessage_callback(emc_request->socket, /*userData=*/req, DN_Net_EmcWSOnMessage);
  emscripten_websocket_set_onerror_callback(emc_request->socket, /*userData=*/req, DN_Net_EmcWSOnError);
  emscripten_websocket_set_onclose_callback(emc_request->socket, /*userData=*/req, DN_Net_EmcWSOnClose);

  return result;
}

void DN_Net_EmcDoWSSend(DN_NetRequestHandle handle, DN_Str8 data, DN_NetWSSend send)
{
  DN_AssertF(send == DN_NetWSSend_Binary || send == DN_NetWSSend_Text || send == DN_NetWSSend_Close,
             "Unimplemented, Emscripten only supports some of the available operations");
  int            result      = 0;
  DN_NetRequest *request_ptr = DN_Cast(DN_NetRequest *) handle.handle;
  if (request_ptr && request_ptr->gen == handle.gen) {
    DN_Assert(request_ptr->type == DN_NetRequestType_WS);
    DN_NetEmcRequest *emc_request = DN_Cast(DN_NetEmcRequest *) request_ptr->context[1];
    switch (send) {
      default: DN_AssertInvalidCodePath; break;
      case DN_NetWSSend_Text: {
        DN_U64  pos                  = DN_MemListPos(request_ptr->start_response_arena.mem);
        DN_Str8 data_null_terminated = DN_Str8FromStr8Arena(data, &request_ptr->start_response_arena);
        result                       = emscripten_websocket_send_utf8_text(emc_request->socket, data_null_terminated.data);
        DN_MemListPopTo(request_ptr->start_response_arena.mem, pos);
      } break;

      case DN_NetWSSend_Binary: {
        result = emscripten_websocket_send_binary(emc_request->socket, data.data, data.count);
      } break;

      case DN_NetWSSend_Close: {
        result = emscripten_websocket_close(emc_request->socket, 0, NULL);
      } break;
    }
  }
  // TODO: Handle result, the header file doesn't really elucidate what this result value is
  (void)result;
}

static DN_NetResponse DN_Net_EmcHandleFinishedRequest_(DN_NetCore *net, DN_NetEmcCore *emc, DN_NetRequestHandle handle, DN_NetRequest *request, DN_Arena *arena)
{
  // NOTE: Generate the response, copy out the strings into the user given memory
  DN_NetEmcRequest *emc_request     = DN_Cast(DN_NetEmcRequest *) request->context[1];
  DN_NetResponse    result          = request->response;
  bool              end_request     = true;
  bool              dequeue_request = true;
  if (request->type == DN_NetRequestType_HTTP) {
    result.body = DN_Str8FromStr8Arena(result.body, arena);
  } else {
    // NOTE: Get emscripten contexts
    DN_NetEmcWSEvent *emc_event = emc_request->first_event;
    DN_Assert(emc_event);

    DN_AssertF((emc_event->state >= DN_NetResponseState_WSOpen && emc_event->state <= DN_NetResponseState_WSPong) || emc_event->state == DN_NetResponseState_Error,
               "emc_event=%p", emc_event);

    // NOTE: Build the result
    result.state   = emc_event->state;
    result.request = handle;
    result.body    = DN_Str8FromStr8Arena(emc_event->payload, arena);

    // NOTE: Advance the event list
    {
      if (emc_request->first_event == emc_request->last_event) {
        emc_request->last_event = emc_request->last_event->next;
        DN_Assert(emc_request->first_event->next == emc_request->last_event);
      }
      emc_request->first_event = emc_event->next;

      // NOTE: If there's still an event on the request then we do not dequeue the request from the
      // response list. The user can still "wait" for a response to read more data from it.
      if (emc_request->first_event)
        dequeue_request = false;
    }

    if (result.state != DN_NetResponseState_WSClose)
      end_request = false;
  }

  // NOTE: Remove request from the response list which is doubly-linked
  if (dequeue_request) {
    if (request->prev) {
      DN_AssertF(request->prev->next == request, "next=%p vs request=%p", request->prev->next, request);
      request->prev->next = request->next;
    }

    if (request->next) {
      DN_AssertF(request->next->prev == request, "prev=%p vs request=%p", request->next->prev, request);
      request->next->prev = request->prev;
    }

    if (request == emc->response_list)
      emc->response_list = emc->response_list->next;

    request->prev = NULL;
    request->next = NULL;
    DN_Assert(emc_request->first_event == NULL);
    DN_Assert(emc_request->last_event == NULL);

    // NOTE: Deallocate the memory used in the request and reset the string builder (as all
    // payload(s) have been read from the request).
    if (!end_request)
      DN_ArenaTempEnd(&request->start_response_arena, DN_ArenaReset_Yes);
  }

  if (end_request) {
    emscripten_websocket_delete(emc_request->socket);
    emc_request->socket = 0;

    DN_NetEmcCore *emc = DN_Cast(DN_NetEmcCore *) net->context;
    request->next      = emc->free_list;
    request->prev      = NULL;
    emc->free_list     = request;

    DN_Assert(emc_request->first_event == NULL);
    DN_Assert(emc_request->last_event == NULL);
    DN_Net_RequestRecycle(request);
  }

  return result;
}

static DN_OsSemaphoreWaitResult DN_Net_EmcSemaphoreWait_(DN_OsSemaphore *sem, DN_U32 timeout_ms)
{
  // NOTE: In emscripten you can't just block on the semaphore with 'timeout_ms' because it needs
  // to yield to the javascript's event loop otherwise the fetching step cannot progress. Instead
  // we use a timeout of 0 to just immediately check if the semaphore has been signalled, if not,
  // then we yield to the event loop by calling sleep.
  //
  // Once yielded, fetch will execute and eventually in the callback it will signal the semaphore
  // where it'll return and we can break out of the simulated "timeout".
  DN_OsSemaphoreWaitResult result               = DN_ZeroInit;
  DN_U32                   timeout_remaining_ms = timeout_ms;
  DN_F64                   begin_ms             = emscripten_get_now();
  for (;;) {
    result = DN_Os_SemaphoreWait(sem, 0);
    if (result == DN_OsSemaphoreWaitResult_Success)
      break;
    if (timeout_remaining_ms <= 0)
      break;

    emscripten_sleep(100 /*ms*/);
    DN_F64   end_ms      = emscripten_get_now();
    DN_USize duration_ms = DN_Cast(DN_USize)(end_ms - begin_ms);
    timeout_remaining_ms = timeout_remaining_ms >= duration_ms ? timeout_remaining_ms - duration_ms : 0;
    begin_ms             = end_ms;
  }
  return result;
}

DN_NetResponse DN_Net_EmcWaitForResponse(DN_NetRequestHandle handle, DN_Arena *arena, DN_U32 timeout_ms)
{
  DN_NetResponse result      = DN_ZeroInit;
  DN_NetRequest *request_ptr = DN_Cast(DN_NetRequest *) handle.handle;
  if (request_ptr && request_ptr->gen == handle.gen) {
    DN_NetCore    *net = DN_Cast(DN_NetCore *) request_ptr->context[0];
    DN_NetEmcCore *emc = DN_Cast(DN_NetEmcCore *) net->context;
    DN_Assert(emc);
    DN_OsSemaphoreWaitResult wait = DN_Net_EmcSemaphoreWait_(&request_ptr->completion_sem, timeout_ms);
    if (wait != DN_OsSemaphoreWaitResult_Success)
      return result;

    result = DN_Net_EmcHandleFinishedRequest_(net, emc, handle, request_ptr, arena);

    // NOTE: Decrement the global 'request done' completion semaphore since the user consumed the
    // request individually.
    DN_OsSemaphoreWaitResult net_wait_result = DN_Os_SemaphoreWait(&net->completion_sem, 0 /*timeout_ms*/);
    DN_AssertF(net_wait_result == DN_OsSemaphoreWaitResult_Success, "Wait result was: %zu", DN_Cast(DN_USize) net_wait_result);
  }
  return result;
}

DN_NetResponse DN_Net_EmcWaitForAnyResponse(DN_NetCore *net, DN_Arena *arena, DN_U32 timeout_ms)
{
  DN_NetEmcCore *emc = DN_Cast(DN_NetEmcCore *) net->context;
  DN_Assert(emc);

  DN_NetResponse          result = DN_ZeroInit;
  DN_OsSemaphoreWaitResult wait   = DN_Net_EmcSemaphoreWait_(&net->completion_sem, timeout_ms);
  if (wait != DN_OsSemaphoreWaitResult_Success)
      return result;

  DN_AssertF(emc->response_list,
             "This should be set otherwise we bumped the completion sem without queueing into the "
             "done list or we forgot to wait on the global semaphore after a request finished");

  // NOTE: Decrement the request's completion semaphore since the user consumed the global semaphore
  DN_NetRequest           *request_ptr     = emc->response_list;
  DN_OsSemaphoreWaitResult net_wait_result = DN_Os_SemaphoreWait(&request_ptr->completion_sem, 0 /*timeout_ms*/);
  DN_AssertF(net_wait_result == DN_OsSemaphoreWaitResult_Success, "Wait result was: %zu", DN_Cast(DN_USize) net_wait_result);

  DN_NetRequestHandle request = DN_ZeroInit;
  request.handle              = DN_Cast(DN_UPtr) request_ptr;
  request.gen                 = request_ptr->gen;
  result                      = DN_Net_EmcHandleFinishedRequest_(net, emc, request, request_ptr, arena);

  return result;
}
#endif // #if DN_WITH_NET_EMSCRIPTEN
