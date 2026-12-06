#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <commctrl.h>
#include <compressapi.h>
#include <wrl/client.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs=std::filesystem;
using Microsoft::WRL::ComPtr;
struct Item {const wchar_t *path; unsigned id; size_t length; unsigned component; bool compressed;};
constexpr Item Payload[]={
#include "payload.inc"
};
constexpr wchar_t Caption[]=L"织影 KeyWeave 安装器";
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
struct Change { fs::path rel,dst,staged,prior; bool existed{},replaced{}; };
fs::path install(const fs::path &root,unsigned mask){
    no_obs_process();
    const auto backup=inspect(root,L"KeyWeave-backups",true);
    fs::create_directories(backup);
    SYSTEMTIME t{};GetLocalTime(&t);
    wchar_t id[96]{};
    swprintf_s(id,L"%04u%02u%02u-%02u%02u%02u-%lu-%llu",unsigned(t.wYear),unsigned(t.wMonth),unsigned(t.wDay),
               unsigned(t.wHour),unsigned(t.wMinute),unsigned(t.wSecond),GetCurrentProcessId(),GetTickCount64());
    const fs::path job=backup/id;
    if(!fs::create_directory(job))fail(L"备份工作目录已存在");
    Decoder decoder;
    std::vector<Change> changes;
    try{
        // Stage and back up every selected file before touching active plugin files.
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
        listing<<"KeyWeave 1.0.0\nprevious-file\trelative-path\n";
        for(const auto &f:changes)listing<<(f.existed?"restore from previous/":"new file")<<'\t'<<f.rel.generic_u8string()<<'\n';
        listing.close();
        if(!listing)fail(L"无法保存回滚清单");
        no_obs_process();
        for(auto &c:changes){
            inspect(root,c.rel);
            fs::create_directories(c.dst.parent_path());
            if(!MoveFileExW(c.staged.c_str(),c.dst.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
                winfail(L"无法更新 "+c.rel.wstring());
            c.replaced=true;
        }
    }catch(...){
        bool rollback=true;
        for(auto i=changes.rbegin();i!=changes.rend();++i){
            if(!i->replaced)continue;
            const bool restored=i->existed?CopyFileW(i->prior.c_str(),i->dst.c_str(),FALSE)!=FALSE:DeleteFileW(i->dst.c_str())!=FALSE;
            rollback=rollback&&restored;
        }
        if(!rollback)fail(L"有文件未能自动回滚。请保留备份目录："+job.wstring());
        throw;
    }
    return job;
}
unsigned select_components(){
    const TASKDIALOG_BUTTON buttons[]={{100,L"安装摄像头来源和效果滤镜"},{101,L"只安装织影摄像头"},{102,L"只安装织影抠像滤镜"}};
    TASKDIALOGCONFIG dlg{};dlg.cbSize=sizeof(dlg);dlg.hInstance=GetModuleHandleW(nullptr);
    dlg.dwFlags=TDF_USE_COMMAND_LINKS|TDF_ALLOW_DIALOG_CANCELLATION|TDF_SIZE_TO_CONTENT;
    dlg.dwCommonButtons=TDCBF_CANCEL_BUTTON;dlg.pszWindowTitle=Caption;dlg.pszMainIcon=TD_INFORMATION_ICON;
    dlg.pszMainInstruction=L"织影 KeyWeave · OBS 绿幕";
    dlg.pszContent=L"已验收：Windows x64、OBS 30.0.2、1080×1920 SDR。两个入口可以同时安装，但同一视频来源只抠一次。";
    dlg.cButtons=3;dlg.pButtons=buttons;dlg.nDefaultButton=100;
    int r=0;
    if(FAILED(TaskDialogIndirect(&dlg,&r,nullptr,nullptr)))fail(L"无法打开安装界面");
    return r==100?3:r==101?1:r==102?2:0;
}
fs::path select_root(){
    COM com;
    if(FAILED(com.hr))fail(L"无法初始化文件夹选择器");
    ComPtr<IFileDialog> dlg;
    if(FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dlg))))
        fail(L"无法打开文件夹选择器");
    FILEOPENDIALOGOPTIONS opt{};
    dlg->GetOptions(&opt); dlg->SetOptions(opt|FOS_PICKFOLDERS|FOS_FORCEFILESYSTEM|FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"选择 OBS 根目录：应含 bin、obs-plugins、data");
    const auto hr=dlg->Show(nullptr);
    if(hr==HRESULT_FROM_WIN32(ERROR_CANCELLED))return {};
    if(FAILED(hr))fail(L"无法选择 OBS 文件夹");
    ComPtr<IShellItem> item;PWSTR str=nullptr;
    if(FAILED(dlg->GetResult(&item))||FAILED(item->GetDisplayName(SIGDN_FILESYSPATH,&str)))fail(L"无法读取文件夹路径");
    fs::path path(str);CoTaskMemFree(str);return path;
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
            chosen=select_root();if(chosen.empty())return 0;
        }else{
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
        const auto target=validate_root(chosen);
        if(gui){
            const std::wstring msg=L"安装到：\n"+target.wstring()+
                L"\n\n将备份已存在的织影文件；不改 OBS 场景、参考图或其他插件。是否继续？";
            if(MessageBoxW(nullptr,msg.c_str(),Caption,MB_YESNO|MB_ICONQUESTION|MB_DEFBUTTON2)!=IDYES)return 0;
        }
        const auto backup=install(target,mask);
        if(gui){
            const auto msg=L"安装完成。重新打开 OBS 即可使用。\n回滚清单：\n"+(backup/L"manifest.tsv").wstring();
            MessageBoxW(nullptr,msg.c_str(),Caption,MB_OK|MB_ICONINFORMATION);
        }return 0;
    } catch(const Error &e){
        if(gui)MessageBoxW(nullptr,e.message.c_str(),Caption,MB_OK|MB_ICONERROR);
    }catch(const std::exception &e){
        if(gui){
            const std::wstring m=L"安装失败："+widen(e.what())+L"\n如果 OBS 在 Program Files，请使用具有写入权限的目标或手动以管理员身份运行。";
            MessageBoxW(nullptr,m.c_str(),Caption,MB_OK|MB_ICONERROR);
        }
    }return 1;
}
