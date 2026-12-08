#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <commctrl.h>
#include <compressapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>
#include "../version.h"
#include "uninstall_registration.hpp"

namespace fs=std::filesystem;
using Microsoft::WRL::ComPtr;
struct Item {const wchar_t *path; unsigned id; size_t length; unsigned component; bool compressed;};
constexpr Item Payload[]={
#include "payload.inc"
};
constexpr wchar_t Caption[]=L"织影安装器";
struct Error {std::wstring message;};
[[noreturn]] void fail(const std::wstring &why){throw Error{why};}
[[noreturn]] void winfail(const std::wstring &why){const auto n=GetLastError();fail(why+L"（Windows "+std::to_wstring(n)+L"）");}
struct Handle { HANDLE v; ~Handle(){if(v!=INVALID_HANDLE_VALUE&&v)CloseHandle(v);} };
struct Decoder {
    DECOMPRESSOR_HANDLE h{};
    Decoder(){if(!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF,nullptr,&h))winfail(L"无法初始化解压器");}
    ~Decoder(){CloseDecompressor(h);}
};
struct LocalArgv {LPWSTR *p; ~LocalArgv(){if(p)LocalFree(p);}};
struct COM { HRESULT hr=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED); ~COM(){if(SUCCEEDED(hr))CoUninitialize();} };
std::wstring widen(const char *src){
    auto convert=[&](UINT cp,DWORD flags){
        const int n=MultiByteToWideChar(cp,flags,src,-1,nullptr,0);
        std::wstring wide(n?size_t(n):0,L'\0');
        if(n){MultiByteToWideChar(cp,flags,src,-1,wide.data(),n);wide.pop_back();}
        return wide;
    };
    auto s=convert(CP_UTF8,MB_ERR_INVALID_CHARS);
    return s.empty()?convert(CP_ACP,0):s;
}
void no_obs_process(){
    Handle snap{CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0)};
    if(snap.v==INVALID_HANDLE_VALUE)winfail(L"无法检查 OBS 是否退出");
    PROCESSENTRY32W e{};e.dwSize=sizeof(e);
    if(!Process32FirstW(snap.v,&e))winfail(L"无法枚举正在运行的进程");
    do {
        if(!_wcsicmp(e.szExeFile,L"obs64.exe")||!_wcsicmp(e.szExeFile,L"obs32.exe"))
            fail(L"请退出所有 OBS 窗口后再安装。安装器不会关闭你的 OBS。");
    }while(Process32NextW(snap.v,&e));
    if(GetLastError()!=ERROR_NO_MORE_FILES)winfail(L"无法完成 OBS 进程检查");
}
bool entry(const fs::path &p,bool directory){
    const auto attr=GetFileAttributesW(p.c_str());
    if(attr==INVALID_FILE_ATTRIBUTES){
        const auto n=GetLastError();
        if(n==ERROR_FILE_NOT_FOUND||n==ERROR_PATH_NOT_FOUND)return false;
        winfail(L"无法访问 "+p.wstring());
    }
    if(attr&FILE_ATTRIBUTE_REPARSE_POINT)fail(L"拒绝通过连接点覆盖路径："+p.wstring());
    if(bool(attr&FILE_ATTRIBUTE_DIRECTORY)!=directory)fail(L"路径类型不符合预期："+p.wstring());
    return true;
}
fs::path inspect(const fs::path &root,const fs::path &rel,bool leafDir=false){
    if(rel.empty()||rel.is_absolute()||rel.has_root_name())fail(L"无效的安装路径");
    fs::path p=root;
    for(auto i=rel.begin();i!=rel.end();++i){
        if(*i==L".."||*i==L".")fail(L"无效的安装路径");
        p/=*i;
        entry(p,leafDir||std::next(i)!=rel.end());
    }
    return p;
}
fs::path validate_root(const fs::path &chosen){
    const auto root=fs::canonical(chosen);
    if(!entry(root,true))fail(L"OBS 根目录不存在");
    const auto obs=inspect(root,L"bin/64bit/obs64.exe");
    const auto lib=inspect(root,L"bin/64bit/obs.dll");
    DWORD type=0;
    if(!entry(obs,false)||!entry(lib,false)||!GetBinaryTypeW(obs.c_str(),&type)||type!=SCS_64BIT_BINARY)
        fail(L"请选择 64 位 OBS 的根目录（含 bin/64bit/obs64.exe 和 obs.dll），不是 obs-plugins 子目录。");
    return root;
}
struct Candidate {fs::path root;std::wstring hint;};
std::wstring registry(HKEY hive,const wchar_t *key,const wchar_t *name,DWORD view){
    constexpr DWORD type=RRF_RT_REG_SZ|RRF_RT_REG_EXPAND_SZ;
    DWORD size=0;
    if(RegGetValueW(hive,key,name,type|view,nullptr,nullptr,&size)!=ERROR_SUCCESS||
       size<sizeof(wchar_t)||size>256*1024)return {};
    std::vector<wchar_t> value(size/sizeof(wchar_t)+1);
    return RegGetValueW(hive,key,name,type|view,nullptr,value.data(),&size)==ERROR_SUCCESS
        ? std::wstring(value.data()):std::wstring{};
}
std::wstring environment(const wchar_t *key){
    const auto n=GetEnvironmentVariableW(key,nullptr,0);
    if(!n||n>32768)return {};
    std::wstring s(n,L'\0');
    const auto actual=GetEnvironmentVariableW(key,s.data(),n);
    if(!actual||actual>=n)return {};
    s.resize(actual);return s;
}
std::wstring trim(std::wstring text){
    const auto first=text.find_first_not_of(L" \t\r\n");
    if(first==std::wstring::npos)return {};
    text=text.substr(first,text.find_last_not_of(L" \t\r\n")-first+1);
    if(text.size()>1&&text.front()==L'"'&&text.back()==L'"')text=text.substr(1,text.size()-2);
    return text;
}
bool name_is(const fs::path &part,const wchar_t *name){return !_wcsicmp(part.wstring().c_str(),name);}
void add_candidate(std::vector<Candidate> &out,const std::wstring &hintPath,const wchar_t *hint){
    const auto path=trim(hintPath);
    if(path.empty())return;
    fs::path candidate(path);
    // App Paths, registry and running-process hints must point to local
    // absolute paths; don't traverse arbitrary network locations.
    if(!candidate.is_absolute()||candidate.root_name().native().size()!=2||
       candidate.root_name().native()[1]!=L':')return;
    if(name_is(candidate.filename(),L"obs64.exe"))candidate=candidate.parent_path();
    if(name_is(candidate.filename(),L"64bit")&&name_is(candidate.parent_path().filename(),L"bin"))
        candidate=candidate.parent_path().parent_path();
    try {
        auto root=validate_root(candidate);
        if(std::none_of(out.begin(),out.end(),[&](const Candidate &x){return !_wcsicmp(x.root.c_str(),root.c_str());}))
            out.push_back({std::move(root),hint});
    }catch(const Error &){ }catch(const fs::filesystem_error &){ }
}
void installed_candidates(std::vector<Candidate> &out){
    constexpr DWORD views[]={RRF_SUBKEY_WOW6464KEY,RRF_SUBKEY_WOW6432KEY};
    const HKEY hives[]={HKEY_LOCAL_MACHINE,HKEY_CURRENT_USER};
    constexpr auto uninstall=L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall";
    for(const auto hive:hives) for(const auto view:views){
        add_candidate(out,registry(hive,L"SOFTWARE\\OBS Studio",nullptr,view),L"OBS 安装记录");
        add_candidate(out,registry(hive,L"SOFTWARE\\OBS Studio",L"InstallLocation",view),L"OBS 安装记录");
        add_candidate(out,registry(hive,L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\obs64.exe",nullptr,view),L"OBS 应用注册");
        HKEY key=nullptr;
        const auto access=view==RRF_SUBKEY_WOW6464KEY?KEY_WOW64_64KEY:KEY_WOW64_32KEY;
        if(RegOpenKeyExW(hive,uninstall,0,KEY_ENUMERATE_SUB_KEYS|access,&key)!=ERROR_SUCCESS)continue;
        struct RegHandle{HKEY h;~RegHandle(){RegCloseKey(h);}} close{key};
        for(DWORD index=0;;++index){
            wchar_t id[256]{};
            DWORD n=256;
            const auto rc=RegEnumKeyExW(key,index,id,&n,nullptr,nullptr,nullptr,nullptr);
            if(rc==ERROR_MORE_DATA)continue;
            if(rc!=ERROR_SUCCESS)break;
            const auto full=std::wstring(uninstall)+L"\\"+id;
            const auto display=registry(hive,full.c_str(),L"DisplayName",view);
            if(_wcsnicmp(display.c_str(),L"OBS Studio",10)!=0||
               (display.size()>10&&display[10]!=L' '&&display[10]!=L'('))continue;
            add_candidate(out,registry(hive,full.c_str(),L"InstallLocation",view),L"OBS 卸载记录");
        }
    }
    for(const wchar_t *key:{L"ProgramW6432",L"ProgramFiles",L"ProgramFiles(x86)"}){
        const auto dir=environment(key);
        if(!dir.empty())add_candidate(out,(fs::path(dir)/L"obs-studio").wstring(),L"Windows 默认安装目录");
    }
}
std::vector<Candidate> detect_obs(){
    std::vector<Candidate> found;
    std::vector<wchar_t> path(32768);
    const auto length=GetModuleFileNameW(nullptr,path.data(),static_cast<DWORD>(path.size()));
    if(length&&length<path.size()){
        const auto dir=fs::path(path.data()).parent_path();
        // If the installer was deliberately placed in a portable OBS, offer it
        // as a candidate, without scanning drives or treating it as the default.
        installed_candidates(found);
        add_candidate(found,dir.wstring(),L"安装器旁的便携 OBS");
    }else installed_candidates(found);
    Handle snap{CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0)};
    PROCESSENTRY32W p{};p.dwSize=sizeof(p);
    if(snap.v!=INVALID_HANDLE_VALUE&&Process32FirstW(snap.v,&p))do{
        if(!_wcsicmp(p.szExeFile,L"obs64.exe")){
            Handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,p.th32ProcessID)};
            DWORD n=static_cast<DWORD>(path.size());
            if(process.v&&QueryFullProcessImageNameW(process.v,0,path.data(),&n))
                add_candidate(found,std::wstring(path.data(),n),L"正在运行的 OBS");
        }
    }while(Process32NextW(snap.v,&p));
    return found;
}
void write_resource(Decoder &d,const Item &i,const fs::path &file){
    const auto mod=GetModuleHandleW(nullptr);
    const auto res=FindResourceW(mod,MAKEINTRESOURCEW(i.id),RT_RCDATA);
    if(!res)winfail(L"安装包资源不完整");
    const auto mem=LoadResource(mod,res);
    const auto *raw=static_cast<const char *>(LockResource(mem));
    const auto from=SizeofResource(mod,res);
    if(!raw||!from)fail(L"安装包资源为空");
    if(i.compressed){
        std::vector<char> pixels(i.length);
        SIZE_T used=0;
        if(!Decompress(d.h,const_cast<char *>(raw),from,pixels.data(),pixels.size(),&used)||used!=i.length)
            fail(L"安装包资源解压失败");
        std::ofstream out(file,std::ios::binary);
        out.write(pixels.data(),used);out.close();
        if(!out)fail(L"写入安装暂存失败");
    }else{
        if(from!=i.length)fail(L"安装包资源大小不匹配");
        std::ofstream out(file,std::ios::binary);
        out.write(raw,from);out.close();
        if(!out)fail(L"写入安装暂存失败");
    }
}
struct Change {fs::path rel,dst,staged,prior;bool existed{},replaced{};};

