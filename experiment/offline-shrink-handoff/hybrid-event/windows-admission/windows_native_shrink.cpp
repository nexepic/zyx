// Windows kernel-only experiment; flags do not affect ZYX production.
// Build with MSVC from a Developer Command Prompt, see run.ps1.
#if !defined(_WIN32)
#error This must run on native Windows, not a POSIX simulation.
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>

namespace {
void require(bool ok,const char *what) {
    if (!ok) throw std::runtime_error(what);
}
void win(BOOL ok,const char *what) {
    if (!ok) throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),what);
}

struct Handle {
    HANDLE h=INVALID_HANDLE_VALUE;
    ~Handle(){ if(h!=INVALID_HANDLE_VALUE) CloseHandle(h); }
    explicit Handle(HANDLE raw):h(raw){}
    Handle(const Handle&)=delete;
    Handle& operator=(const Handle&)=delete;
};
struct MappingView {
    const void *p;
    ~MappingView(){ if(p) UnmapViewOfFile(p); }
};
struct TempDir {
    std::filesystem::path p;
    ~TempDir(){std::error_code ec;std::filesystem::remove_all(p,ec);}
};
constexpr DWORD LegacyShare=FILE_SHARE_READ|FILE_SHARE_WRITE;
constexpr LONGLONG Original=16384, Target=4096;
constexpr DWORD ReadAt=160, ReadCount=37;
bool inject_between_seek_and_eof=false, inject_flush_failure=false;
HANDLE offset_reader=INVALID_HANDLE_VALUE;
bool saw_offset_read=false;
LONGLONG cursor_after_offset_read=-1;

LONGLONG eof(HANDLE h) {
    LARGE_INTEGER size{};
    win(GetFileSizeEx(h,&size),"GetFileSizeEx");
    return size.QuadPart;
}
LONGLONG cursor(HANDLE h) {
    LARGE_INTEGER zero{},pos{};
    win(SetFilePointerEx(h,zero,&pos,FILE_CURRENT),"read current position");
    return pos.QuadPart;
}
void explicitOffsetRead(HANDLE h) {
    OVERLAPPED offset{};
    offset.Offset=ReadAt;
    std::array<unsigned char,ReadCount> bytes{};
    DWORD got=0;
    win(ReadFile(h,bytes.data(),static_cast<DWORD>(bytes.size()),&got,&offset),"ReadFile explicit offset");
    require(got==bytes.size() && std::all_of(bytes.begin(),bytes.end(),[](auto c){return c==0x5A;}),
            "offset read touched different bytes");
    cursor_after_offset_read=cursor(h);
    saw_offset_read=true;
}
BOOL WINAPI labSetEndOfFile(HANDLE h) {
    // This seam is exactly between the seek and SetEndOfFile of the existing
    // native helper. The intervening ordinary kernel read fully returns before
    // SetEndOfFile, so there is no scheduling uncertainty or concurrent C++ memory access.
    if(inject_between_seek_and_eof) {
        require(cursor(h)==Target,"native helper did not seek to planned EOF first");
        explicitOffsetRead(offset_reader);
    }
    return ::SetEndOfFile(h);
}
BOOL WINAPI labFlushFileBuffers(HANDLE h) {
    if(inject_flush_failure){ SetLastError(ERROR_WRITE_FAULT); return FALSE; }
    return ::FlushFileBuffers(h);
}
}

// Wrap only the two Windows API invocations within the existing ZYX header.
// The OS calls above and explicit-length control below remain unmodified.
#define SetEndOfFile labSetEndOfFile
#define FlushFileBuffers labFlushFileBuffers
#include "graph/storage/PwriteHelper.hpp"
#undef FlushFileBuffers
#undef SetEndOfFile

