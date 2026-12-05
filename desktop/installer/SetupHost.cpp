#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <sddl.h>
#include <filesystem>
#include <cstdio>
#include <stdexcept>
#include <string>
#include "miniz.h"
#include "SetupProtocol.h"

namespace fs = std::filesystem;

namespace {
std::wstring windowsDirectory()
{
    wchar_t path[MAX_PATH]{};
    if (!GetSystemWindowsDirectoryW(path, MAX_PATH)) throw std::runtime_error("Cannot locate Windows.");
    return path;
}

struct Workspace {
    fs::path path;

    explicit Workspace(bool elevated)
    {
        GUID id{};
        wchar_t name[40]{};
        if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, 40))
            throw std::runtime_error("Cannot create a temporary installation folder.");
        path = (elevated ? fs::path(windowsDirectory()) / L"Temp" : fs::temp_directory_path())
            / (std::wstring(L"Mosaicraft-") + name);
        // The elevated engine and its DLLs must come from administrator-owned media.
        PSECURITY_DESCRIPTOR acl = nullptr;
        if (elevated && !ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"O:BAG:BAD:P(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)", SDDL_REVISION_1, &acl, nullptr))
            throw std::runtime_error("Cannot protect the installation workspace.");
        SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), acl, FALSE};
        const bool created = CreateDirectoryW(path.c_str(), elevated ? &security : nullptr);
        LocalFree(acl);
        if (!created)
            throw std::runtime_error("Cannot create a temporary installation folder.");
    }
    ~Workspace() { std::error_code ec; fs::remove_all(path, ec); }
};

void setChildEnvironment(const fs::path &workspace, bool machine)
{
    std::wstring media(32768, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, media.data(), DWORD(media.size()));
    if (!length || length >= media.size()) throw std::runtime_error("Cannot locate the installer.");
    media.resize(length);
    SetEnvironmentVariableW(setup::mediaVariable, media.c_str());
    if (!machine) return;
    // Load the packaged Qt plugins and use this run's protected cache and temp files.
    auto environment = GetEnvironmentStringsW();
    if (!environment) throw std::runtime_error("Cannot read the installation environment.");
    for (const wchar_t *s = environment; *s; s += wcslen(s) + 1) {
        std::wstring key(s, wcscspn(s, L"="));
        if (!_wcsnicmp(key.c_str(), L"QT_", 3) || !_wcsnicmp(key.c_str(), L"QML", 3) ||
            !_wcsnicmp(key.c_str(), L"IFW_", 4))
            SetEnvironmentVariableW(key.c_str(), nullptr);
    }
    FreeEnvironmentStringsW(environment);
    const auto windows = windowsDirectory();
    SetEnvironmentVariableW(L"PATH", (windows + L"\\System32;" + windows).c_str());
    SetEnvironmentVariableW(L"TEMP", workspace.c_str());
    SetEnvironmentVariableW(L"TMP", workspace.c_str());
}

