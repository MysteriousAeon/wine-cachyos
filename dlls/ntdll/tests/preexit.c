/* Wine private normal-process-exit hook tests. */
#include <windows.h>
#include "wine/test.h"

typedef void (WINAPI *preexit_callback)( void *context );
typedef BOOL (WINAPI *register_preexit_callback)( preexit_callback, void *, HMODULE );
typedef BOOL (WINAPI *unregister_preexit_callback)( preexit_callback, void * );
typedef BOOL (WINAPI *set_process_exit_test_hook)( preexit_callback, void * );
typedef void (WINAPI *exit_user_process)( DWORD );

enum callback_mode
{
    CALLBACK_NORMAL,
    CALLBACK_RECURSIVE_EXIT,
};

struct callback_state
{
    LONG calls;
    LONG mode;
    LONG loader_finished;
    LONG racer_reached_boundary;
    LONG callback_saw_workers;
    LONG recursive_exit_returned;
    LONG exit_boundaries;
};

static struct callback_state *state;
static HANDLE callback_event, loader_done, racer_boundary;
static exit_user_process rtl_exit;

static void WINAPI callback( void *context )
{
    struct callback_state *data = context;

    InterlockedIncrement( &data->calls );
    SetEvent( callback_event );
    if (data->mode == CALLBACK_RECURSIVE_EXIT)
    {
        rtl_exit( 99 ); /* Must return to this outer callback. */
        InterlockedExchange( &data->recursive_exit_returned, 1 );
        return;
    }
    if (WaitForSingleObject( loader_done, 5000 ) == WAIT_OBJECT_0 &&
        WaitForSingleObject( racer_boundary, 5000 ) == WAIT_OBJECT_0)
        InterlockedExchange( &data->callback_saw_workers, 1 );
}

static void WINAPI exit_boundary_hook( void *context )
{
    struct callback_state *data = context;

    /* The outer caller is first. The second notification is from the racing
     * RtlExitUserProcess immediately before it attempts process_exit_section. */
    if (InterlockedIncrement( &data->exit_boundaries ) == 2)
    {
        InterlockedExchange( &data->racer_reached_boundary, 1 );
        SetEvent( racer_boundary );
    }
}

static DWORD WINAPI loader_thread( void *param )
{
    WaitForSingleObject( callback_event, INFINITE );
    if (LoadLibraryA( "version.dll" )) InterlockedExchange( &state->loader_finished, 1 );
    SetEvent( loader_done );
    return 0;
}

static DWORD WINAPI racing_exit_thread( void *param )
{
    WaitForSingleObject( callback_event, INFINITE );
    ExitProcess( 77 ); /* Must wait behind the callback-owning ExitProcess. */
    return 0;
}

static void run_child( int argc, char **argv )
{
    HANDLE mapping, thread;
    register_preexit_callback reg;
    set_process_exit_test_hook set_hook;
    HMODULE ntdll;

    ok( argc == 7, "unexpected argc %u\n", argc );
    mapping = OpenFileMappingA( FILE_MAP_ALL_ACCESS, FALSE, argv[3] );
    state = MapViewOfFile( mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(*state) );
    callback_event = OpenEventA( EVENT_ALL_ACCESS, FALSE, argv[4] );
    loader_done = OpenEventA( EVENT_ALL_ACCESS, FALSE, argv[5] );
    racer_boundary = OpenEventA( EVENT_ALL_ACCESS, FALSE, argv[6] );
    ntdll = GetModuleHandleA( "ntdll.dll" );
    reg = (register_preexit_callback)GetProcAddress( ntdll, "__wine_register_process_pre_exit_callback" );
    set_hook = (set_process_exit_test_hook)GetProcAddress( ntdll,
            "__wine_set_process_exit_test_hook" );
    if (!state || !callback_event || !loader_done || !racer_boundary || !reg || !set_hook ||
        !reg( callback, state, GetModuleHandleA( NULL ) )) ExitProcess( 11 );
    if (!set_hook( exit_boundary_hook, state )) ExitProcess( 12 );
    thread = CreateThread( NULL, 0, loader_thread, NULL, 0, NULL );
    CloseHandle( thread );
    thread = CreateThread( NULL, 0, racing_exit_thread, NULL, 0, NULL );
    CloseHandle( thread );
    ExitProcess( 23 );
}

static void run_recursive_child( int argc, char **argv )
{
    HANDLE mapping;
    register_preexit_callback reg;
    HMODULE ntdll;

    if (argc != 4) ExitProcess( 11 );
    mapping = OpenFileMappingA( FILE_MAP_ALL_ACCESS, FALSE, argv[3] );
    state = MapViewOfFile( mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(*state) );
    ntdll = GetModuleHandleA( "ntdll.dll" );
    reg = (register_preexit_callback)GetProcAddress( ntdll, "__wine_register_process_pre_exit_callback" );
    rtl_exit = (exit_user_process)GetProcAddress( ntdll, "RtlExitUserProcess" );
    if (!state || !reg || !rtl_exit || !reg( callback, state, GetModuleHandleA( NULL ) )) ExitProcess( 12 );
    ExitProcess( 23 );
}

