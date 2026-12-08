#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <filesystem>
#include <vector>
#include <string>
#include <stdexcept>
#include <iterator>
#include "uninstall_registration.hpp"

namespace {
namespace fs=std::filesystem;
namespace reg=keyweave_registration;
struct Item{const wchar_t *path;unsigned id;size_t length;unsigned component;bool compressed;};
constexpr Item Managed[]={
#include "payload.inc"
};
constexpr const wchar_t *Caption=L"卸载织影";
struct Fault {std::wstring what;};
[[noreturn]] void fail(std::wstring message){throw Fault{std::move(message)};}
struct Handle{HANDLE value;~Handle(){if(value&&value!=INVALID_HANDLE_VALUE)CloseHandle(value);}};
struct Args{LPWSTR *value;~Args(){if(value)LocalFree(value);}};
bool plain(const fs::path &p,bool directory) {
    const DWORD attr=GetFileAttributesW(p.c_str());
    if(attr==INVALID_FILE_ATTRIBUTES){
        auto e=GetLastError();
        if(e==ERROR_FILE_NOT_FOUND||e==ERROR_PATH_NOT_FOUND)return false;
        fail(L"无法检查 "+p.wstring());
    }
    if((attr&FILE_ATTRIBUTE_REPARSE_POINT)||bool(attr&FILE_ATTRIBUTE_DIRECTORY)!=directory)
        fail(L"卸载路径类型不正确："+p.wstring());
    return true;
}
fs::path safe(const fs::path &root,const fs::path &rel){
    if(rel.empty()||rel.is_absolute()||rel.has_root_name())fail(L"卸载路径无效。");
    fs::path p=root;
    for(auto i=rel.begin();i!=rel.end();++i){
        if(*i==L"."||*i==L"..")fail(L"卸载路径无效。");
        p/=*i;plain(p,std::next(i)!=rel.end());
    }
    return p;
}
bool elevated(){
    HANDLE token{};
    if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token))return false;
    Handle h{token};TOKEN_ELEVATION elevation{};DWORD size=0;
    return GetTokenInformation(token,TokenElevation,&elevation,sizeof(elevation),&size)&&elevation.TokenIsElevated;
}
bool needs_permission(const fs::path &root) {
    Handle h{CreateFileW(root.c_str(),FILE_ADD_SUBDIRECTORY|FILE_ADD_FILE,
        FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,nullptr)};
    return h.value==INVALID_HANDLE_VALUE&&GetLastError()==ERROR_ACCESS_DENIED;
}
void check_obs(){
    Handle snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0)};
    if(snapshot.value==INVALID_HANDLE_VALUE)fail(L"无法检查 OBS 是否正在运行。");
    PROCESSENTRY32W e{};e.dwSize=sizeof(e);
    if(!Process32FirstW(snapshot.value,&e))fail(L"无法枚举进程。");
    do{
        if(!_wcsicmp(e.szExeFile,L"obs64.exe")||!_wcsicmp(e.szExeFile,L"obs32.exe"))
            fail(L"请退出所有 OBS 窗口后再卸载。不会自动关闭 OBS。");
    }while(Process32NextW(snapshot.value,&e));
    if(GetLastError()!=ERROR_NO_MORE_FILES)fail(L"无法完成 OBS 进程检查。");
}
std::vector<fs::path> paths(unsigned mask) {
    std::vector<fs::path> out;
    for(const auto &f:Managed)if(f.component&mask)
        if(fs::path(f.path)!=reg::Uninstaller)out.emplace_back(f.path);
    return out;
}
void remove_plugin(const fs::path &root,HKEY hive,unsigned mask){
    check_obs();
    const auto lockPath=safe(root,L".keyweave-install.lock");
    Handle lock{CreateFileW(lockPath.c_str(),GENERIC_WRITE|DELETE,0,nullptr,CREATE_NEW,
        FILE_ATTRIBUTE_TEMPORARY|FILE_FLAG_DELETE_ON_CLOSE,nullptr)};
    if(lock.value==INVALID_HANDLE_VALUE)fail(L"无法锁定卸载位置，可能有安装或卸载正在进行。");
    const auto list=paths(mask);
    std::vector<fs::path> removal;
    for(const auto &rel:list){
        auto path=safe(root,rel);
        if(plain(path,false)){
            const auto attr=GetFileAttributesW(path.c_str());
            if(attr&FILE_ATTRIBUTE_READONLY)fail(L"卸载未开始：有织影文件设置为只读："+path.wstring());
            removal.push_back(std::move(path));
        }
    }
    const auto journal=root/(L".keyweave-remove-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64()));
    if(!CreateDirectoryW(journal.c_str(),nullptr))fail(L"无法创建卸载暂存目录。");
    struct Move{fs::path source,staged;};std::vector<Move> done;
    try{
        for(size_t i=0;i<removal.size();++i){
            const auto &p=removal[i];auto stage=journal/std::to_wstring(i);
            safe(root,p.lexically_relative(root));
            if(!MoveFileExW(p.c_str(),stage.c_str(),MOVEFILE_WRITE_THROUGH))fail(L"不能移除："+p.wstring());
            done.push_back({p,std::move(stage)});
        }
        if(reg::erase(hive,root)!=ERROR_SUCCESS)fail(L"无法移除控制面板中的卸载记录。");
    }catch(...){
        bool restored=true;
        for(auto it=done.rbegin();it!=done.rend();++it)
            restored=(MoveFileExW(it->staged.c_str(),it->source.c_str(),MOVEFILE_WRITE_THROUGH)!=0)&&restored;
        if(!restored)fail(L"卸载被中断，部分文件未能自动恢复。暂存位置："+journal.wstring());
        RemoveDirectoryW(journal.c_str());
        throw;
    }
    for(const auto &item:done)
        if(!DeleteFileW(item.staged.c_str()))MoveFileExW(item.staged.c_str(),nullptr,MOVEFILE_DELAY_UNTIL_REBOOT);
    RemoveDirectoryW(journal.c_str());
    for(auto *module:{L"cyanmirror-classic-camera",L"cyanmirror-classic-filter"}){
        const auto data=root/L"data"/L"obs-plugins"/module;
        for(const auto &p:{data/L"fused"/L"head",data/L"fused",data}){
            const auto attrs=GetFileAttributesW(p.c_str());
            if(attrs!=INVALID_FILE_ATTRIBUTES&&!(attrs&FILE_ATTRIBUTE_REPARSE_POINT))RemoveDirectoryW(p.c_str());
        }
    }
}
// The active image can be mapped by Windows. Try POSIX deletion (available on
// modern NTFS); if sharing prevents it, leave the inert helper or defer it.
bool retire(const fs::path &path){
    if(DeleteFileW(path.c_str()))return true;
    Handle h{CreateFileW(path.c_str(),DELETE,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
        nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr)};
    if(h.value!=INVALID_HANDLE_VALUE){
        constexpr DWORD requestDelete=0x1, posixSemantics=0x2;
        FILE_DISPOSITION_INFO_EX dispose{requestDelete|posixSemantics};
        if(SetFileInformationByHandle(h.value,FileDispositionInfoEx,&dispose,sizeof(dispose)))return true;
    }
    const auto tombstone=path.parent_path()/(L".keyweave-uninstalled-"+std::to_wstring(GetCurrentProcessId())+
        L"-"+std::to_wstring(GetTickCount64())+L".exe");
    if(!MoveFileExW(path.c_str(),tombstone.c_str(),MOVEFILE_WRITE_THROUGH))return false;
    if(DeleteFileW(tombstone.c_str())||MoveFileExW(tombstone.c_str(),nullptr,MOVEFILE_DELAY_UNTIL_REBOOT))return true;
    // Keep the original name if this account cannot schedule removal.
    MoveFileExW(tombstone.c_str(),path.c_str(),MOVEFILE_WRITE_THROUGH);
    return false;
}
int clean_after_parent(const std::wstring &argument,const std::wstring &eventArg) {
    if(elevated())return 2; // A user-writable scratch image is never run elevated.
    wchar_t *end=nullptr;
    const auto numeric=std::wcstoull(argument.c_str(),&end,10);
    if(!numeric||!end||*end)return 2;
    Handle parent{reinterpret_cast<HANDLE>(static_cast<uintptr_t>(numeric))};
    const auto eventNumeric=std::wcstoull(eventArg.c_str(),&end,10);
    if(!eventNumeric||!end||*end)return 2;
    Handle ready{reinterpret_cast<HANDLE>(static_cast<uintptr_t>(eventNumeric))};
    wchar_t from[32768]{};
    DWORD length=32768;
    if(!QueryFullProcessImageNameW(parent.value,0,from,&length))return 2;
    const auto old=fs::path(from);
    if(_wcsicmp(old.filename().c_str(),reg::Uninstaller))return 2;
    SetEvent(ready.value);
    if(WaitForSingleObject(parent.value,30000)!=WAIT_OBJECT_0)return 2;
    const auto root=fs::canonical(old.parent_path());
    const auto lockPath=safe(root,L".keyweave-install.lock");
    Handle lock{CreateFileW(lockPath.c_str(),GENERIC_WRITE|DELETE,0,nullptr,CREATE_NEW,
        FILE_ATTRIBUTE_TEMPORARY|FILE_FLAG_DELETE_ON_CLOSE,nullptr)};
    if(lock.value==INVALID_HANDLE_VALUE)return 2;
    if(reg::mask_for(HKEY_LOCAL_MACHINE,root)||reg::mask_for(HKEY_CURRENT_USER,root))return 2;
    const auto file=safe(root,reg::Uninstaller);
    if(!plain(file,false))return 0;
    return DeleteFileW(file.c_str())?0:1;
}
bool spawn_user_cleaner(const fs::path &exe){
    if(elevated())return false;
    wchar_t folder[32768]{};
    const DWORD count=GetTempPathW(32768,folder);
    if(!count||count>=32768)return false;
    const auto scratch=fs::path(folder)/(L"KeyWeave-clean-"+std::to_wstring(GetCurrentProcessId())+L"-"+
        std::to_wstring(GetTickCount64())+L".exe");
    if(!CopyFileW(exe.c_str(),scratch.c_str(),TRUE))return false;
    HANDLE parent=nullptr;
    if(!DuplicateHandle(GetCurrentProcess(),GetCurrentProcess(),GetCurrentProcess(),&parent,
        PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,TRUE,0)){DeleteFileW(scratch.c_str());return false;}
    Handle closeParent{parent};
    SECURITY_ATTRIBUTES inherit{sizeof(inherit),nullptr,TRUE};
    Handle ready{CreateEventW(&inherit,TRUE,FALSE,nullptr)};
    if(!ready.value){DeleteFileW(scratch.c_str());return false;}
    HANDLE handles[]{parent,ready.value};
    SIZE_T bytes=0;
    InitializeProcThreadAttributeList(nullptr,1,0,&bytes);
    if(!bytes){DeleteFileW(scratch.c_str());return false;}
    std::vector<unsigned char> backing(bytes);
    auto *attributes=reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(backing.data());
    if(!InitializeProcThreadAttributeList(attributes,1,0,&bytes)){DeleteFileW(scratch.c_str());return false;}
    struct Attributes{LPPROC_THREAD_ATTRIBUTE_LIST p;~Attributes(){DeleteProcThreadAttributeList(p);}} guard{attributes};
    if(!UpdateProcThreadAttribute(attributes,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,handles,sizeof(handles),nullptr,nullptr)){
        DeleteFileW(scratch.c_str());return false;
    }
    STARTUPINFOEXW info{};info.StartupInfo.cb=sizeof(info);info.lpAttributeList=attributes;
    PROCESS_INFORMATION proc{};
    auto cmd=L"\""+scratch.wstring()+L"\" --finish-clean "+
        std::to_wstring(static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(parent)))+L" "+
        std::to_wstring(static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(ready.value)));
    if(!CreateProcessW(scratch.c_str(),cmd.data(),nullptr,nullptr,TRUE,
        EXTENDED_STARTUPINFO_PRESENT|CREATE_NO_WINDOW,nullptr,nullptr,&info.StartupInfo,&proc)){
        DeleteFileW(scratch.c_str());return false;
    }
    CloseHandle(proc.hThread);
    const auto checked=WaitForSingleObject(ready.value,2500);
    CloseHandle(proc.hProcess);
    return checked==WAIT_OBJECT_0;
}

}
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR,int){
    bool quiet=false;
    try{
        int argc=0;Args argv{CommandLineToArgvW(GetCommandLineW(),&argc)};
        if(!argv.value)return 2;
        if(argc==4&&std::wstring(argv.value[1])==L"--finish-clean"){
            quiet=true;
            return clean_after_parent(argv.value[2],argv.value[3]);
        }
        if(argc<1||argc>2||(argc==2&&std::wstring(argv.value[1])!=L"--quiet"))return 2;
        quiet=argc==2;
        wchar_t image[32768]{};
        const DWORD length=GetModuleFileNameW(nullptr,image,32768);
        if(!length||length>=32768)fail(L"无法定位织影卸载器。");
        const auto exe=fs::path(image);
        if(_wcsicmp(exe.filename().c_str(),reg::Uninstaller))fail(L"请从控制面板启动织影卸载器。");
        const auto root=fs::canonical(exe.parent_path());
        if(!plain(root,true)||!plain(exe,false))fail(L"安装路径无效。");
        HKEY hive=HKEY_LOCAL_MACHINE;
        unsigned mask=reg::mask_for(hive,root);
        if(!mask){hive=HKEY_CURRENT_USER;mask=reg::mask_for(hive,root);}
        if(!mask)fail(L"没有找到此 OBS 目录对应的织影卸载记录。");
        if((hive==HKEY_LOCAL_MACHINE||needs_permission(root))&&!elevated()){
            if(quiet)fail(L"静默卸载需要管理员权限。");
            SHELLEXECUTEINFOW op{};op.cbSize=sizeof(op);op.lpVerb=L"runas";op.lpFile=exe.c_str();op.nShow=SW_SHOWNORMAL;
            if(!ShellExecuteExW(&op)){if(GetLastError()==ERROR_CANCELLED)return 0;fail(L"无法启动管理员卸载。");}
            return 0;
        }
        if(!quiet){
            const auto msg=L"将从以下 OBS 目录移除织影插件：\n"+root.wstring()+
                L"\n\n保留 OBS、场景集合、参考图和其他插件。";
            if(MessageBoxW(nullptr,msg.c_str(),Caption,MB_OKCANCEL|MB_ICONQUESTION|MB_DEFBUTTON2)!=IDOK)return 0;
        }
        remove_plugin(root,hive,mask);
        const bool retired=retire(exe)||spawn_user_cleaner(exe);
        if(!quiet)MessageBoxW(nullptr,retired?L"织影已卸载。OBS 场景和参考图已保留。":
            L"织影插件已卸载。卸载器文件仍被 Windows 占用，可在关闭此窗口后删除。",Caption,MB_OK|MB_ICONINFORMATION);
        return 0;
    }catch(const Fault &e){
        if(!quiet)MessageBoxW(nullptr,e.what.c_str(),Caption,MB_OK|MB_ICONERROR);
    }catch(const std::exception &){
        if(!quiet)MessageBoxW(nullptr,L"卸载失败，请确认安装目录及权限。",Caption,MB_OK|MB_ICONERROR);
    }
    return 1;
}