namespace {
using namespace graph::storage;
file_handle_t asFd(HANDLE h){return reinterpret_cast<file_handle_t>(h);}
HANDLE open(const std::filesystem::path &p,DWORD access,DWORD share,DWORD disposition=OPEN_EXISTING){
    return CreateFileW(p.c_str(),access,share,nullptr,disposition,FILE_ATTRIBUTE_NORMAL,nullptr);
}
void requireHandle(const Handle &h,const char *what){win(h.h!=INVALID_HANDLE_VALUE,what);}
BOOL explicitEof(HANDLE h,LONGLONG length) {
    FILE_END_OF_FILE_INFO wanted{};
    wanted.EndOfFile.QuadPart=length;
    return ::SetFileInformationByHandle(h,FileEndOfFileInfo,&wanted,sizeof(wanted));
}
void seed(const std::filesystem::path &p) {
    Handle h(open(p,GENERIC_READ|GENERIC_WRITE,0,CREATE_NEW));
    requireHandle(h,"create fixture");
    std::array<unsigned char,static_cast<size_t>(Original)> bytes{};
    bytes.fill(0x5A);
    DWORD wrote=0;
    win(WriteFile(h.h,bytes.data(),static_cast<DWORD>(bytes.size()),&wrote,nullptr),"seed WriteFile");
    require(wrote==bytes.size() && eof(h.h)==Original,"seed length");
    win(FlushFileBuffers(h.h),"seed FlushFileBuffers");
}
void reopened(const std::filesystem::path&p,LONGLONG expected,const char *context) {
    Handle h(open(p,GENERIC_READ,LegacyShare));
    requireHandle(h,"reopen for readback");
    require(eof(h.h)==expected,context);
    std::array<unsigned char,static_cast<size_t>(Original)> bytes{};
    DWORD got=0;
    win(ReadFile(h.h,bytes.data(),static_cast<DWORD>(bytes.size()),&got,nullptr),"reopened ReadFile");
    require(got==expected && std::all_of(bytes.begin(),bytes.begin()+got,[](auto b){return b==0x5A;}),
            "reopened content differs");
}
DWORD child(std::wstring_view verb,const std::filesystem::path &p,std::wstring_view setup) {
    std::array<wchar_t,32768> self{};
    const auto n=GetModuleFileNameW(nullptr,self.data(),static_cast<DWORD>(self.size()));
    require(n>0 && n<self.size(),"cannot find fixture executable path");
    const std::wstring executable(self.data(),n);
    std::wstring cmd=L"\""+executable+L"\" "+std::wstring(verb)+L" \""+p.wstring()+
        L"\" "+std::wstring(setup);
    STARTUPINFOW start{};
    start.cb=sizeof(start);
    PROCESS_INFORMATION process{};
    win(CreateProcessW(executable.c_str(),cmd.data(),nullptr,nullptr,FALSE,0,nullptr,nullptr,&start,&process),
        "start separate fixture process");
    Handle thread(process.hThread),handle(process.hProcess);
    if(WaitForSingleObject(handle.h,10000)!=WAIT_OBJECT_0) {
        TerminateProcess(handle.h,90);
        WaitForSingleObject(handle.h,5000);
        throw std::runtime_error("fixture process did not exit");
    }
    DWORD exitCode=99;
    win(GetExitCodeProcess(handle.h,&exitCode),"child exit code");
    return exitCode;
}
void childSharingDenied(const std::filesystem::path &p,std::wstring_view kind,const char *cell){
    const auto code=child(L"--probe-open",p,kind);
    std::cout<<"CHILD_SHARE_CASE "<<cell<<" exit "<<code<<'\n';
    require(code==ERROR_SHARING_VIOLATION,"child observed unexpected sharing status");
}
void sharingDenied(const std::filesystem::path&p,DWORD access,DWORD sharing,const char *cell) {
    HANDLE h=open(p,access,sharing);
    const DWORD last=h==INVALID_HANDLE_VALUE?GetLastError():0;
    Handle close(h);
    std::cout<<"SHARE_CASE "<<cell<<" access "<<access<<" result "<<last<<'\n';
    require(h==INVALID_HANDLE_VALUE && last==ERROR_SHARING_VIOLATION,"conflicting data open did not report sharing violation");
}
void sharingMatrix(const std::filesystem::path &p,const std::filesystem::path &alias) {
    seed(p);
    win(CreateHardLinkW(alias.c_str(),p.c_str(),nullptr),"CreateHardLinkW; run on local NTFS");
    {
        Handle h(open(p,GENERIC_READ|GENERIC_WRITE,0));
        requireHandle(h,"exclusive handle");
        for(DWORD mode:{GENERIC_READ,GENERIC_READ|GENERIC_WRITE}){
            sharingDenied(p,mode,LegacyShare,"hold-exclusive/direct");
            sharingDenied(alias,mode,LegacyShare,"hold-exclusive/hard-link");
            childSharingDenied(p,mode==GENERIC_READ?L"read":L"write","hold-exclusive/direct");
            childSharingDenied(alias,mode==GENERIC_READ?L"read":L"write","hold-exclusive/hard-link");
        }
        // Windows documents that zero requested access may still query metadata.
        Handle informational(open(alias,0,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE));
        std::cout<<"METADATA_ONLY "<<(informational.h==INVALID_HANDLE_VALUE?GetLastError():0)<<'\n';
        require(eof(h.h)==Original,"sharing test changed EOF");
    }
    for(DWORD mode:{GENERIC_READ,GENERIC_READ|GENERIC_WRITE}){
        for(const auto &priorName:{p,alias}){
            Handle older(open(priorName,mode,LegacyShare));
            requireHandle(older,"legacy handle");
            sharingDenied(p,GENERIC_READ|GENERIC_WRITE,0,priorName==p?"older/direct":"older/hard-link");
            childSharingDenied(p,L"exclusive",priorName==p?"older/direct":"older/hard-link");
        }
    }
    reopened(p,Original,"share matrix mutated file");
}
void eofCase(const std::filesystem::path &p,bool modern,bool duplicate) {
    seed(p);
    {
        Handle h(open(p,GENERIC_READ|GENERIC_WRITE,0));
        requireHandle(h,"exclusive handle");
        HANDLE dup=INVALID_HANDLE_VALUE;
        if(duplicate) win(DuplicateHandle(GetCurrentProcess(),h.h,GetCurrentProcess(),&dup,0,FALSE,
                                         DUPLICATE_SAME_ACCESS),"DuplicateHandle");
        Handle duplicateLifetime(dup);
        offset_reader=duplicate?dup:h.h;
        saw_offset_read=false;
        cursor_after_offset_read=-1;
        if(modern) {
            LARGE_INTEGER at{};
            at.QuadPart=Target;
            win(SetFilePointerEx(h.h,at,nullptr,FILE_BEGIN),"set control cursor");
            explicitOffsetRead(offset_reader);
            win(explicitEof(h.h,Target),"FileEndOfFileInfo");
        } else {
            inject_between_seek_and_eof=true;
            const int result=portable_ftruncate(asFd(h.h),Target);
            inject_between_seek_and_eof=false;
            require(result==0,"existing ZYX portable_ftruncate failed unexpectedly");
        }
        require(saw_offset_read,"no intervening kernel read");
        const auto resulting=eof(h.h);
        std::cout<<"EOF_CASE "<<(modern?"explicit-length":"existing-helper")<<' '
                 <<(duplicate?"duplicate":"same")<<" requested "<<Target
                 <<" cursor_after_read "<<cursor_after_offset_read<<" actual "<<resulting<<'\n';
        require(cursor_after_offset_read==ReadAt+ReadCount,
                "synchronous Windows read did not move the shared cursor as expected; investigate");
        require(resulting==(modern?Target:ReadAt+ReadCount),
                "unexpected EOF after deterministic interleaving");
        require(portable_fsync(asFd(h.h))==0,"fixture durable sync failed");
    }
    const auto expected=modern?Target:ReadAt+ReadCount;
    require(child(L"--probe-size",p,std::to_wstring(expected))==0,"fresh process EOF/content disagrees");
}
void mappedCase(const std::filesystem::path &p) {
    seed(p);
    {
        HANDLE k=INVALID_HANDLE_VALUE;
        {
            Handle h(open(p,GENERIC_READ,LegacyShare));
            requireHandle(h,"mapping source");
            k=CreateFileMappingW(h.h,nullptr,PAGE_READONLY,0,0,nullptr);
            win(k!=nullptr,"CreateFileMappingW");
        }
        Handle section(k);
        MappingView view{MapViewOfFile(section.h,FILE_MAP_READ,0,0,Original)};
        win(view.p!=nullptr,"MapViewOfFile");
        // Release both ordinary source handles. This probe retains only the view.
        win(CloseHandle(section.h),"close section handle");
        section.h=INVALID_HANDLE_VALUE;
        require(*static_cast<const unsigned char *>(view.p)==0x5A,"missing mapped seed");
        Handle h(open(p,GENERIC_READ|GENERIC_WRITE,0));
        if(h.h==INVALID_HANDLE_VALUE){
            const DWORD err=GetLastError();
            std::cout<<"LIVE_READ_VIEW exclusive denied "<<err<<'\n';
            require(err==ERROR_SHARING_VIOLATION || err==ERROR_USER_MAPPED_FILE,"unknown mapping admission error");
        } else {
            const BOOL resized=explicitEof(h.h,Target);
            const DWORD err=resized?0:GetLastError();
            const auto actual=eof(h.h);
            std::cout<<"LIVE_READ_VIEW explicit resize "<<err<<" eof "<<actual<<'\n';
            require(!resized && actual==Original,"live view did not prevent shrinking; storage policy needs review");
        }
        // Don't touch a view after any unexpected successful shrink.
    }
    {
        Handle h(open(p,GENERIC_READ|GENERIC_WRITE,0));
        requireHandle(h,"exclusive after unmap");
        win(explicitEof(h.h,Target),"truncate after unmap");
        win(FlushFileBuffers(h.h),"sync after unmap");
    }
    reopened(p,Target,"unmapped control EOF");
}
void writableMappedCase(const std::filesystem::path &p) {
    seed(p);
    {
        Handle h(open(p,GENERIC_READ|GENERIC_WRITE,LegacyShare));
        requireHandle(h,"writable mapping source");
        Handle section(CreateFileMappingW(h.h,nullptr,PAGE_READWRITE,0,0,nullptr));
        win(section.h!=nullptr,"CreateFileMappingW writable");
        MappingView view{MapViewOfFile(section.h,FILE_MAP_WRITE,0,0,Original)};
        win(view.p!=nullptr,"MapViewOfFile writable");
        win(CloseHandle(h.h),"close ordinary writable handle");
        h.h=INVALID_HANDLE_VALUE;
        win(CloseHandle(section.h),"close section handle");
        section.h=INVALID_HANDLE_VALUE;
        sharingDenied(p,GENERIC_READ|GENERIC_WRITE,0,"older/writable-mapping-no-handles");
    }
    reopened(p,Original,"mapped negative changed EOF");
}
void postSyncFault(const std::filesystem::path&p) {
    seed(p);
    {
        Handle h(open(p,GENERIC_READ|GENERIC_WRITE,0));
        requireHandle(h,"exclusive for fault injection");
        win(FlushFileBuffers(h.h),"pretruncate sync");
        win(explicitEof(h.h,Target),"explicit EOF for post-sync cell");
        inject_flush_failure=true;
        const int status=portable_fsync(asFd(h.h));
        const DWORD error=GetLastError();
        inject_flush_failure=false;
        require(status==-1 && error==ERROR_WRITE_FAULT && eof(h.h)==Target,
                "wrong local result for scripted OS-sync error");
        std::cout<<"POST_SYNC injected_error "<<error<<" visible_eof "<<eof(h.h)
                 <<" durability UNKNOWN before same-handle retry\n";
        require(portable_fsync(asFd(h.h))==0,"explicit same-handle sync retry");
    }
    require(child(L"--probe-size",p,std::to_wstring(Target))==0,"fresh process observed incorrect retry EOF");
}
}
int wmain(int argc,wchar_t **argv) try {
    if(argc==4 && std::wstring_view(argv[1])==L"--probe-open") {
        const std::wstring_view kind(argv[3]);
        require(kind==L"read" || kind==L"write" || kind==L"exclusive","invalid access probe");
        Handle h(open(argv[2],kind==L"read"?GENERIC_READ:GENERIC_READ|GENERIC_WRITE,kind==L"exclusive"?0:LegacyShare));
        return h.h==INVALID_HANDLE_VALUE?static_cast<int>(GetLastError()):0;
    }
    if(argc==4 && std::wstring_view(argv[1])==L"--probe-size") {
        reopened(argv[2],std::stoll(argv[3]),"fresh process EOF");
        return 0;
    }
    require(argc==1,"invalid command");
    const auto tmp=std::filesystem::temp_directory_path()/
        (L"zyx-native-shrink-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64()));
    require(std::filesystem::create_directory(tmp),"cannot create a unique disposable directory");
    const TempDir scope{tmp};
    std::array<wchar_t,MAX_PATH> volume{};
    win(GetVolumePathNameW(tmp.c_str(),volume.data(),static_cast<DWORD>(volume.size())),"locate volume");
    std::array<wchar_t,MAX_PATH> fs{};
    win(GetVolumeInformationW(volume.data(),nullptr,0,nullptr,nullptr,nullptr,fs.data(),static_cast<DWORD>(fs.size())),
        "read filesystem");
    require(std::wstring(fs.data())==L"NTFS","test requires local NTFS");
    sharingMatrix(tmp/L"share.db",tmp/L"share.alias");
    eofCase(tmp/L"current-single.db",false,false);
    eofCase(tmp/L"current-dupe.db",false,true);
    eofCase(tmp/L"explicit-single.db",true,false);
    eofCase(tmp/L"explicit-dupe.db",true,true);
    mappedCase(tmp/L"mapped-read.db");
    writableMappedCase(tmp/L"mapped-write.db");
    postSyncFault(tmp/L"fault.db");
    std::cout<<"WINDOWS_NATIVE_MATRIX_OK\n";
    return 0;
} catch(const std::exception&e){
    std::cerr<<e.what()<<'\n';
    return 1;
}