unsigned upgrade_components(const fs::path &root,unsigned mask) {
    // A single-component choice adds only that component on a clean OBS.
    // Any existing KeyWeave components are upgraded as a set.
    for(const auto &i:Payload)
        if(fs::path(i.path)!=keyweave_registration::Uninstaller&&entry(inspect(root,i.path),false))mask|=i.component;
    return mask;
}

using TypedPath=std::pair<fs::path,bool>;
std::vector<TypedPath> managed_job_paths() {
    std::vector<TypedPath> allowed{{L"manifest.tsv",false},{L"previous",true},{L"staged",true}};
    for(const auto *section:{L"previous",L"staged"})for(const auto &item:Payload){
        auto p=fs::path(section)/fs::path(item.path);
        allowed.emplace_back(p,false);
        for(p=p.parent_path();!p.empty();p=p.parent_path())allowed.emplace_back(p,true);
    }
    return allowed;
}

bool previous_manifest(const fs::path &file) {
    if(!entry(file,false)||fs::file_size(file)>8192)return false;
    std::ifstream in(file,std::ios::binary);
    std::string version,header,line;
    if(!std::getline(in,version)||!std::getline(in,header)||header!="previous-file\trelative-path")
        return false;
    if(version!="KeyWeave 1.0.0"&&version!="KeyWeave 1.0.1"&&version!="KeyWeave 1.1.0"&&
       version!="KeyWeave 1.2.0"&&version!="KeyWeave 1.3.0")return false;
    unsigned count=0;
    while(std::getline(in,line)){
        const auto pos=line.find('\t');
        if(pos==std::string::npos)return false;
        const auto action=line.substr(0,pos);
        if(action!="new file"&&action!="restore from previous/")return false;
        const auto path=line.substr(pos+1);
        if(!std::any_of(std::begin(Payload),std::end(Payload),[&](const Item &i){
            return path==fs::path(i.path).generic_u8string();}))return false;
        ++count;
    }
    return in.eof()&&count>0&&count<=std::size(Payload);
}