static void test_registration( register_preexit_callback reg, unregister_preexit_callback unreg )
{
    struct callback_state local = {0};

    ok( !reg( NULL, &local, GetModuleHandleA( NULL ) ), "accepted NULL callback\n" );
    ok( reg( callback, &local, GetModuleHandleA( NULL ) ), "registration failed\n" );
    ok( !reg( callback, &local, GetModuleHandleA( NULL ) ), "accepted a second callback\n" );
    ok( unreg( callback, &local ), "unregistration failed\n" );
    ok( !unreg( callback, &local ), "double unregistration succeeded\n" );
}

static void test_exit_timing( char **argv )
{
    char mapping_name[64], callback_name[64], loader_name[64], racer_name[64], cmd[1024];
    HANDLE mapping, process, events[3];
    PROCESS_INFORMATION pi;
    STARTUPINFOA si = { sizeof(si) };
    DWORD status;

    sprintf( mapping_name, "wine-preexit-map-%08lx", GetCurrentProcessId() );
    sprintf( callback_name, "wine-preexit-callback-%08lx", GetCurrentProcessId() );
    sprintf( loader_name, "wine-preexit-loader-%08lx", GetCurrentProcessId() );
    sprintf( racer_name, "wine-preexit-racer-%08lx", GetCurrentProcessId() );
    mapping = CreateFileMappingA( INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                  sizeof(*state), mapping_name );
    state = MapViewOfFile( mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(*state) );
    ZeroMemory( state, sizeof(*state) );
    events[0] = CreateEventA( NULL, TRUE, FALSE, callback_name );
    events[1] = CreateEventA( NULL, TRUE, FALSE, loader_name );
    events[2] = CreateEventA( NULL, TRUE, FALSE, racer_name );
    sprintf( cmd, "\"%s\" preexit preexit-child %s %s %s %s", argv[0], mapping_name,
             callback_name, loader_name, racer_name );
    ok( CreateProcessA( argv[0], cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi ),
        "CreateProcess failed %lu\n", GetLastError() );
    process = pi.hProcess;
    CloseHandle( pi.hThread );
    ok( WaitForSingleObject( process, 10000 ) == WAIT_OBJECT_0, "child did not exit\n" );
    ok( GetExitCodeProcess( process, &status ) && status == 23, "exit status %lu\n", status );
    ok( state->calls == 1, "callback called %ld times\n", state->calls );
    ok( state->loader_finished, "worker could not run LoadLibrary during callback\n" );
    ok( state->racer_reached_boundary && state->callback_saw_workers,
        "racing ExitProcess did not reach the serialization boundary while callback was active\n" );
    CloseHandle( process );
    CloseHandle( events[0] );
    CloseHandle( events[1] );
    CloseHandle( events[2] );
    UnmapViewOfFile( state );
    CloseHandle( mapping );
}

static void test_recursive_exit( char **argv )
{
    char mapping_name[64], cmd[1024];
    HANDLE mapping, process;
    PROCESS_INFORMATION pi;
    STARTUPINFOA si = { sizeof(si) };
    DWORD status;

    sprintf( mapping_name, "wine-preexit-recursive-map-%08lx", GetCurrentProcessId() );
    mapping = CreateFileMappingA( INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                  sizeof(*state), mapping_name );
    state = MapViewOfFile( mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(*state) );
    ZeroMemory( state, sizeof(*state) );
    state->mode = CALLBACK_RECURSIVE_EXIT;
    sprintf( cmd, "\"%s\" preexit preexit-recursive-child %s", argv[0], mapping_name );
    ok( CreateProcessA( argv[0], cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi ),
        "CreateProcess failed %lu\n", GetLastError() );
    process = pi.hProcess;
    CloseHandle( pi.hThread );
    ok( WaitForSingleObject( process, 10000 ) == WAIT_OBJECT_0,
        "recursive-exit child did not exit\n" );
    ok( GetExitCodeProcess( process, &status ) && status == 23, "exit status %lu\n", status );
    ok( state->calls == 1, "recursive callback called %ld times\n", state->calls );
    ok( state->recursive_exit_returned, "recursive ExitProcess did not return to callback\n" );
    CloseHandle( process );
    UnmapViewOfFile( state );
    CloseHandle( mapping );
}

START_TEST(preexit)
{
    char **argv;
    int argc = winetest_get_mainargs( &argv );
    HMODULE ntdll = GetModuleHandleA( "ntdll.dll" );
    register_preexit_callback reg = (register_preexit_callback)GetProcAddress( ntdll,
            "__wine_register_process_pre_exit_callback" );
    unregister_preexit_callback unreg = (unregister_preexit_callback)GetProcAddress( ntdll,
            "__wine_unregister_process_pre_exit_callback" );

    if (argc > 2 && !strcmp( argv[2], "preexit-child" )) run_child( argc, argv );
    else if (argc > 2 && !strcmp( argv[2], "preexit-recursive-child" ))
        run_recursive_child( argc, argv );
    else
    {
        ok( reg != NULL && unreg != NULL, "private pre-exit API not exported\n" );
        if (reg && unreg)
        {
            test_registration( reg, unreg );
            test_exit_timing( argv );
            test_recursive_exit( argv );
        }
    }
}
