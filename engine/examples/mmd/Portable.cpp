// Windows single-file distribution for the stage. The payload is a normal
// UTF-8 ZIP appended by package.py. The GPU runtimes need real DLL paths.
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <miniz.h>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
namespace fs = std::filesystem;
using File = std::unique_ptr<FILE,decltype(&fclose)>;

struct Session {
    fs::path root;
    Session() {
        GUID id{};
        wchar_t guid[48]{};
        if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id,guid,48))
            throw std::runtime_error("Cannot create temporary session ID.");
        auto dir=fs::canonical(fs::temp_directory_path())/(std::wstring(L"Shinkou-")+guid);
        if (!fs::create_directory(dir))
            throw std::runtime_error("Cannot create temporary stage directory.");
        root=dir;
    }
    Session(const Session &)=delete;
    ~Session() {
        std::error_code ignored;
        if (!root.empty() && root.is_absolute() && root.filename().wstring().find(L"Shinkou-{")==0)
            fs::remove_all(root,ignored);
    }
};

struct Archive {
    File file{nullptr,&fclose};
    mz_zip_archive zip{};
    explicit Archive(const fs::path &exe) {
        file.reset(_wfopen(exe.c_str(),L"rb"));
        if (!file || !mz_zip_reader_init_cfile(&zip,file.get(),fs::file_size(exe),0))
            throw std::runtime_error("Missing or damaged stage archive.");
    }
    ~Archive() { mz_zip_reader_end(&zip); }
    void extract(const fs::path &root) {
        const auto count=mz_zip_reader_get_num_files(&zip);
        if (!count || count>4096) throw std::runtime_error("Invalid stage manifest.");
        const auto capacity=std::min<std::uintmax_t>(fs::space(root).available,2ull<<30);
        std::uintmax_t total=0;
        for (unsigned i=0;i<count;++i) {
            mz_zip_archive_file_stat stat{};
            if (!mz_zip_reader_file_stat(&zip,i,&stat) || stat.m_is_directory || stat.m_is_encrypted ||
                !stat.m_is_supported || stat.m_uncomp_size>capacity-total)
                throw std::runtime_error("Invalid entry or insufficient free space in TEMP.");
            total+=stat.m_uncomp_size;
            std::string name(stat.m_filename);
            if (mz_zip_reader_get_filename(&zip,i,nullptr,0)!=name.size()+1 ||
                name.empty() || name.find_first_of("\\:")!=name.npos)
                throw std::runtime_error("Invalid stage path.");
            const auto relative=fs::u8path(name);
            if (relative.has_root_path() || relative.is_absolute())
                throw std::runtime_error("Invalid stage root.");
            for (const auto &part:relative)
                if (part.empty() || part==L".." || part==L"." ||
                    part.native().back()==L'.' || part.native().back()==L' ')
                    throw std::runtime_error("Invalid path component.");
            const auto dst=root/relative;
            fs::create_directories(dst.parent_path());
            File output(_wfopen(dst.c_str(),L"wbx"),&fclose);
            if (!output || !mz_zip_reader_extract_to_cfile(&zip,i,output.get(),0) ||
                fflush(output.get()) || ferror(output.get()))
                throw std::runtime_error("Could not unpack stage files. Check TEMP and archive integrity.");
        }
    }
};

std::wstring quoted_arg(std::wstring_view s) {
    std::wstring value=L"\"";
    size_t slashes=0;
    for (auto ch:s) {
        if (ch==L'\\') { ++slashes; continue; }
        value.append(ch==L'"' ? slashes*2+1 : slashes,L'\\');
        slashes=0;
        value.push_back(ch);
    }
    value.append(2*slashes,L'\\');
    return value+L"\"";
}
int start() {
    wchar_t file[32768]{};
    auto n=GetModuleFileNameW(nullptr,file,32768);
    if (!n || n>=32768) throw std::runtime_error("Cannot resolve application path.");
    Session session;
    Archive(file).extract(session.root);
    const auto program=session.root/L"shinkou_mmd_live.exe";
    if (!fs::is_regular_file(program)) throw std::runtime_error("Stage player missing.");
    std::wstring line=quoted_arg(program.native())+L" --portable";
    int argc=0;
    auto args=CommandLineToArgvW(GetCommandLineW(),&argc);
    if (!args) throw std::runtime_error("Invalid arguments.");
    bool path=false;
    for (int i=1;i<argc;++i) {
        std::wstring arg=args[i];
        if (path) arg=fs::absolute(arg).wstring();
        path=arg==L"--probe" || arg==L"--window-probe" || arg==L"--assets" ||
             arg==L"--motion" || arg==L"--music" || arg==L"--model" ||
             arg==L"--left" || arg==L"--middle" || arg==L"--right";
        line+=L" "+quoted_arg(arg);
    }
    LocalFree(args);
    STARTUPINFOW si{};
    si.cb=sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(program.c_str(),line.data(),nullptr,nullptr,FALSE,0,nullptr,
                        session.root.c_str(),&si,&pi))
        throw std::runtime_error("Cannot start Shinkou Stage. Check the NVIDIA driver and Windows permissions.");
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess,INFINITE);
    DWORD code=1;
    GetExitCodeProcess(pi.hProcess,&code);
    CloseHandle(pi.hProcess);
    return int(code);
}
}
int WINAPI WinMain(HINSTANCE,HINSTANCE,LPSTR,int) {
    try { return start(); }
    catch (const std::exception &e) {
        if (wcsstr(GetCommandLineW(),L"--probe") || wcsstr(GetCommandLineW(),L"--window-probe")) {
            fprintf(stderr,"Stage archive: %s\n",e.what());
            return 1;
        }
        MessageBoxA(nullptr,e.what(),"Shinkou Stage",MB_OK|MB_ICONERROR);
        return 1;
    }
}