bool supported_job_name(const fs::path &p) {
    // Only date/time, PID and tick-based directories named by previous installers.
    const auto s=p.filename().wstring();
    if(s.size()<20||s[8]!=L'-'||s[15]!=L'-')return false;
    int separator=0;
    for(wchar_t c:s) {
        if(c==L'-')++separator;
        else if(c<L'0'||c>L'9')return false;
    }
    return separator==3&&s.back()!=L'-';
}

bool remove_managed_job(const fs::path &job,bool historical) {
    try {
        if(!entry(job,true))return true;
        if(historical&&(!supported_job_name(job)||!previous_manifest(job/L"manifest.tsv")))return false;
        const auto allowed=managed_job_paths();
        std::vector<fs::path> nodes;
        // Do not follow links, use any path from a manifest, or recursively
        // remove files that were not written by a KeyWeave installer.
        for(const auto &node:fs::recursive_directory_iterator(job)){
            auto p=node.path();
            auto attr=GetFileAttributesW(p.c_str());
            if(attr==INVALID_FILE_ATTRIBUTES||(attr&FILE_ATTRIBUTE_REPARSE_POINT))return false;
            const bool directory=(attr&FILE_ATTRIBUTE_DIRECTORY)!=0;
            const auto rel=p.lexically_relative(job);
            if(!std::any_of(allowed.begin(),allowed.end(),[&](const TypedPath &a){
                return a.second==directory&&a.first==rel;}))return false;
            nodes.push_back(std::move(p));
        }
        // Remove files then empty folders, never remove_all.
        for(auto i=nodes.rbegin();i!=nodes.rend();++i){
            auto a=GetFileAttributesW(i->c_str());
            if(a==INVALID_FILE_ATTRIBUTES||(a&FILE_ATTRIBUTE_REPARSE_POINT))return false;
            if(!(a&FILE_ATTRIBUTE_DIRECTORY)&&(a&FILE_ATTRIBUTE_READONLY))
                if(!SetFileAttributesW(i->c_str(),a&~FILE_ATTRIBUTE_READONLY))return false;
            if(!fs::remove(*i))return false;
        }
        return fs::remove(job);
    }catch(...){return false;}
}

