#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>

struct CopyCtx {
    HMODULE hSrc;
    HANDLE hUpd;
    bool ok;
    int count;
};

static BOOL CALLBACK CopyResEnumProc(HMODULE hMod, LPCWSTR lpType, LPWSTR lpName, LONG_PTR lParam) {
    auto* ctx = reinterpret_cast<CopyCtx*>(lParam);
    HRSRC hRes = FindResourceW(hMod, lpName, lpType);
    if (!hRes) return TRUE;
    DWORD sz = SizeofResource(hMod, hRes);
    HGLOBAL hMem = LoadResource(hMod, hRes);
    void* pData = hMem ? LockResource(hMem) : nullptr;
    if (!pData || sz == 0) return TRUE;

    if (!UpdateResourceW(ctx->hUpd, lpType, lpName, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), pData, sz)) {
        fwprintf(stderr, L"UpdateResourceW failed (err=%lu)\n", GetLastError());
        ctx->ok = false;
        return FALSE;
    }
    ctx->count++;
    return TRUE;
}

static bool StampBranding(const wchar_t* srcExe, const wchar_t* dstExe) {
    HMODULE hSrc = LoadLibraryExW(srcExe, nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!hSrc) {
        fwprintf(stderr, L"Failed to load source resource module: %s (err=%lu)\n", srcExe, GetLastError());
        return false;
    }

    HANDLE hUpd = BeginUpdateResourceW(dstExe, FALSE);
    if (!hUpd) {
        fwprintf(stderr, L"BeginUpdateResourceW failed on %s (err=%lu)\n", dstExe, GetLastError());
        FreeLibrary(hSrc);
        return false;
    }

    CopyCtx ctx{ hSrc, hUpd, true, 0 };
    EnumResourceNamesW(hSrc, RT_VERSION, CopyResEnumProc, reinterpret_cast<LONG_PTR>(&ctx));
    if (ctx.ok) EnumResourceNamesW(hSrc, RT_ICON, CopyResEnumProc, reinterpret_cast<LONG_PTR>(&ctx));
    if (ctx.ok) EnumResourceNamesW(hSrc, RT_GROUP_ICON, CopyResEnumProc, reinterpret_cast<LONG_PTR>(&ctx));

    if (!ctx.ok || ctx.count == 0) {
        EndUpdateResourceW(hUpd, TRUE);
        FreeLibrary(hSrc);
        return false;
    }

    if (!EndUpdateResourceW(hUpd, FALSE)) {
        fwprintf(stderr, L"EndUpdateResourceW failed on %s (err=%lu)\n", dstExe, GetLastError());
        FreeLibrary(hSrc);
        return false;
    }

    FreeLibrary(hSrc);
    wprintf(L"Stamped %d branding resources (version + icon) -> %s\n", ctx.count, dstExe);
    return true;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        fwprintf(stderr, L"Usage: stamp_version.exe <source_with_branding.exe> <target1.exe> [target2.exe ...]\n");
        return 2;
    }
    for (int i = 2; i < argc; i++) {
        if (!StampBranding(argv[1], argv[i])) return 1;
    }
    return 0;
}
