#pragma once
#include <windows.h>
#include <filesystem>
#include <string>
#include <array>
#include <cwchar>
#include <stdexcept>
#include <vector>

namespace keyweave_registration {
namespace fs=std::filesystem;
inline constexpr wchar_t Uninstaller[]=L"Uninstall-KeyWeave.exe";
inline constexpr wchar_t Product[]=L"织影 OBS 抠像插件";
inline std::wstring id(const fs::path &root){
    auto p=root.wstring();
    if(!p.empty())CharUpperBuffW(p.data(),static_cast<DWORD>(p.size()));
    uint64_t value=14695981039346656037ull;
    for(wchar_t ch:p){value^=static_cast<uint16_t>(ch);value*=1099511628211ull;}
    constexpr wchar_t digits[]=L"0123456789abcdef";
    std::wstring tag(16,L'0');
    for(auto i=tag.rbegin();i!=tag.rend();++i){*i=digits[value&15];value>>=4;}
    return L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\KeyWeave-"+tag;
}
struct Key{HKEY handle{};~Key(){if(handle)RegCloseKey(handle);}};
inline std::wstring read_string(HKEY h,const wchar_t *name) {
    DWORD bytes=0;
    if(RegGetValueW(h,nullptr,name,RRF_RT_REG_SZ,nullptr,nullptr,&bytes)!=ERROR_SUCCESS||
       bytes<sizeof(wchar_t)||bytes>65536)return {};
    std::wstring out(bytes/sizeof(wchar_t),L'\0');
    if(RegGetValueW(h,nullptr,name,RRF_RT_REG_SZ,nullptr,out.data(),&bytes)!=ERROR_SUCCESS)return {};
    out.resize(std::wcslen(out.c_str()));return out;
}
inline unsigned mask_for(HKEY hive,const fs::path &root){
    Key k;
    if(RegOpenKeyExW(hive,id(root).c_str(),0,KEY_QUERY_VALUE|KEY_WOW64_64KEY,&k.handle)!=ERROR_SUCCESS)return 0;
    if(_wcsicmp(read_string(k.handle,L"InstallLocation").c_str(),root.c_str()))return 0;
    DWORD mask=0,bytes=sizeof(mask);
    if(RegGetValueW(k.handle,nullptr,L"InstalledComponents",RRF_RT_REG_DWORD,nullptr,&mask,&bytes)!=ERROR_SUCCESS||mask<1||mask>3)return 0;
    return mask;
}
inline DWORD erase(HKEY hive,const fs::path &root){
    const auto rc=RegDeleteKeyExW(hive,id(root).c_str(),KEY_WOW64_64KEY,0);
    return rc==ERROR_FILE_NOT_FOUND?ERROR_SUCCESS:rc;
}
inline void install(HKEY hive,const fs::path &root,unsigned mask,unsigned kb,const wchar_t *version){
    const auto path=id(root);
    Key k;DWORD disposition=0;
    auto rc=RegCreateKeyExW(hive,path.c_str(),0,nullptr,REG_OPTION_NON_VOLATILE,
        KEY_QUERY_VALUE|KEY_SET_VALUE|KEY_WOW64_64KEY,nullptr,&k.handle,&disposition);
    if(rc!=ERROR_SUCCESS)throw std::runtime_error("Could not register uninstall entry");
    if(disposition==REG_OPENED_EXISTING_KEY){
        const auto prior=read_string(k.handle,L"InstallLocation");
        if(!prior.empty()&&_wcsicmp(prior.c_str(),root.c_str()))
            throw std::runtime_error("Uninstall registry key belongs to another installation");
    }
    const auto exe=L"\""+(root/Uninstaller).wstring()+L"\"";
    struct Field {const wchar_t *key; std::wstring value;};
    const std::array<Field,7> strings{{
        {L"DisplayName",Product},{L"DisplayVersion",version},{L"Publisher",L"织影"},
        {L"InstallLocation",root.wstring()},{L"DisplayIcon",exe+L",0"},
        {L"UninstallString",exe},{L"QuietUninstallString",exe+L" --quiet"}}};
    struct Backup{const wchar_t *name;DWORD type=0;bool exists=false;std::vector<BYTE> bytes;};
    std::vector<Backup> backup;
    if(disposition==REG_OPENED_EXISTING_KEY){
        auto copy=[&](const wchar_t *name){
            Backup b{name,0,false,{}};DWORD size=0;
            if(RegQueryValueExW(k.handle,name,nullptr,&b.type,nullptr,&size)==ERROR_SUCCESS&&size<=65536){
                b.bytes.resize(size);
                b.exists=RegQueryValueExW(k.handle,name,nullptr,&b.type,b.bytes.data(),&size)==ERROR_SUCCESS;
            }
            backup.push_back(std::move(b));
        };
        for(const auto &item:strings)copy(item.key);
        for(auto *key:{L"InstalledComponents",L"EstimatedSize",L"NoModify",L"NoRepair"})copy(key);
    }
    auto set=[&](const wchar_t *name,DWORD type,const void *value,DWORD length){
        if(RegSetValueExW(k.handle,name,0,type,static_cast<const BYTE*>(value),length)!=ERROR_SUCCESS)
            throw std::runtime_error("Could not write uninstall registration");
    };
    try{
        for(const auto &item:strings)set(item.key,REG_SZ,item.value.c_str(),DWORD((item.value.size()+1)*sizeof(wchar_t)));
        const DWORD flags=1,sz=kb,bits=mask;
        set(L"InstalledComponents",REG_DWORD,&bits,sizeof(bits));
        set(L"EstimatedSize",REG_DWORD,&sz,sizeof(sz));
        set(L"NoModify",REG_DWORD,&flags,sizeof(flags));set(L"NoRepair",REG_DWORD,&flags,sizeof(flags));
    }catch(...){
        if(disposition==REG_CREATED_NEW_KEY){
            RegCloseKey(k.handle);k.handle=nullptr;erase(hive,root);
        }else{
            for(const auto &old:backup){
                if(old.exists)RegSetValueExW(k.handle,old.name,0,old.type,old.bytes.data(),DWORD(old.bytes.size()));
                else RegDeleteValueW(k.handle,old.name);
            }
        }
        throw;
    }
}
}
