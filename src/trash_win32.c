/* path_trash on Windows: IFileOperation (Microsoft, "IFileOperation::DeleteItem") with the guard of Electron
   (shell/common/platform_util_win.cc, MoveItemToTrash): a progress sink that stops the operation when the shell would
   delete for good what it cannot recycle. */
#define COBJMACROS
#include "platform.h"
#include "win32_util.h"
#include "error_internal.h"

#include <windows.h>
#include <shobjidl.h>
#include <shellapi.h>

#ifndef PATH_CAP
#define PATH_CAP 4096
#endif

#ifndef FOFX_RECYCLEONDELETE
#define FOFX_RECYCLEONDELETE 0x00080000
#endif
#ifndef FOFX_ADDUNDORECORD
#define FOFX_ADDUNDORECORD 0x20000000
#endif

#define SINK IFileOperationProgressSink

static HRESULT STDMETHODCALLTYPE sink_query(SINK *sink, REFIID iid, void **out)
{
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IFileOperationProgressSink))
    {
        *out = sink;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
/* one object for the program: nothing to count */
static ULONG STDMETHODCALLTYPE sink_hold(SINK *sink)
{
    (void)sink;
    return 1;
}
static HRESULT STDMETHODCALLTYPE sink_plain(SINK *sink)
{
    (void)sink;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_finish(SINK *sink, HRESULT result)
{
    (void)sink, (void)result;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_pre_rename(SINK *sink, DWORD flags, IShellItem *item, LPCWSTR name)
{
    (void)sink, (void)flags, (void)item, (void)name;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_post_rename(SINK *sink, DWORD flags, IShellItem *item, LPCWSTR name,
                                                  HRESULT result, IShellItem *made)
{
    (void)sink, (void)flags, (void)item, (void)name, (void)result, (void)made;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_pre_move(SINK *sink, DWORD flags, IShellItem *item, IShellItem *folder,
                                               LPCWSTR name)
{
    (void)sink, (void)flags, (void)item, (void)folder, (void)name;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_post_move(SINK *sink, DWORD flags, IShellItem *item, IShellItem *folder,
                                                LPCWSTR name, HRESULT result, IShellItem *made)
{
    (void)sink, (void)flags, (void)item, (void)folder, (void)name, (void)result, (void)made;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_pre_delete(SINK *sink, DWORD flags, IShellItem *item)
{
    (void)sink, (void)item;
    return (flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) ? S_OK : E_ABORT;
}
static HRESULT STDMETHODCALLTYPE sink_post_delete(SINK *sink, DWORD flags, IShellItem *item, HRESULT result,
                                                  IShellItem *made)
{
    (void)sink, (void)flags, (void)item, (void)result, (void)made;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_pre_new(SINK *sink, DWORD flags, IShellItem *folder, LPCWSTR name)
{
    (void)sink, (void)flags, (void)folder, (void)name;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_post_new(SINK *sink, DWORD flags, IShellItem *folder, LPCWSTR name,
                                               LPCWSTR templ, DWORD attributes, HRESULT result, IShellItem *made)
{
    (void)sink, (void)flags, (void)folder, (void)name, (void)templ, (void)attributes, (void)result, (void)made;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_progress(SINK *sink, UINT total, UINT done)
{
    (void)sink, (void)total, (void)done;
    return S_OK;
}

static IFileOperationProgressSinkVtbl sink_table = {
    sink_query,     sink_hold,       sink_hold,       sink_plain,       sink_finish,   sink_pre_rename,
    sink_post_rename, sink_pre_move, sink_post_move,  sink_pre_move,    sink_post_move, sink_pre_delete,
    sink_post_delete, sink_pre_new,  sink_post_new,   sink_progress,    sink_plain,    sink_plain,
    sink_plain,
};
static SINK recycle_only = {&sink_table};

bool path_trash(const char *path)
{
    wchar_t wide[PATH_CAP], full[PATH_CAP];
    if (!path || !path[0])
        return error_set("empty path");
    if (!win32_widen_path(path, wide, PATH_CAP))
        return false;
    const DWORD length = GetFullPathNameW(wide, PATH_CAP, full, NULL);
    if (length == 0 || length >= PATH_CAP)
        return win32_error("cannot resolve", path);

    const HRESULT started = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    /* RPC_E_CHANGED_MODE: the thread has COM already, of the other kind, which serves */
    if (FAILED(started) && started != RPC_E_CHANGED_MODE)
        return error_set("COM cannot start");

    IFileOperation *operation = NULL;
    IShellItem *item = NULL;
    BOOL aborted = FALSE;
    HRESULT result = CoCreateInstance(&CLSID_FileOperation, NULL, CLSCTX_ALL, &IID_IFileOperation, (void **)&operation);
    if (SUCCEEDED(result))
        result = IFileOperation_SetOperationFlags(operation, FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI |
                                                                 FOF_NOCONFIRMMKDIR | FOFX_ADDUNDORECORD |
                                                                 FOFX_RECYCLEONDELETE);
    if (SUCCEEDED(result))
        result = SHCreateItemFromParsingName(full, NULL, &IID_IShellItem, (void **)&item);
    if (SUCCEEDED(result))
        result = IFileOperation_DeleteItem(operation, item, &recycle_only);
    if (SUCCEEDED(result))
        result = IFileOperation_PerformOperations(operation);
    if (SUCCEEDED(result))
        result = IFileOperation_GetAnyOperationsAborted(operation, &aborted);
    if (item)
        IShellItem_Release(item);
    if (operation)
        IFileOperation_Release(operation);
    if (SUCCEEDED(started))
        CoUninitialize();
    if (FAILED(result) || aborted)
        return error_set("the Recycle Bin cannot take '%s'", path);
    return true;
}
