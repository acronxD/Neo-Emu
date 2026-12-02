#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#pragma pack(push, 1)
struct PackageFooter {
    int64_t uiOffset;
    int64_t uiLength;
    int64_t payloadOffset;
    int64_t payloadLength;
    int64_t sysImgOffset;
    int64_t sysImgLength;
    char magic[8];
};
#pragma pack(pop)

static bool ReadFooter(HANDLE hFile, int64_t fileSize, PackageFooter& out) {
    if (fileSize < (int64_t)sizeof(PackageFooter)) return false;
    LARGE_INTEGER pos;
    pos.QuadPart = fileSize - (int64_t)sizeof(PackageFooter);
    if (!SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN)) return false;
    DWORD read = 0;
    if (!ReadFile(hFile, &out, sizeof(out), &read, nullptr) || read != sizeof(out)) return false;
    return memcmp(out.magic, "NEOKPKG2", 8) == 0;
}

static bool ExtractUiBinary(HANDLE hFile, int64_t offset, int64_t length, const wchar_t* destPath) {
    LARGE_INTEGER pos;
    pos.QuadPart = offset;
    if (!SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN)) return false;

    HANDLE hOut = CreateFileW(destPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hOut == INVALID_HANDLE_VALUE) return false;

    const size_t kBuf = 4 * 1024 * 1024;
    char* buf = (char*)malloc(kBuf);
    if (!buf) { CloseHandle(hOut); return false; }

    int64_t remaining = length;
    bool ok = true;
    while (remaining > 0) {
        DWORD chunk = (DWORD)(remaining > (int64_t)kBuf ? kBuf : remaining);
        DWORD r = 0, w = 0;
        if (!ReadFile(hFile, buf, chunk, &r, nullptr) || r == 0) { ok = false; break; }
        if (!WriteFile(hOut, buf, r, &w, nullptr) || w != r) { ok = false; break; }
        remaining -= r;
    }

    free(buf);
    CloseHandle(hOut);
    return ok;
}

static void RemoveTempDir(const wchar_t* dir, const wchar_t* uiPath) {
    DeleteFileW(uiPath);
    RemoveDirectoryW(dir);
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR pCmdLine, int) {
    wchar_t selfPath[MAX_PATH * 2] = {};
    if (GetModuleFileNameW(nullptr, selfPath, MAX_PATH * 2) == 0) return 2;

    HANDLE hSelf = CreateFileW(selfPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hSelf == INVALID_HANDLE_VALUE) {
        MessageBoxW(nullptr, L"Failed to open NEO RK.14 installer package.", L"NEO RK.14 Setup", MB_ICONERROR);
        return 3;
    }

    LARGE_INTEGER sizeLi{};
    GetFileSizeEx(hSelf, &sizeLi);
    PackageFooter footer{};
    if (!ReadFooter(hSelf, sizeLi.QuadPart, footer)) {
        CloseHandle(hSelf);
        MessageBoxW(nullptr, L"Installer payload header is corrupted or missing (NEOKPKG2).", L"NEO RK.14 Setup", MB_ICONERROR);
        return 4;
    }

    wchar_t tempRoot[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempRoot);

    wchar_t workDir[MAX_PATH * 2] = {};
    swprintf_s(workDir, L"%sNeoRK14Setup_%lu_%llu", tempRoot, GetCurrentProcessId(), GetTickCount64());
    CreateDirectoryW(workDir, nullptr);

    wchar_t uiPath[MAX_PATH * 2] = {};
    swprintf_s(uiPath, L"%s\\SetupUI.exe", workDir);

    if (!ExtractUiBinary(hSelf, footer.uiOffset, footer.uiLength, uiPath)) {
        CloseHandle(hSelf);
        RemoveTempDir(workDir, uiPath);
        MessageBoxW(nullptr, L"Insufficient temp space to unpack installer UI.", L"NEO RK.14 Setup", MB_ICONERROR);
        return 5;
    }
    CloseHandle(hSelf);

    size_t extraLen = wcslen(pCmdLine ? pCmdLine : L"") + wcslen(selfPath) + wcslen(uiPath) + 128;
    wchar_t* cmdLine = (wchar_t*)calloc(extraLen, sizeof(wchar_t));
    if (pCmdLine && wcslen(pCmdLine) > 0) {
        swprintf_s(cmdLine, extraLen, L"\"%s\" --package \"%s\" %s", uiPath, selfPath, pCmdLine);
    } else {
        swprintf_s(cmdLine, extraLen, L"\"%s\" --package \"%s\"", uiPath, selfPath);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    DWORD exitCode = 1;
    if (CreateProcessW(uiPath, cmdLine, nullptr, nullptr, FALSE, 0, nullptr, workDir, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        MessageBoxW(nullptr, L"Failed to start SetupUI.", L"NEO RK.14 Setup", MB_ICONERROR);
    }

    free(cmdLine);
    RemoveTempDir(workDir, uiPath);
    return (int)exitCode;
}