void unpack(HINSTANCE instance, const fs::path &dir)
{
    auto resource = FindResourceW(instance, MAKEINTRESOURCEW(101), RT_RCDATA);
    auto data = resource ? LoadResource(instance, resource) : nullptr;
    mz_zip_archive zip{};
    if (!data || !mz_zip_reader_init_mem(&zip, LockResource(data), SizeofResource(instance, resource), 0))
        throw std::runtime_error("The installation package cannot be read.");
    struct CloseZip {
        mz_zip_archive &zip;
        ~CloseZip() { mz_zip_reader_end(&zip); }
    } close{zip};
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i) {
        mz_zip_archive_file_stat entry{};
        if (!mz_zip_reader_file_stat(&zip, i, &entry))
            throw std::runtime_error("Invalid installation package.");
        auto relative = fs::u8path(entry.m_filename);
        if (relative.has_root_path() || relative.native().find(L':') != std::wstring::npos)
            throw std::runtime_error("Invalid installation path.");
        for (const auto &part : relative)
            if (part == L"..") throw std::runtime_error("Invalid installation path.");
        auto path = dir / relative;
        if (entry.m_is_directory) {
            fs::create_directories(path);
            continue;
        }
        fs::create_directories(path.parent_path());
        auto file = _wfopen(path.c_str(), L"wb");
        if (!file) throw std::runtime_error("Cannot write the temporary installation files.");
        bool ok = mz_zip_reader_extract_to_cfile(&zip, i, file, 0);
        if (std::fclose(file) || !ok) throw std::runtime_error("Could not unpack the installation files.");
    }
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR arguments, int)
{
    HANDLE output = INVALID_HANDLE_VALUE;
    try {
        int argc = 0;
        auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (!argv) return ERROR_INVALID_PARAMETER;
        const bool machine = argc > 1 && !wcscmp(argv[1], setup::machineOption);
        const std::wstring channel = machine && argc == 6 ? argv[2] : L"";
        LocalFree(argv);
        const bool elevated = IsUserAnAdmin();
        if (machine) {
            GUID id{};
            if (channel.size() != 38 || FAILED(CLSIDFromString(channel.c_str(), &id))) return ERROR_INVALID_PARAMETER;
            if (!elevated) return ERROR_ELEVATION_REQUIRED;
            // Only send diagnostics. The receiving wizard cannot impersonate this helper.
            SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
            const auto pipe = std::wstring(L"\\\\.\\pipe\\") + setup::pipePrefix + channel;
            output = CreateFileW(pipe.c_str(), GENERIC_WRITE, 0, &inherit, OPEN_EXISTING,
                                 SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr);
            if (output == INVALID_HANDLE_VALUE) return GetLastError();
        }
        Workspace temp(elevated);
        setChildEnvironment(temp.path, machine);
        unpack(instance, temp.path);
        auto wizard = temp.path / L"SetupWizard.exe";
        std::wstring command = L"\"" + wizard.wstring() + L"\" " + arguments;
        STARTUPINFOW startup{sizeof(STARTUPINFOW)};
        // Redirected CLI handles must survive both GUI-subsystem processes.
        if (machine || GetStdHandle(STD_OUTPUT_HANDLE) || GetStdHandle(STD_ERROR_HANDLE)) {
            startup.dwFlags = STARTF_USESTDHANDLES;
            startup.hStdInput = machine ? nullptr : GetStdHandle(STD_INPUT_HANDLE);
            startup.hStdOutput = machine ? output : GetStdHandle(STD_OUTPUT_HANDLE);
            startup.hStdError = machine ? output : GetStdHandle(STD_ERROR_HANDLE);
        }
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(wizard.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                            nullptr, machine ? temp.path.c_str() : nullptr, &startup, &child))
            throw std::runtime_error("Cannot start the installation wizard.");
        if (machine) {
            CloseHandle(output);
            output = INVALID_HANDLE_VALUE;
        }
        CloseHandle(child.hThread);
        WaitForSingleObject(child.hProcess, INFINITE);
        DWORD status = 1;
        GetExitCodeProcess(child.hProcess, &status);
        CloseHandle(child.hProcess);
        return static_cast<int>(status);
    } catch (const std::exception &error) {
        if (output != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(output, error.what(), DWORD(std::char_traits<char>::length(error.what())), &written, nullptr);
            CloseHandle(output);
        } else if (arguments && *arguments)
            std::fprintf(stderr, "Mosaicraft Setup: %s\n", error.what());
        else
            MessageBoxW(nullptr, PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE
                ? L"无法解包或启动安装向导。请检查临时目录的可用空间及安装包的完整性。"
                : L"Could not unpack or start the wizard. Check the available temporary space and the installer file.",
                L"Mosaicraft Desktop", MB_OK | MB_ICONERROR);
        return 1;
    }
}