bool clean_old_backups(const fs::path &root) {
    try {
        const auto dir=inspect(root,L"KeyWeave-backups",true);
        if(!entry(dir,true))return true;
        bool clean=true;
        std::vector<fs::path> candidates;
        for(auto &item:fs::directory_iterator(dir))if(supported_job_name(item.path()))candidates.push_back(item.path());
        for(const auto &job:candidates)if(!remove_managed_job(job,true))clean=false;
        if(fs::is_empty(dir))fs::remove(dir);
        else clean=false;
        return clean;
    }catch(...){return false;}
}

bool elevated();
bool install(const fs::path &root,unsigned mask){
    no_obs_process();
    const auto lockPath=inspect(root,L".keyweave-install.lock");
    Handle lock{CreateFileW(lockPath.c_str(),GENERIC_WRITE|DELETE,0,nullptr,CREATE_NEW,
                             FILE_ATTRIBUTE_TEMPORARY|FILE_FLAG_DELETE_ON_CLOSE,nullptr)};
    if(lock.v==INVALID_HANDLE_VALUE)winfail(L"无法锁定安装位置，可能已有安装正在进行");
    mask=upgrade_components(root,mask);
    const auto job=inspect(root,L".keyweave-install-"+std::to_wstring(GetCurrentProcessId())+
                                  L"-"+std::to_wstring(GetTickCount64()),true);
    if(!fs::create_directory(job))fail(L"临时安装目录已存在");
    std::vector<Change> changes;
    try{
        Decoder decoder;
        // Rollback copies live only for the duration of this transaction.
        for(const auto &i:Payload){
            if(!(mask&i.component))continue;
            const fs::path rel=i.path;
            Change c{rel,inspect(root,rel),job/L"staged"/rel,job/L"previous"/rel};
            c.existed=entry(c.dst,false);
            fs::create_directories(c.staged.parent_path());
            write_resource(decoder,i,c.staged);
            if(c.existed){
                fs::create_directories(c.prior.parent_path());
                fs::copy_file(c.dst,c.prior);
            }
            changes.push_back(std::move(c));
        }
        std::ofstream listing(job/L"manifest.tsv",std::ios::binary);
        listing<<"KeyWeave " KEYWEAVE_VERSION "\nprevious-file\trelative-path\n";
        for(const auto &f:changes)listing<<(f.existed?"restore from previous/":"new file")<<'\t'<<f.rel.generic_u8string()<<'\n';
        listing.close();
        if(!listing)fail(L"无法保存临时回滚清单");
        no_obs_process();
        for(auto &c:changes){
            inspect(root,c.rel);
            fs::create_directories(c.dst.parent_path());
            if(!MoveFileExW(c.staged.c_str(),c.dst.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
                winfail(L"无法更新 "+c.rel.wstring());
            c.replaced=true;
        }
        namespace reg=keyweave_registration;
        const HKEY hive=reg::mask_for(HKEY_LOCAL_MACHINE,root)?HKEY_LOCAL_MACHINE:
            (reg::mask_for(HKEY_CURRENT_USER,root)||!elevated()?HKEY_CURRENT_USER:HKEY_LOCAL_MACHINE);
        size_t bytes=0;
        for(const auto &item:Payload)if(item.component&mask)bytes+=item.length;
        reg::install(hive,root,mask,unsigned((bytes+1023)/1024),KEYWEAVE_VERSION_W);
    }catch(...){
        bool rollback=true;
        for(auto i=changes.rbegin();i!=changes.rend();++i){
            if(!i->replaced)continue;
            const bool restored=i->existed?CopyFileW(i->prior.c_str(),i->dst.c_str(),FALSE)!=FALSE:DeleteFileW(i->dst.c_str())!=FALSE;
            rollback=rollback&&restored;
        }
        if(!rollback)fail(L"有文件未能自动回滚。请保留临时目录："+job.wstring());
        remove_managed_job(job,false);
        throw;
    }
    const bool temporaryRemoved=remove_managed_job(job,false);
    return clean_old_backups(root)&&temporaryRemoved;
}
unsigned select_components(){
    const TASKDIALOG_BUTTON buttons[]={{100,L"安装摄像头来源和效果滤镜"},{101,L"只安装织影摄像头"},{102,L"只安装织影抠像滤镜"}};
    TASKDIALOGCONFIG dlg{};dlg.cbSize=sizeof(dlg);dlg.hInstance=GetModuleHandleW(nullptr);
    dlg.dwFlags=TDF_USE_COMMAND_LINKS|TDF_ALLOW_DIALOG_CANCELLATION|TDF_SIZE_TO_CONTENT;
    dlg.dwCommonButtons=TDCBF_CANCEL_BUTTON;dlg.pszWindowTitle=Caption;dlg.pszMainIcon=TD_INFORMATION_ICON;
    dlg.pszMainInstruction=L"织影 KeyWeave · OBS 绿幕";
    dlg.pszContent=L"首次安装可以只选一个组件。升级时，已安装的织影组件会一起更新，不保留旧版副本。";
    dlg.cButtons=3;dlg.pButtons=buttons;dlg.nDefaultButton=100;
    int r=0;
    if(FAILED(TaskDialogIndirect(&dlg,&r,nullptr,nullptr)))fail(L"无法打开安装界面");
    return r==100?3:r==101?1:r==102?2:0;
}
fs::path browse_root(const fs::path &initial={}){
    COM com;
    if(FAILED(com.hr))fail(L"无法初始化文件夹选择器");
    ComPtr<IFileDialog> dlg;
    if(FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dlg))))
        fail(L"无法打开文件夹选择器");
    FILEOPENDIALOGOPTIONS opt{};
    dlg->GetOptions(&opt); dlg->SetOptions(opt|FOS_PICKFOLDERS|FOS_FORCEFILESYSTEM|FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"选择 OBS 根目录（仅在未找到或需要换位置时）");
    ComPtr<IShellItem> start;
    if(!initial.empty()&&SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(),nullptr,IID_PPV_ARGS(&start))))
        dlg->SetFolder(start.Get());
    const auto hr=dlg->Show(nullptr);
    if(hr==HRESULT_FROM_WIN32(ERROR_CANCELLED))return {};
    if(FAILED(hr))fail(L"无法选择 OBS 文件夹");
    ComPtr<IShellItem> item;PWSTR str=nullptr;
    if(FAILED(dlg->GetResult(&item))||FAILED(item->GetDisplayName(SIGDN_FILESYSPATH,&str)))fail(L"无法读取文件夹路径");
    fs::path path(str);CoTaskMemFree(str);return path;
}
fs::path choose_target(const std::vector<Candidate> &found){
    // With one verified installation, the normal path goes straight to the
    // location/Install confirmation. Only multiple results need a chooser.
    if(found.empty()){
        MessageBoxW(nullptr,L"未自动找到 OBS。可手动选择便携版或自定义安装的 OBS 根目录。",
                    Caption,MB_OK|MB_ICONINFORMATION);
        return browse_root();
    }
    if(found.size()==1)return found[0].root;
    const auto count=std::min<size_t>(found.size(),24);
    std::vector<std::wstring> labels;
    std::vector<TASKDIALOG_BUTTON> buttons;labels.reserve(count);
    for(size_t i=0;i<count;++i)labels.push_back(found[i].hint+L"\n"+found[i].root.wstring());
    for(size_t i=0;i<count;++i)buttons.push_back({static_cast<int>(100+i),labels[i].c_str()});
    buttons.push_back({200,L"选择其他 OBS 文件夹"});
    TASKDIALOGCONFIG dlg{};dlg.cbSize=sizeof(dlg);dlg.hInstance=GetModuleHandleW(nullptr);
    dlg.dwFlags=TDF_USE_COMMAND_LINKS|TDF_ALLOW_DIALOG_CANCELLATION;
    dlg.dwCommonButtons=TDCBF_CANCEL_BUTTON;dlg.pszWindowTitle=Caption;
    dlg.pszMainInstruction=L"找到多个 OBS，请选一个";
    dlg.cButtons=static_cast<UINT>(buttons.size());dlg.pButtons=buttons.data();dlg.nDefaultButton=100;
    int result=0;
    if(FAILED(TaskDialogIndirect(&dlg,&result,nullptr,nullptr)))fail(L"无法打开 OBS 列表");
    if(result==200)return browse_root(found[0].root);
    return result>=100&&static_cast<size_t>(result-100)<count?found[size_t(result-100)].root:fs::path{};
}
unsigned confirm_target(const fs::path &path){
    const TASKDIALOG_BUTTON buttons[]={{100,L"安装到此 OBS"},{101,L"更改安装位置"}};
    const auto detail=path.wstring()+L"\n\n直接替换已安装的织影组件，成功后清理旧版本副本。不改 OBS 场景和参考图。";
    TASKDIALOGCONFIG dlg{};dlg.cbSize=sizeof(dlg);dlg.hInstance=GetModuleHandleW(nullptr);
    dlg.dwFlags=TDF_USE_COMMAND_LINKS|TDF_ALLOW_DIALOG_CANCELLATION;
    dlg.dwCommonButtons=TDCBF_CANCEL_BUTTON;dlg.pszWindowTitle=Caption;
    dlg.pszMainInstruction=L"确认 OBS 安装位置";dlg.pszContent=detail.c_str();
    dlg.cButtons=2;dlg.pButtons=buttons;dlg.nDefaultButton=100;
    int result=0;
    if(FAILED(TaskDialogIndirect(&dlg,&result,nullptr,nullptr)))fail(L"无法显示安装位置");
    return static_cast<unsigned>(result);
}
bool needs_write_permission(const fs::path &root,unsigned mask){
    std::vector<fs::path> dirs{root};
    for(const auto &item:Payload)if(item.component&mask){
        const fs::path rel(item.path);
        auto dir=inspect(root,rel).parent_path();
        while(dir!=root&&!entry(dir,true))dir=dir.parent_path();
        if(std::find(dirs.begin(),dirs.end(),dir)==dirs.end())dirs.push_back(std::move(dir));
    }
    for(const auto &dir:dirs){
        Handle h{CreateFileW(dir.c_str(),FILE_ADD_FILE|FILE_ADD_SUBDIRECTORY,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                             nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,nullptr)};
        if(h.v==INVALID_HANDLE_VALUE&&GetLastError()==ERROR_ACCESS_DENIED)return true;
    }
    return false;
}
bool elevated(){
    HANDLE token=nullptr;
    if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token))winfail(L"无法读取安装权限");
    Handle guard{token};TOKEN_ELEVATION e{};DWORD bytes=0;
    if(!GetTokenInformation(token,TokenElevation,&e,sizeof(e),&bytes))winfail(L"无法检查安装权限");
    return e.TokenIsElevated!=0;
}
int elevate_install(const fs::path &root,unsigned mask){
    wchar_t exe[32768]{};
    const auto n=GetModuleFileNameW(nullptr,exe,32768);
    if(!n||n>=32768)winfail(L"无法定位当前安装器");
    auto path=root.wstring();
    if(!path.empty()&&path.back()==L'\\')path+=L'\\';
    const auto command=std::wstring(L"--target \"")+path+L"\" --component "+
                      (mask==3?L"both":mask==1?L"camera":L"filter");
    SHELLEXECUTEINFOW op{};op.cbSize=sizeof(op);op.fMask=SEE_MASK_NOCLOSEPROCESS|SEE_MASK_NOASYNC;
    op.lpVerb=L"runas";op.lpFile=exe;op.lpParameters=command.c_str();op.nShow=SW_HIDE;
    if(!ShellExecuteExW(&op)){
        if(GetLastError()==ERROR_CANCELLED)fail(L"你取消了管理员授权，未安装。");
        winfail(L"无法以所需权限继续安装");
    }
    Handle child{op.hProcess};
    if(!child.v||WaitForSingleObject(child.v,INFINITE)!=WAIT_OBJECT_0)winfail(L"无法等待安装结果");
    DWORD code=1;
    if(!GetExitCodeProcess(child.v,&code)||(code!=0&&code!=3))fail(L"安装未完成。请检查 OBS 是否已退出，或尝试选择可写的便携 OBS。");
    return static_cast<int>(code);
}
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR,int) {
    bool gui=true;
    try{
        int argc=0;LocalArgv argv{CommandLineToArgvW(GetCommandLineW(),&argc)};
        if(!argv.p)winfail(L"无法读取参数");
        gui=argc==1;
        fs::path chosen;unsigned mask=0;
        if(gui){
            mask=select_components();if(!mask)return 0;
            chosen=choose_target(detect_obs());if(chosen.empty())return 0;
        }else{
            if(argc==2&&std::wstring(argv.p[1])==L"--detect"){
                for(const auto &candidate:detect_obs())
                    std::cout<<candidate.root.u8string()<<'\t'<<fs::path(candidate.hint).u8string()<<'\n';
                return 0;
            }
            for(int i=1;i<argc;++i){
                const std::wstring arg=argv.p[i];
                if(arg==L"--target"&&i+1<argc&&chosen.empty())chosen=argv.p[++i];
                else if(arg==L"--component"&&i+1<argc&&!mask){
                    const std::wstring text=argv.p[++i];
                    mask=text==L"camera"?1:text==L"filter"?2:text==L"both"?3:0;
                    if(!mask)return 2;
                }else return 2;
            }
            if(chosen.empty()||!mask)return 2;
        }
        auto target=validate_root(chosen);
        if(gui){
            for(;;){
                const auto next=confirm_target(target);
                if(next==100)break;
                if(next!=101)return 0;
                const auto alt=browse_root(target);
                if(!alt.empty())target=validate_root(alt);
            }
            no_obs_process();
            mask=upgrade_components(target,mask);
            if((needs_write_permission(target,mask)||keyweave_registration::mask_for(HKEY_LOCAL_MACHINE,target))&&!elevated()){
                const auto rc=elevate_install(target,mask);
                MessageBoxW(nullptr,rc==0?L"安装完成。重新打开 OBS 即可使用。可在控制面板「程序和功能」中卸载织影。":
                            L"新版已安装。部分备份文件受权限保护、正在使用或不属于织影安装器，已保留。",
                            Caption,MB_OK|(rc==0?MB_ICONINFORMATION:MB_ICONWARNING));
                return rc;
            }
        }
        const bool cleaned=install(target,mask);
        if(gui)MessageBoxW(nullptr,cleaned?L"安装完成。重新打开 OBS 即可使用。可在控制面板「程序和功能」中卸载织影。":
                             L"新版已安装。部分备份文件受权限保护、正在使用或不属于织影安装器，已保留。",
                             Caption,MB_OK|(cleaned?MB_ICONINFORMATION:MB_ICONWARNING));
        return cleaned?0:3;
    } catch(const Error &e){
        if(gui)MessageBoxW(nullptr,e.message.c_str(),Caption,MB_OK|MB_ICONERROR);
    }catch(const std::exception &e){
        if(gui){
            const std::wstring m=L"安装失败："+widen(e.what())+L"\n如果 OBS 在 Program Files，请使用具有写入权限的目标或手动以管理员身份运行。";
            MessageBoxW(nullptr,m.c_str(),Caption,MB_OK|MB_ICONERROR);
        }
    }return 1;
}
