/**
 * @file llvelopack.cpp
 * @brief Velopack installer and update framework integration
 *
 * $LicenseInfo:firstyear=2025&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2025, Linden Research, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

#if LL_VELOPACK

#include "llviewerprecompiledheaders.h"
#include "llvelopack.h"
#include "llstring.h"
#include "llcorehttputil.h"
#include "llversioninfo.h"
#include "indra_constants.h"
#include "llversioninfovars.h" // LL_VIEWER_CHANNEL

#include <boost/json.hpp>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include "llnotificationsutil.h"
#include "llfloaterupdateprogress.h"
#include "llviewercontrol.h"
#include "llappviewer.h"
#include "llcoros.h"
#include <thread>

#include "Velopack.h"

#if LL_WINDOWS
#include "llappviewerwin32.h"
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <objbase.h>
#include <filesystem>
#include <propkey.h>
#include <propvarutil.h>

#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "shell32.lib")
#endif // LL_WINDOWS

// Common state
static std::string sUpdateUrl;
static std::function<void(int)> sProgressCallback;
static vpkc_update_manager_t* sUpdateManager = nullptr;
static vpkc_update_info_t* sPendingUpdate = nullptr;        // Downloaded, ready to apply
static vpkc_update_info_t* sPendingCheckInfo = nullptr;     // Checked, awaiting user response
static vpkc_update_source_t* sUpdateSource = nullptr;
static LLNotificationPtr sDownloadingNotification;
static bool sRestartAfterUpdate = false;
static bool sIsRequired = false;                             // Is the pending check a required update?
static std::string sReleaseNotesUrl;
static std::string sTargetVersion;                           // Velopack's actual target version

// Forward declarations
static void show_required_update_prompt();
static void show_downloading_notification(const std::string& version);
static void ensure_update_manager(bool allow_downgrade);
static bool velopack_download_pending_update();
static std::unordered_map<std::string, std::string> sAssetUrlMap; // basename -> original absolute URL

//
// Custom update source helpers
//

static std::string extract_basename(const std::string& url)
{
    // Strip query params / fragment
    std::string path = url;
    auto qpos = path.find('?');
    if (qpos != std::string::npos) path = path.substr(0, qpos);
    auto fpos = path.find('#');
    if (fpos != std::string::npos) path = path.substr(0, fpos);

    auto spos = path.rfind('/');
    if (spos != std::string::npos && spos + 1 < path.size())
        return path.substr(spos + 1);
    return path;
}

static void rewrite_asset_urls(boost::json::value& jv)
{
    if (jv.is_object())
    {
        auto& obj = jv.as_object();
        auto it = obj.find("FileName");
        if (it != obj.end() && it->value().is_string())
        {
            std::string filename(it->value().as_string());
            if (filename.find("://") != std::string::npos)
            {
                std::string basename = extract_basename(filename);
                sAssetUrlMap[basename] = filename;
                it->value() = basename;
                LL_DEBUGS("Velopack") << "Rewrote FileName: " << basename << LL_ENDL;
            }
        }
        for (auto& kv : obj)
        {
            rewrite_asset_urls(kv.value());
        }
    }
    else if (jv.is_array())
    {
        for (auto& elem : jv.as_array())
        {
            rewrite_asset_urls(elem);
        }
    }
}

static std::string rewrite_release_feed(const std::string& json_str)
{
    boost::json::value jv = boost::json::parse(json_str);
    rewrite_asset_urls(jv);
    return boost::json::serialize(jv);
}

static std::string download_url_raw(const std::string& url)
{
    LLCore::HttpRequest::policy_t httpPolicy(LLCore::HttpRequest::DEFAULT_POLICY_ID);
    auto httpAdapter = std::make_shared<LLCoreHttpUtil::HttpCoroutineAdapter>("VelopackSource", httpPolicy);
    auto httpRequest = std::make_shared<LLCore::HttpRequest>();
    auto httpOpts = std::make_shared<LLCore::HttpOptions>();
    httpOpts->setFollowRedirects(true);

    LLSD result = httpAdapter->getRawAndSuspend(httpRequest, url, httpOpts);
    LLSD httpResults = result[LLCoreHttpUtil::HttpCoroutineAdapter::HTTP_RESULTS];
    LLCore::HttpStatus status = LLCoreHttpUtil::HttpCoroutineAdapter::getStatusFromLLSD(httpResults);
    if (!status)
    {
        LL_WARNS("Velopack") << "HTTP request failed for " << url << ": " << status.toString() << LL_ENDL;
        return {};
    }

    const LLSD::Binary& rawBody = result[LLCoreHttpUtil::HttpCoroutineAdapter::HTTP_RESULTS_RAW].asBinary();
    return std::string(rawBody.begin(), rawBody.end());
}

static bool download_url_to_file(const std::string& url, const std::string& local_path)
{
    LLCore::HttpRequest::policy_t httpPolicy(LLCore::HttpRequest::DEFAULT_POLICY_ID);
    auto httpAdapter = std::make_shared<LLCoreHttpUtil::HttpCoroutineAdapter>("VelopackDownload", httpPolicy);
    auto httpRequest = std::make_shared<LLCore::HttpRequest>();
    auto httpOpts = std::make_shared<LLCore::HttpOptions>();
    httpOpts->setFollowRedirects(true);
    httpOpts->setTransferTimeout(1200);

    LLSD result = httpAdapter->getRawAndSuspend(httpRequest, url, httpOpts);
    LLSD httpResults = result[LLCoreHttpUtil::HttpCoroutineAdapter::HTTP_RESULTS];
    LLCore::HttpStatus status = LLCoreHttpUtil::HttpCoroutineAdapter::getStatusFromLLSD(httpResults);
    if (!status)
    {
        LL_WARNS("Velopack") << "Download failed for " << url << ": " << status.toString() << LL_ENDL;
        return false;
    }

    const LLSD::Binary& rawBody = result[LLCoreHttpUtil::HttpCoroutineAdapter::HTTP_RESULTS_RAW].asBinary();
    llofstream outFile(local_path, std::ios::binary | std::ios::trunc);
    if (!outFile.is_open())
    {
        LL_WARNS("Velopack") << "Failed to open file for writing: " << local_path << LL_ENDL;
        return false;
    }
    outFile.write(reinterpret_cast<const char*>(rawBody.data()), rawBody.size());
    outFile.close();
    return true;
}

//
// Custom source callbacks
//

static char* custom_get_release_feed(void* user_data, const char* releases_name)
{
    std::string base = sUpdateUrl;
    if (!base.empty() && base.back() == '/')
        base.pop_back();
    std::string url = base + "/" + releases_name;
    LL_INFOS("Velopack") << "Fetching release feed: " << url << LL_ENDL;

    std::string json_str = download_url_raw(url);
    if (json_str.empty())
    {
        return nullptr;
    }

    try
    {
        std::string rewritten = rewrite_release_feed(json_str);
        char* result = static_cast<char*>(malloc(rewritten.size() + 1));
        if (result)
        {
            memcpy(result, rewritten.c_str(), rewritten.size() + 1);
        }
        return result;
    }
    catch (const std::exception& e)
    {
        LL_WARNS("Velopack") << "Failed to parse/rewrite release feed: " << e.what() << LL_ENDL;
        // Return original unmodified feed as fallback
        char* result = static_cast<char*>(malloc(json_str.size() + 1));
        if (result)
        {
            memcpy(result, json_str.c_str(), json_str.size() + 1);
        }
        return result;
    }
}

static void custom_free_release_feed(void* user_data, char* feed)
{
    free(feed);
}

static std::string sPreDownloadedAssetPath;

static bool custom_download_asset(void* user_data,
                                   const vpkc_asset_t* asset,
                                   const char* local_path,
                                   size_t progress_callback_id)
{
    // The asset has already been downloaded at the coroutine level (before vpkc_download_updates).
    // This callback just copies the pre-downloaded file to where Velopack expects it.
    // We cannot use getRawAndSuspend here - coroutine context is lost through the Rust FFI boundary.
    if (sPreDownloadedAssetPath.empty())
    {
        LL_WARNS("Velopack") << "No pre-downloaded asset available" << LL_ENDL;
        return false;
    }

    std::string filename = asset->FileName ? asset->FileName : "";
    LL_INFOS("Velopack") << "Download asset callback: filename=" << filename
        << " local_path=" << local_path
        << " size=" << asset->Size << LL_ENDL;
    vpkc_source_report_progress(progress_callback_id, 0);

    std::ifstream src(sPreDownloadedAssetPath, std::ios::binary);
    llofstream dst(local_path, std::ios::binary | std::ios::trunc);
    if (!src.is_open() || !dst.is_open())
    {
        LL_WARNS("Velopack") << "Failed to open files for copy" << LL_ENDL;
        return false;
    }

    dst << src.rdbuf();
    dst.close();
    src.close();

    vpkc_source_report_progress(progress_callback_id, 100);
    LL_INFOS("Velopack") << "Asset copy complete" << LL_ENDL;
    return true;
}

//
// Platform-specific helpers and hooks
//

#if LL_WINDOWS

static const wchar_t* PROTOCOL_SECONDLIFE = L"secondlife";
static const wchar_t* PROTOCOL_GRID_INFO = L"x-grid-location-info";
// <FS:TJ> Support for Opensim protocols
static const wchar_t* PROTOCOL_HOP_OPENSIM = L"hop";
static const wchar_t* PROTOCOL_GRID_INFO_OPENSIM = L"x-grid-info";
// </FS:TJ>

static std::wstring utf8_to_wstring(const char* str)
{
    if (!str || !*str)
    {
        return L"";
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, str, -1, NULL, 0);
    if (len <= 1)
    {
        return L"";
    }
    std::wstring result(len - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str, -1, &result[0], len);
    return result;
}

static std::wstring get_viewer_exe_name()
{
    return ll_convert<std::wstring>(gDirUtilp->getExecutableFilename());
}

static std::wstring get_install_dir()
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(NULL, path, MAX_PATH);
    PathRemoveFileSpecW(path);
    return path;
}

static std::wstring get_app_name()
{
    // Match viewer_manifest.py app_name() logic: release channel uses "Viewer"
    // suffix instead of "Release" for display purposes (shortcuts, uninstall, etc.)
    std::wstring channel = LL_TO_WSTRING(LL_VIEWER_CHANNEL);
    // <FS:TJ> Get correct Firestorm app name
    //std::wstring release_suffix = L" Release";
    //if (channel.size() >= release_suffix.size() &&
    //    channel.compare(channel.size() - release_suffix.size(), release_suffix.size(), release_suffix) == 0)
    //{
    //    channel.replace(channel.size() - release_suffix.size(), release_suffix.size(), L" Viewer");
    //}
    //return channel;
    // <FS:TJ> Get correct SoapStorm/Firestorm app name
    std::wstring prefix = L"Soapstorm";
    if (channel.starts_with(L"Soapstorm"))
    {
        channel.erase(0, 9);
    }
    else if (channel.starts_with(L"SoapStorm"))
    {
        channel.erase(0, 9);
    }
    else if (channel.starts_with(L"Firestorm"))
    {
        prefix = L"Firestorm";
        channel.erase(0, 9);
    }
#ifdef OPENSIM
    prefix.append(L"OS");
#endif
    return prefix + channel;
    // </FS:TJ>
}

static std::wstring get_app_name_oneword()
{
    std::wstring name = get_app_name();
    name.erase(std::remove(name.begin(), name.end(), L' '), name.end());
    return name;
}

static std::wstring get_start_menu_path()
{
    wchar_t path[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PROGRAMS, NULL, 0, path)))
    {
        return path;
    }
    return L"";
}

static std::wstring get_desktop_path()
{
    wchar_t path[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, path)))
    {
        return path;
    }
    return L"";
}

static std::wstring get_app_user_model_id()
{
    // Format: CompanyName.ProductName
    // This ID is used for:
    // 1. Registry registration (HKCU\Software\Classes\Applications\{exe}\AppUserModelID)
    // 2. Shortcut property (IPropertyStore::SetValue with PKEY_AppUserModel_ID)
    // 3. Runtime process ID (SetCurrentProcessExplicitAppUserModelID if needed)
    // Must be consistent across all uses for proper taskbar grouping.
    return L"SoapStorm." + get_app_name_oneword();
}

static HRESULT create_shortcut(const std::wstring& shortcut_path,
                            const std::wstring& target_path,
                            const std::wstring& arguments,
                            const std::wstring& description,
                            const std::wstring& icon_path)
{
    HRESULT hr = CoInitialize(NULL);
    if (FAILED(hr)) return hr;

    IShellLinkW* shell_link = nullptr;
    hr = CoCreateInstance(CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                          IID_IShellLinkW, (void**)&shell_link);
    if (SUCCEEDED(hr))
    {
        shell_link->SetPath(target_path.c_str());
        shell_link->SetArguments(arguments.c_str());
        shell_link->SetDescription(description.c_str());
        shell_link->SetIconLocation(icon_path.c_str(), 0);

        wchar_t work_dir[MAX_PATH];
        wcscpy_s(work_dir, target_path.c_str());
        PathRemoveFileSpecW(work_dir);
        shell_link->SetWorkingDirectory(work_dir);

        // Set AppUserModelID on the shortcut
        IPropertyStore* prop_store = nullptr;
        hr = shell_link->QueryInterface(IID_IPropertyStore, (void**)&prop_store);
        if (SUCCEEDED(hr))
        {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            std::wstring app_id = get_app_user_model_id();
            hr = InitPropVariantFromString(app_id.c_str(), &pv);
            if (SUCCEEDED(hr))
            {
                hr = prop_store->SetValue(PKEY_AppUserModel_ID, pv);
                PropVariantClear(&pv);
                if (SUCCEEDED(hr))
                {
                    HRESULT hr_commit = prop_store->Commit();
                    if (FAILED(hr_commit)) hr = hr_commit;
                }
            }
            prop_store->Release();
        }

        IPersistFile* persist_file = nullptr;
        hr = shell_link->QueryInterface(IID_IPersistFile, (void**)&persist_file);
        if (SUCCEEDED(hr))
        {
            hr = persist_file->Save(shortcut_path.c_str(), TRUE);
            persist_file->Release();
        }
        shell_link->Release();
    }

    CoUninitialize();
    return hr;
}

static void register_protocol_handler(const std::wstring& protocol,
                                       const std::wstring& description,
                                       const std::wstring& exe_path)
{
    std::wstring key_path = L"SOFTWARE\\Classes\\" + protocol;
    HKEY hkey;

    if (RegCreateKeyExW(HKEY_CURRENT_USER, key_path.c_str(), 0, NULL,
                        REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hkey, NULL) == ERROR_SUCCESS)
    {
        RegSetValueExW(hkey, NULL, 0, REG_SZ,
                      (BYTE*)description.c_str(), (DWORD)((description.size() + 1) * sizeof(wchar_t)));
        RegSetValueExW(hkey, L"URL Protocol", 0, REG_SZ, (BYTE*)L"", sizeof(wchar_t));
        RegCloseKey(hkey);
    }

    std::wstring icon_key_path = key_path + L"\\DefaultIcon";
    if (RegCreateKeyExW(HKEY_CURRENT_USER, icon_key_path.c_str(), 0, NULL,
                        REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hkey, NULL) == ERROR_SUCCESS)
    {
        std::wstring icon_value = L"\"" + exe_path + L"\"";
        RegSetValueExW(hkey, NULL, 0, REG_SZ,
                      (BYTE*)icon_value.c_str(), (DWORD)((icon_value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hkey);
    }

    std::wstring cmd_key_path = key_path + L"\\shell\\open\\command";
    if (RegCreateKeyExW(HKEY_CURRENT_USER, cmd_key_path.c_str(), 0, NULL,
                        REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hkey, NULL) == ERROR_SUCCESS)
    {
        std::wstring cmd_value = L"\"" + exe_path + L"\" -url \"%1\"";
        RegSetValueExW(hkey, NULL, 0, REG_EXPAND_SZ,
                      (BYTE*)cmd_value.c_str(), (DWORD)((cmd_value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hkey);
    }

    // <FS:TJ> [FIRE-30446] Set FriendlyAppName for protocols
    std::wstring friendlyappname_key_path = key_path + L"\\shell\\open";
    if (RegCreateKeyExW(HKEY_CURRENT_USER, friendlyappname_key_path.c_str(), 0, NULL,
                        REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hkey, NULL) == ERROR_SUCCESS)
    {
    #ifdef OPENSIM
        std::wstring friendlyappname_value = get_app_name_oneword() + L" for OpenSimulator";
    #else
        std::wstring friendlyappname_value = get_app_name_oneword();
    #endif
        RegSetValueExW(hkey, L"FriendlyAppName", 0, REG_SZ,
                      (BYTE*)friendlyappname_value.c_str(), (DWORD)((friendlyappname_value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hkey);
    }
    // </FS:TJ>
}

static void register_app_user_model_id(const std::wstring& exe_name)
{
    // Register AppUserModelID for the executable
    // This allows Windows to properly group taskbar items when users drag-and-drop
    // the exe to pin it, without requiring runtime calls to SetCurrentProcessExplicitAppUserModelID
    std::wstring key_path = L"SOFTWARE\\Classes\\Applications\\" + exe_name;
    HKEY hkey;

    if (RegCreateKeyExW(HKEY_CURRENT_USER, key_path.c_str(), 0, NULL,
        REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hkey, NULL) == ERROR_SUCCESS)
    {
        std::wstring app_user_model_id = get_app_user_model_id();
        LSTATUS status = RegSetValueExW(hkey, L"AppUserModelID", 0, REG_SZ,
            (BYTE*)app_user_model_id.c_str(),
            (DWORD)((app_user_model_id.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hkey);

        if (status == ERROR_SUCCESS)
        {
            LL_DEBUGS("Velopack") << "Registered AppUserModelID: "
                << ll_convert_wide_to_string(app_user_model_id)
                << " for " << ll_convert_wide_to_string(exe_name) << LL_ENDL;
        }
        else
        {
            LL_WARNS("Velopack") << "Failed to set AppUserModelID (error " << status << ") for "
                << ll_convert_wide_to_string(exe_name) << LL_ENDL;
        }
    }
    else
    {
        LL_WARNS("Velopack") << "Failed to register AppUserModelID for "
            << ll_convert_wide_to_string(exe_name) << LL_ENDL;
    }
}

static bool get_shortcut_target(const std::wstring& lnk_path, std::wstring& target_path_str)
{
    // Resolve the shortcut to check its target
    wchar_t target_path[MAX_PATH] = { 0 };
    HRESULT hr = CoInitialize(NULL);
    bool res = false;
    if (SUCCEEDED(hr))
    {
        IShellLinkW* psl = nullptr;
        hr = CoCreateInstance(CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&psl);
        if (SUCCEEDED(hr))
        {
            IPersistFile* ppf = nullptr;
            hr = psl->QueryInterface(IID_IPersistFile, (void**)&ppf);
            if (SUCCEEDED(hr))
            {
                hr = ppf->Load(lnk_path.c_str(), STGM_READ);
                if (SUCCEEDED(hr))
                {
                    // Resolve() in theory may retarget to a different executable,
                    // but we should be fine as long as folder stays the same,
                    // otherwise we shouldn't clear it.
                    hr = psl->Resolve(NULL, SLR_NO_UI | SLR_NOUPDATE | SLR_ANY_MATCH);
                    if (SUCCEEDED(hr))
                    {
                        hr = psl->GetPath(target_path, MAX_PATH, nullptr, 0);
                        if (SUCCEEDED(hr))
                        {
                            target_path_str = std::wstring(target_path);
                            res = true;
                        }
                    }
                }
                ppf->Release();
            }
            psl->Release();
        }
        CoUninitialize();
    }
    return res;
}

static bool paths_are_equal(const std::wstring& path1, const std::wstring& path2)
{
    try
    {
        std::error_code ec1, ec2;
        std::filesystem::path p1(path1);
        std::filesystem::path p2(path2);

        // Get canonical (absolute, normalized) paths
        auto canonical1 = std::filesystem::canonical(p1, ec1);
        auto canonical2 = std::filesystem::canonical(p2, ec2);

        // If either path doesn't exist, fall back to string comparison
        if (ec1 || ec2)
        {
            // Normalize case for comparison
            std::wstring lower1 = path1;
            std::wstring lower2 = path2;
            std::transform(lower1.begin(), lower1.end(), lower1.begin(), ::towlower);
            std::transform(lower2.begin(), lower2.end(), lower2.begin(), ::towlower);
            while (!lower1.empty() && (lower1.back() == L'\\' || lower1.back() == L'/'))
            {
                lower1.pop_back();
            }
            while (!lower2.empty() && (lower2.back() == L'\\' || lower2.back() == L'/'))
            {
                lower2.pop_back();
            }
            return lower1 == lower2;
        }

        // Use filesystem::equivalent which handles all path variations
        return std::filesystem::equivalent(canonical1, canonical2, ec1);
    }
    catch (const std::filesystem::filesystem_error&)
    {
        // Fallback to case-insensitive string comparison
        std::wstring lower1 = path1;
        std::wstring lower2 = path2;
        std::transform(lower1.begin(), lower1.end(), lower1.begin(), ::towlower);
        std::transform(lower2.begin(), lower2.end(), lower2.begin(), ::towlower);
        while (!lower1.empty() && (lower1.back() == L'\\' || lower1.back() == L'/'))
        {
            lower1.pop_back();
        }
        while (!lower2.empty() && (lower2.back() == L'\\' || lower2.back() == L'/'))
        {
            lower2.pop_back();
        }
        return lower1 == lower2;
    }
}

static void update_taskbar_shortcut(const std::string& nsis_folder_path, const std::wstring& appdata_path, const std::wstring& app_name, const std::wstring& link_name)
{
    std::wstring taskbar_path = appdata_path;
    taskbar_path += L"\\Microsoft\\Internet Explorer\\Quick Launch\\User Pinned\\TaskBar\\";
    taskbar_path += link_name;

    if (!PathFileExistsW(taskbar_path.c_str()))
    {
        // User didn't create one
        return;
    }

    // Verify we are removing or updating the right thing.
    // It is not warranteed that the shortcut points to NSIS.
    std::wstring target_path;
    if (get_shortcut_target(taskbar_path, target_path))
    {
        // Strip the filename part to get just the folder path
        std::filesystem::path trim_path(target_path);
        if (trim_path.has_filename())
        {
            target_path = trim_path.parent_path().wstring();
        }
        std::wstring nsis_path_w = ll_convert<std::wstring>(nsis_folder_path);
        if (!paths_are_equal(nsis_path_w, target_path))
        {
            // Shortcut points to something else, don't mess with it
            LL_INFOS("Velopack") << "Found a matching shortcut, but it points to a different channel. Expected: "
                << ll_convert_wide_to_string(nsis_path_w)
                << ", actual: " << ll_convert_wide_to_string(target_path)
                << LL_ENDL;
            return;
        }
    }

    // First try to overwrite shortcut
    std::wstring current_exe = ll_convert<std::wstring>(gDirUtilp->getExecutablePathAndName());
    HRESULT hr = create_shortcut(taskbar_path, current_exe, L"", app_name, current_exe);
    if (SUCCEEDED(hr))
    {
        LL_INFOS("Velopack") << "Successfully updated taskbar shortcut to point to current exe" << LL_ENDL;
        return;
    }

    // Try deleting and if possible, recreating separately. We should not leave hanging shortcuts behind.
    if (!DeleteFileW(taskbar_path.c_str()))
    {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND)
        {
            LL_WARNS("Velopack") << "Failed to delete NSIS taskbar shortcut: "
                << ll_convert_wide_to_string(taskbar_path)
                << " (error: " << error << ")" << LL_ENDL;
        }
    }
    else
    {
        // Deleted user created link, recreate it with new target if possible.
        LL_INFOS("Velopack") << "Updating taskbar shortcut to point to current exe" << LL_ENDL;
        HRESULT hr = create_shortcut(taskbar_path, current_exe, L"", app_name, current_exe);
        if (FAILED(hr))
        {
            LL_WARNS("Velopack") << "Failed to re-create taskbar shortcut, error: " << std::hex << hr << ", NSIS shortcut was removed" << LL_ENDL;
        }
    }
}

void clear_nsis_links(const std::string& nsis_folder_path)
{
    wchar_t path[MAX_PATH];
    std::wstring app_name = get_app_name();

    // 1. The 'start' shortcuts set by nsis would be global, like app shortcut:
    // C:\ProgramData\Microsoft\Windows\Start Menu\Programs\Second Life Viewer\Second Life Viewer.lnk
    // But it isn't just one link, it's a whole directory that needs to be removed.
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_COMMON_PROGRAMS, NULL, 0, path)))
    {
        std::wstring start_menu_path = path;
        std::wstring folder_path   = start_menu_path + L"\\" + app_name;

        std::error_code ec;
        std::filesystem::path dir(folder_path);
        if (std::filesystem::exists(dir, ec))
        {
            std::filesystem::remove_all(dir, ec);
            if (ec)
            {
                LL_WARNS("Velopack") << "Failed to remove NSIS start menu directory: "
                    << ll_convert_wide_to_string(folder_path) << LL_ENDL;
            }
        }
    }

    // 2. Desktop link, also a global one.
    // C:\Users\Public\Desktop\Second Life Viewer.lnk
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_COMMON_DESKTOPDIRECTORY, NULL, 0, path)))
    {
        std::wstring desktop_path = path;
        std::wstring shortcut_path = desktop_path + L"\\" + app_name + L".lnk";
        if (!DeleteFileW(shortcut_path.c_str()))
        {
            DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND)
            {
                LL_WARNS("Velopack") << "Failed to delete NSIS desktop shortcut: "
                    << ll_convert_wide_to_string(shortcut_path)
                    << " (error: " << error << ")" << LL_ENDL;
            }
        }
    }

    // 3. Taskbar links, which are user-specific and located at:
    // %AppData%\Microsoft\Internet Explorer\Quick Launch\User Pinned\TaskBar\
    // Note that it can be a link to velopack already or to a different NSIS viewer.
    // Name might also be different based on method of creation.
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, path)))
    {
        // <FS:TJ> Don't update Second Life Viewer shortcuts to Firestorm shortcuts
        //update_taskbar_shortcut(nsis_folder_path, path, app_name, L"Second Life.lnk"); // Window class name
        //update_taskbar_shortcut(nsis_folder_path, path, app_name, L"Second Life(1).lnk"); // Just in case user somehow did it twice and removed first
        //update_taskbar_shortcut(nsis_folder_path, path, app_name, L"SecondLifeViewer.lnk"); // Executable name
        //update_taskbar_shortcut(nsis_folder_path, path, app_name, L"secondlife-bin.lnk"); // Debug builds
        // </FS:TJ>
        update_taskbar_shortcut(nsis_folder_path, path, app_name, app_name + L".lnk"); // Default name
    }
}

static void parse_version(const wchar_t* version_str, int& major, int& minor, int& patch, uint64_t& build)
{
    major = minor = patch = 0;
    build = 0;
    if (!version_str) return;
    // Use swscanf for wide strings
    swscanf(version_str, L"%d.%d.%d.%llu", &major, &minor, &patch, &build);
}

bool get_nsis_version(
    int& nsis_major,
    int& nsis_minor,
    int& nsis_patch,
    uint64_t& nsis_build,
    std::string& nsis_path)
{
    // Test for presence of NSIS viewer registration, then
    // attempt to read uninstall info
    std::wstring app_name_oneword = get_app_name_oneword();
    std::wstring uninstall_key_path = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" + app_name_oneword;
    HKEY hkey;
    LONG result = RegOpenKeyExW(HKEY_LOCAL_MACHINE, uninstall_key_path.c_str(), 0, KEY_READ, &hkey);
    if (result != ERROR_SUCCESS)
    {
        return false;
    }

    // Read DisplayVersion
    wchar_t version_buf[64] = { 0 };
    DWORD version_buf_size = sizeof(version_buf);
    DWORD type = 0;
    LONG ver_rv = RegGetValueW(hkey, nullptr, L"DisplayVersion", RRF_RT_REG_SZ, &type, version_buf, &version_buf_size);

    if (ver_rv != ERROR_SUCCESS)
    {
        RegCloseKey(hkey);
        return false;
    }

    parse_version(version_buf, nsis_major, nsis_minor, nsis_patch, nsis_build);

    // Make sure it actually exists and not a dead entry.
    wchar_t path_buffer[MAX_PATH] = { 0 };
    DWORD path_buf_size = sizeof(path_buffer);
    LONG rv = RegGetValueW(hkey, nullptr, L"UninstallString", RRF_RT_REG_SZ, &type, path_buffer, &path_buf_size);
    RegCloseKey(hkey);
    if (rv != ERROR_SUCCESS)
    {
        return false;
    }
    size_t len = wcslen(path_buffer);
    if (len > 0)
    {
        if (path_buffer[0] == L'\"')
        {
            // Likely to contain leading "
            memmove(path_buffer, path_buffer + 1, len * sizeof(wchar_t));
        }
        wchar_t* pos = wcsstr(path_buffer, L"uninst.exe");
        if (pos)
        {
            // Likely to contain trailing "
            pos[wcslen(L"uninst.exe")] = L'\0';
        }
    }
    std::error_code ec;
    std::filesystem::path path(path_buffer);
    // check if uninstaller exists
    if (!std::filesystem::exists(path, ec))
    {
        return false;
    }

    // We found a valid NSIS installation, trim the path to get the folder
    wchar_t* pos = wcsstr(path_buffer, L"uninst.exe");
    if (pos)
    {
        // Trim uninst.exe from the path by setting null terminator before it
        *pos = L'\0';
    }
    // Note that it has a trailing backslash.
    nsis_path = ll_convert_wide_to_string(path_buffer);

    return true;
}

static void unregister_protocol_handler(const std::wstring& protocol)
{
    std::wstring key_path = L"SOFTWARE\\Classes\\" + protocol;
    RegDeleteTreeW(HKEY_CURRENT_USER, key_path.c_str());
}

static void register_protocol_handlers(const std::wstring& exe_path)
{
    register_protocol_handler(PROTOCOL_SECONDLIFE, L"URL:Second Life", exe_path);
    // <FS:TJ> Support for OpenSim protocols
#ifndef OPENSIM
    register_protocol_handler(PROTOCOL_GRID_INFO, L"URL:Second Life", exe_path);
#else
    register_protocol_handler(PROTOCOL_GRID_INFO, L"URL:Hypergrid", exe_path);
#endif
    register_protocol_handler(PROTOCOL_HOP_OPENSIM, L"URL:Hypergrid", exe_path);
    register_protocol_handler(PROTOCOL_GRID_INFO_OPENSIM, L"URL:Hypergrid", exe_path);
    // </FS:TJ>
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

static std::wstring extract_command_exe_path(const std::wstring& command)
{
    size_t start = command.find_first_not_of(L" \t");
    if (start == std::wstring::npos)
    {
        return L"";
    }
    if (command[start] == L'"')
    {
        size_t end = command.find(L'"', start + 1);
        if (end == std::wstring::npos)
        {
            return L"";
        }
        return command.substr(start + 1, end - start - 1);
    }
    size_t end = command.find_first_of(L" \t", start);
    return (end == std::wstring::npos) ? command.substr(start) : command.substr(start, end - start);
}

static bool is_path_within_dir(const std::wstring& candidate_path, const std::wstring& root_dir)
{
    if (candidate_path.empty() || root_dir.empty())
    {
        return false;
    }

    std::error_code ec;
    std::filesystem::path norm_candidate = std::filesystem::weakly_canonical(candidate_path, ec);
    std::filesystem::path norm_root = std::filesystem::weakly_canonical(root_dir, ec);
    std::wstring cand_str = norm_candidate.wstring();
    std::wstring root_str = norm_root.wstring();

    std::transform(cand_str.begin(), cand_str.end(), cand_str.begin(), ::towlower);
    std::transform(root_str.begin(), root_str.end(), root_str.begin(), ::towlower);

    while (!root_str.empty() && (root_str.back() == L'\\' || root_str.back() == L'/'))
    {
        root_str.pop_back();
    }
    if (root_str.empty() || cand_str.size() <= root_str.size())
    {
        return false;
    }
    if (cand_str.compare(0, root_str.size(), root_str) != 0)
    {
        return false;
    }
    wchar_t sep = cand_str[root_str.size()];
    return sep == L'\\' || sep == L'/';
}

static bool protocol_handler_needs_repair(const std::wstring& protocol,
                                          const std::wstring& current_exe_path,
                                          const std::wstring& install_root)
{
    std::wstring key_path = L"SOFTWARE\\Classes\\" + protocol;
    wchar_t dummy[8] = { 0 };
    DWORD dummy_size = sizeof(dummy);
    if (RegGetValueW(HKEY_CURRENT_USER, key_path.c_str(), L"URL Protocol",
                     RRF_RT_REG_SZ, nullptr, dummy, &dummy_size) != ERROR_SUCCESS)
    {
        return true;
    }

    std::wstring cmd_key_path = key_path + L"\\shell\\open\\command";
    wchar_t cmd_buf[1024] = { 0 };
    DWORD cmd_size = sizeof(cmd_buf);
    if (RegGetValueW(HKEY_CURRENT_USER, cmd_key_path.c_str(), nullptr,
                     RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, cmd_buf, &cmd_size) != ERROR_SUCCESS)
    {
        return true;
    }

    std::wstring registered_exe = extract_command_exe_path(cmd_buf);
    if (registered_exe.empty() || !PathFileExistsW(registered_exe.c_str()))
    {
        return true;
    }

    if (is_path_within_dir(registered_exe, install_root) &&
        !paths_are_equal(registered_exe, current_exe_path))
    {
        return true;
    }

    return false;
}

static void ensure_protocol_handlers_registered()
{
    std::wstring install_dir = get_install_dir();
    std::filesystem::path dir_path(install_dir);
    std::filesystem::path root_path = dir_path.parent_path();

    // Only manage registry associations when running from a Velopack installation
    // (not from a local build directory or unpacked portable archive).
    if (!PathFileExistsW((root_path / L"Update.exe").c_str()) ||
        !PathFileExistsW((dir_path / L"sq.version").c_str()))
    {
        return;
    }

    std::wstring exe_name = get_viewer_exe_name();
    if (exe_name.empty())
    {
        return;
    }
    std::wstring exe_path = install_dir + L"\\" + exe_name;
    std::wstring install_root = root_path.wstring();

    const wchar_t* protocols[] = {
        PROTOCOL_SECONDLIFE,
        PROTOCOL_GRID_INFO,
        PROTOCOL_HOP_OPENSIM,
        PROTOCOL_GRID_INFO_OPENSIM
    };

    for (const wchar_t* protocol : protocols)
    {
        if (protocol_handler_needs_repair(protocol, exe_path, install_root))
        {
            LL_INFOS("Velopack") << "Repairing URL protocol registrations for "
                << ll_convert_wide_to_string(exe_path) << LL_ENDL;
            register_protocol_handlers(exe_path);
            register_app_user_model_id(exe_name);
            break;
        }
    }
}

static void unregister_app_user_model_id(const std::wstring& exe_name)
{
    std::wstring key_path = L"SOFTWARE\\Classes\\Applications\\" + exe_name;
    RegDeleteTreeW(HKEY_CURRENT_USER, key_path.c_str());
}

static void cleanup_stale_uninstall_entries(const std::wstring& keep_key_name,
                                          const std::wstring& install_root,
                                          const std::wstring& uninstall_cmd)
{
    const wchar_t* uninstall_root = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall";
    HKEY h_root = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, uninstall_root, 0, KEY_READ, &h_root) != ERROR_SUCCESS)
    {
        return;
    }

    std::vector<std::wstring> keys_to_delete;
    wchar_t subkey_name[256];
    for (DWORD idx = 0;; ++idx)
    {
        DWORD name_len = ARRAYSIZE(subkey_name);
        LONG enum_res = RegEnumKeyExW(h_root, idx, subkey_name, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (enum_res != ERROR_SUCCESS)
        {
            break;
        }

        std::wstring name(subkey_name, name_len);
        if (_wcsicmp(name.c_str(), keep_key_name.c_str()) == 0)
        {
            continue;
        }

        // Remove Velopack's own Uninstall entry or stale Vlpk* entries from earlier
        // channel names in the same installation root.
        wchar_t val_buf[1024] = { 0 };
        DWORD val_size = sizeof(val_buf);
        if (name.rfind(L"Vlpk", 0) == 0)
        {
            if (RegGetValueW(h_root, name.c_str(), L"UninstallString", RRF_RT_REG_SZ, nullptr, val_buf, &val_size) == ERROR_SUCCESS &&
                _wcsicmp(val_buf, uninstall_cmd.c_str()) == 0)
            {
                keys_to_delete.push_back(name);
            }
        }
        else if (RegGetValueW(h_root, name.c_str(), L"InstallLocation", RRF_RT_REG_SZ, nullptr, val_buf, &val_size) == ERROR_SUCCESS &&
                 paths_are_equal(val_buf, install_root))
        {
            keys_to_delete.push_back(name);
        }
    }
    RegCloseKey(h_root);

    for (const std::wstring& stale_key : keys_to_delete)
    {
        std::wstring full_path = std::wstring(uninstall_root) + L"\\" + stale_key;
        RegDeleteTreeW(HKEY_CURRENT_USER, full_path.c_str());
    }
}

static void register_uninstall_info(const std::wstring& install_dir,
                                    const std::wstring& app_name,
                                    const std::wstring& version)
{
    std::wstring app_name_oneword = get_app_name_oneword();
    // Clears velopack's recently created 'uninstall' registry entry.
    // We are going to use a custom one.
    // Note that velopack doesn't know about our custom entry.
    std::wstring key_path = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" + app_name_oneword;
    RegDeleteTreeW(HKEY_CURRENT_USER, key_path.c_str());

    std::filesystem::path install_root_path = std::filesystem::path(install_dir).parent_path();
    std::filesystem::path update_exe = install_root_path / L"Update.exe";
    std::wstring uninstall_cmd = L"\"" + update_exe.wstring() + L"\" --uninstall";
    std::wstring custom_key_name = L"Vlpk" + app_name_oneword;
    cleanup_stale_uninstall_entries(custom_key_name, install_root_path.wstring(), uninstall_cmd);

    // Use a unique key name to avoid conflicts with any existing NSIS-based uninstall info,
    // which can cause only one of the two entries to show up in the Add/Remove Programs list.
    // The UI will show DisplayName, so the key name itself is not important to be user-friendly.
    key_path = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" + custom_key_name;
    HKEY hkey;

    if (RegCreateKeyExW(HKEY_CURRENT_USER, key_path.c_str(), 0, NULL,
                        REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hkey, NULL) == ERROR_SUCCESS)
    {
        std::wstring exe_path = install_dir + L"\\" + get_viewer_exe_name();

        RegSetValueExW(hkey, L"DisplayName", 0, REG_SZ,
                      (BYTE*)app_name.c_str(), (DWORD)((app_name.size() + 1) * sizeof(wchar_t)));
        RegSetValueExW(hkey, L"DisplayVersion", 0, REG_SZ,
                      (BYTE*)version.c_str(), (DWORD)((version.size() + 1) * sizeof(wchar_t)));
        RegSetValueExW(hkey, L"Publisher", 0, REG_SZ,
                      (BYTE*)L"SoapStorm Project", 36);
        RegSetValueExW(hkey, L"UninstallString", 0, REG_SZ,
                      (BYTE*)uninstall_cmd.c_str(), (DWORD)((uninstall_cmd.size() + 1) * sizeof(wchar_t)));
        RegSetValueExW(hkey, L"DisplayIcon", 0, REG_SZ,
                      (BYTE*)exe_path.c_str(), (DWORD)((exe_path.size() + 1) * sizeof(wchar_t)));

        std::wstring link_url = L"https://github.com/soapyf/soapstorm/issues";
        RegSetValueExW(hkey, L"HelpLink", 0, REG_SZ,
            (BYTE*)link_url.c_str(), (DWORD)((link_url.size() + 1) * sizeof(wchar_t)));

        link_url = L"https://github.com/soapyf/soapstorm";
        RegSetValueExW(hkey, L"URLInfoAbout", 0, REG_SZ,
            (BYTE*)link_url.c_str(), (DWORD)((link_url.size() + 1) * sizeof(wchar_t)));

        link_url = L"https://github.com/soapyf/soapstorm/releases";
        RegSetValueExW(hkey, L"URLUpdateInfo", 0, REG_SZ,
            (BYTE*)link_url.c_str(), (DWORD)((link_url.size() + 1) * sizeof(wchar_t)));

        DWORD no_modify = 1;
        RegSetValueExW(hkey, L"NoModify", 0, REG_DWORD, (BYTE*)&no_modify, sizeof(DWORD));
        RegSetValueExW(hkey, L"NoRepair", 0, REG_DWORD, (BYTE*)&no_modify, sizeof(DWORD));

        // Format YYYYMMDD
        wchar_t dateStr[9];
        time_t t = time(NULL);
        struct tm tm;
        localtime_s(&tm, &t);
        wcsftime(dateStr, 9, L"%Y%m%d", &tm);
        RegSetValueExW(hkey, L"InstallDate", 0, REG_SZ, (BYTE*)dateStr, (DWORD)((wcslen(dateStr) + 1) * sizeof(wchar_t))); // Let Windows fill in the install date

        // 800 MB, inaccurate, but for a rough idea.
        // We can check folder size here, but it would take time and
        // information is of low importance.
        DWORD estimated_size = 800000;
        RegSetValueExW(hkey, L"EstimatedSize", 0, REG_DWORD, (BYTE*)&estimated_size, sizeof(DWORD));

        RegCloseKey(hkey);
    }
}

static void unregister_uninstall_info()
{
    std::wstring app_name_oneword = get_app_name_oneword();
    std::wstring key_path = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Vlpk" + app_name_oneword;
    RegDeleteTreeW(HKEY_CURRENT_USER, key_path.c_str());
}

static void create_shortcuts(
    const std::wstring& install_dir,
    const std::wstring& app_name)
{
    std::wstring exe_path = install_dir + L"\\" + get_viewer_exe_name();
    std::wstring start_menu_dir = get_start_menu_path() + L"\\" + app_name;
    std::wstring desktop_path = get_desktop_path();

    CreateDirectoryW(start_menu_dir.c_str(), NULL);

    create_shortcut(start_menu_dir + L"\\" + app_name + L".lnk",
                    exe_path, L"", app_name, exe_path);

    create_shortcut(desktop_path + L"\\" + app_name + L".lnk",
                    exe_path, L"", app_name, exe_path);
}

static void remove_shortcuts(const std::wstring& app_name)
{
    std::wstring start_menu_dir = get_start_menu_path() + L"\\" + app_name;
    std::wstring desktop_path = get_desktop_path();

    DeleteFileW((start_menu_dir + L"\\" + app_name + L".lnk").c_str());
    RemoveDirectoryW(start_menu_dir.c_str());
    DeleteFileW((desktop_path + L"\\" + app_name + L".lnk").c_str());
}

static void on_first_run(void* p_user_data, const char* app_version)
{
    // Velopack first executes 'after install' hook, then writes registry,
    // then executes 'on first run' hook.
    // As we need to clear velopack's 'uninstall' registry entry and use
    // our own, clean it here instead of on_after_install.

    std::wstring install_dir = get_install_dir();
    std::wstring app_name = get_app_name();
    std::wstring version = utf8_to_wstring(app_version);

    register_uninstall_info(install_dir, app_name, version);
    // Drop install related settings
    // Unfortunately gDirUtilp is not initialized yet and it's shouldn't
    // be possible to change location of the settings. For now it's simpler
    // to hardcode the location.
    std::optional<std::string> app_data = LLStringUtil::getoptenv("APPDATA");
    if (app_data)
    {
        // Strip trailing delimiter if present
        std::string app_data_path = *app_data;
        if (!app_data_path.empty() && (app_data_path.back() == '\\' || app_data_path.back() == '/'))
        {
            app_data_path.pop_back();
        }

        // <FS:TJ> Look for Firestorms settings.xml and not LL's
        //std::string user_settings_path = app_data_path + "\\SecondLife\\user_settings\\settings.xml";
        std::string user_settings_path = app_data_path + "\\" + APP_NAME + "_x64\\user_settings\\settings.xml";
        // </FS:TJ>
        LLControlGroup settings("global");
        if (settings.loadFromFile(user_settings_path))
        {
            // If user reinstalls or updates, we want to recheck for nsis leftovers.
            if (settings.controlExists("PreviousInstallChecked"))
            {
                settings.setBOOL("PreviousInstallChecked", false);
            }
            settings.saveToFile(user_settings_path, true);
        }
    }
}

static void apply_windows_integration(const std::wstring& install_dir,
                                      const std::wstring& app_name,
                                      const std::wstring& exe_name)
{
    std::wstring exe_path = install_dir + L"\\" + exe_name;
    register_protocol_handlers(exe_path);

    // Register AppUserModelID for taskbar pinning support
    register_app_user_model_id(exe_name);

    create_shortcuts(install_dir, app_name);
}

static void on_after_install(void* user_data, const char* app_version)
{
    std::wstring install_dir = get_install_dir();
    std::wstring app_name = get_app_name();
    std::wstring exe_name = get_viewer_exe_name();

    apply_windows_integration(install_dir, app_name, exe_name);
}

static void on_after_update(void* user_data, const char* app_version)
{
    // Update.exe writes its Uninstall registry key before running --veloapp-updated,
    // so refresh protocol handlers, shortcuts, AppUserModelID, and custom uninstall info here.
    std::wstring install_dir = get_install_dir();
    std::wstring app_name = get_app_name();
    std::wstring exe_name = get_viewer_exe_name();

    apply_windows_integration(install_dir, app_name, exe_name);
    register_uninstall_info(install_dir, app_name, utf8_to_wstring(app_version));
}

static void unregister_owned_protocol_handlers(const std::wstring& install_root)
{
    const wchar_t* protocols[] = {
        PROTOCOL_SECONDLIFE,
        PROTOCOL_GRID_INFO,
        PROTOCOL_HOP_OPENSIM,
        PROTOCOL_GRID_INFO_OPENSIM
    };

    bool changed = false;
    for (const wchar_t* protocol : protocols)
    {
        std::wstring cmd_key_path = std::wstring(L"SOFTWARE\\Classes\\") + protocol + L"\\shell\\open\\command";
        wchar_t cmd_buf[1024] = { 0 };
        DWORD cmd_size = sizeof(cmd_buf);
        if (RegGetValueW(HKEY_CURRENT_USER, cmd_key_path.c_str(), nullptr,
                         RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, cmd_buf, &cmd_size) == ERROR_SUCCESS)
        {
            std::wstring registered_exe = extract_command_exe_path(cmd_buf);
            if (!registered_exe.empty() &&
                !is_path_within_dir(registered_exe, install_root) &&
                PathFileExistsW(registered_exe.c_str()))
            {
                // Another existing installation owns this protocol; leave it intact.
                continue;
            }
            unregister_protocol_handler(protocol);
            changed = true;
        }
    }

    if (changed)
    {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
}

static void on_before_uninstall(void* user_data, const char* app_version)
{
    std::wstring app_name = get_app_name();
    std::wstring exe_name = get_viewer_exe_name();
    std::wstring install_dir = get_install_dir();
    std::wstring install_root = std::filesystem::path(install_dir).parent_path().wstring();

    unregister_owned_protocol_handlers(install_root);
    unregister_app_user_model_id(exe_name);
    remove_shortcuts(app_name);

    LLAppViewerWin32::sendShutdownToOtherInstances(install_dir);

    unregister_uninstall_info();
}

static void on_log_message(void* user_data, const char* level, const char* message)
{
    OutputDebugStringA("[Velopack] ");
    OutputDebugStringA(level);
    OutputDebugStringA(": ");
    OutputDebugStringA(message);
    OutputDebugStringA("\n");
}

static void set_runtime_app_user_model_id()
{
    // Ensure taskbar grouping uses a stable ID independent of exe path
    // (wrapper exe vs current\ exe).
    const std::wstring app_user_model_id = get_app_user_model_id();
    HRESULT appid_hr = SetCurrentProcessExplicitAppUserModelID(app_user_model_id.c_str());
    if (FAILED(appid_hr))
    {
        LL_WARNS("Velopack") << "SetCurrentProcessExplicitAppUserModelID failed: 0x"
            << std::hex << appid_hr << LL_ENDL;
    }
}

#elif LL_DARWIN

// macOS-specific hooks
// TODO: Implement protocol handler registration via Launch Services
// TODO: Implement app bundle management

static void on_first_run(void* user_data, const char* app_version)
{
}

static void on_after_install(void* user_data, const char* app_version)
{
    // macOS handles protocol registration via Info.plist CFBundleURLTypes
    // No additional registration needed at runtime
    LL_INFOS("Velopack") << "macOS post-install hook called for version: " << app_version << LL_ENDL;
}

static void on_after_update(void* user_data, const char* app_version)
{
    LL_INFOS("Velopack") << "macOS post-update hook called for version: " << app_version << LL_ENDL;
}

static void on_before_uninstall(void* user_data, const char* app_version)
{
    LL_INFOS("Velopack") << "macOS pre-uninstall hook called for version: " << app_version << LL_ENDL;
}

static void on_log_message(void* user_data, const char* level, const char* message)
{
    LL_INFOS("Velopack") << "[" << level << "] " << message << LL_ENDL;
}

#endif // LL_WINDOWS / LL_DARWIN

//
// Common progress callback and state
//

static std::atomic<bool> sIsDownloading{false};
static std::atomic<bool> sDownloadIsDelta{false};
static std::atomic<int> sLastReportedPercent{-1};

static void on_progress(void* user_data, size_t progress)
{
    int p = static_cast<int>(progress);
    if (sLastReportedPercent.exchange(p) == p)
    {
        return;
    }

    bool isDelta = sDownloadIsDelta.load();
    F32 mappedProgress = isDelta ? ((F32)p * 0.45f) : (F32)p;
    std::string text = isDelta
        ? llformat("Downloading differential patch: %d%%", p)
        : llformat("Downloading update: %d%%", p);

    LLAppViewer::instance()->postToMainCoro([mappedProgress, text]()
    {
        LLFloaterUpdateProgress::setProgress(mappedProgress, text);
    });

    if (sProgressCallback)
    {
        sProgressCallback(p);
    }
}

static void on_vpk_log(void* p_user_data,
    const char* psz_level,
    const char* psz_message)
{
    std::string msg = psz_message ? psz_message : "";
    LL_DEBUGS("Velopack") << msg << LL_ENDL;

    if (sIsDownloading.load())
    {
        if (msg.find("Falling back to full update") != std::string::npos)
        {
            sDownloadIsDelta = false;
            LLAppViewer::instance()->postToMainCoro([]()
            {
                LLFloaterUpdateProgress::setProgress(0.0f, "Falling back to full download...");
            });
        }
    }
}

//
// Version comparison helper
//

// Compare running version against a VVM version string "major.minor.patch.build".
// Returns -1 if running < vvm, 0 if equal, 1 if running > vvm.
static int compare_running_version(const std::string& vvm_version)
{
    S32 major = 0, minor = 0, patch = 0;
    U64 build = 0;
    sscanf(vvm_version.c_str(), "%d.%d.%d.%llu", &major, &minor, &patch, &build);

    const LLVersionInfo& vi = LLVersionInfo::instance();
    S32 cur_major = vi.getMajor();
    S32 cur_minor = vi.getMinor();
    S32 cur_patch = vi.getPatch();
    U64 cur_build = vi.getBuild();

    if (cur_major != major) return cur_major < major ? -1 : 1;
    if (cur_minor != minor) return cur_minor < minor ? -1 : 1;
    if (cur_patch != patch) return cur_patch < patch ? -1 : 1;
    if (cur_build != build) return cur_build < build ? -1 : 1;
    return 0;
}

//
// Update manager lifecycle
//

static bool sLastPrereleaseState = false;

static void ensure_update_manager(bool allow_downgrade)
{
    bool include_prereleases = gSavedSettings.getBOOL("UpdaterWillingToTest");

    if (sUpdateManager && sLastPrereleaseState != include_prereleases)
    {
        LL_INFOS("Velopack") << "Prerelease preference changed to " << (include_prereleases ? "true" : "false")
                             << ", recreating Velopack update manager" << LL_ENDL;
        vpkc_free_update_manager(sUpdateManager);
        sUpdateManager = nullptr;
        if (sUpdateSource)
        {
            vpkc_free_source(sUpdateSource);
            sUpdateSource = nullptr;
        }
    }

    if (sUpdateManager)
        return;

    sLastPrereleaseState = include_prereleases;

    vpkc_update_options_t options = {};
    options.AllowVersionDowngrade = allow_downgrade;
    options.ExplicitChannel = nullptr;

    if (!sUpdateSource)
    {
        std::string repo_url = sUpdateUrl.empty() ? "https://github.com/soapyf/soapstorm" : sUpdateUrl;
        if (repo_url.find("github.com") != std::string::npos)
        {
            LL_INFOS("Velopack") << "Creating GitHub update source for " << repo_url 
                                 << " (prerelease=" << (include_prereleases ? "true" : "false") << ")" << LL_ENDL;
            sUpdateSource = vpkc_new_source_github(repo_url.c_str(), nullptr, include_prereleases);
        }
        else if (repo_url.rfind("http://", 0) == 0 || repo_url.rfind("https://", 0) == 0)
        {
            LL_INFOS("Velopack") << "Creating HTTP update source for " << repo_url << LL_ENDL;
            sUpdateSource = vpkc_new_source_http_url(repo_url.c_str());
        }
        else
        {
            LL_INFOS("Velopack") << "Creating file update source for " << repo_url << LL_ENDL;
            sUpdateSource = vpkc_new_source_file(repo_url.c_str());
        }
    }

    vpkc_locator_config_t* locator_ptr = nullptr;

#if LL_DARWIN
    // Try auto-detection first (works when the app bundle was packaged by vpk
    // and has UpdateMac + sq.version already present)
    if (!vpkc_new_update_manager_with_source(sUpdateSource, &options, nullptr, &sUpdateManager))
    {
        char err[512];
        vpkc_get_last_error(err, sizeof(err));
        LL_INFOS("Velopack") << "Auto-detect failed (" << ll_safe_string(err)
                             << "), falling back to explicit locator" << LL_ENDL;

        // Auto-detection failed - construct an explicit locator.
        // This handles legacy DMG installs that don't have Velopack's
        // install state (UpdateMac, sq.version) in the bundle.
        vpkc_locator_config_t locator = {};

        // The executable lives at <bundle>/Contents/MacOS/<exe>
        // The app bundle root is two levels up from the executable directory.
        std::string exe_dir = gDirUtilp->getExecutableDir();
        std::string bundle_root = exe_dir + "/../..";
        char resolved[PATH_MAX];
        if (realpath(bundle_root.c_str(), resolved))
        {
            bundle_root = resolved;
        }

        // Construct a version string in Velopack SemVer format: major.minor.patch-build
        const LLVersionInfo& vi = LLVersionInfo::instance();
        std::string current_version = llformat("%d.%d.%d-%llu",
            vi.getMajor(), vi.getMinor(), vi.getPatch(), vi.getBuild());

        // Create a minimal sq.version manifest so Velopack knows our version.
        // Proper vpk-packaged builds have this in the bundle already.
        std::string manifest_path = gDirUtilp->getExpandedFilename(LL_PATH_TEMP, "sq.version");
        {
            std::string app_name = LLVersionInfo::instance().getChannel();
            std::string pack_id = app_name;
            pack_id.erase(std::remove(pack_id.begin(), pack_id.end(), ' '), pack_id.end());

            std::string nuspec = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<package xmlns=\"http://schemas.microsoft.com/packaging/2010/07/nuspec.xsd\">\n"
                "  <metadata>\n"
                "    <id>" + pack_id + "</id>\n"
                "    <version>" + current_version + "</version>\n"
                "    <title>" + app_name + "</title>\n"
                "  </metadata>\n"
                "</package>\n";

            llofstream manifest_file(manifest_path, std::ios::trunc);
            if (manifest_file.is_open())
            {
                manifest_file << nuspec;
                manifest_file.close();
            }
        }

        std::string packages_dir = gDirUtilp->getExpandedFilename(LL_PATH_TEMP, "velopack-packages");
        LLFile::mkdir(packages_dir);

        locator.RootAppDir = const_cast<char*>(bundle_root.c_str());
        locator.CurrentBinaryDir = const_cast<char*>(exe_dir.c_str());
        locator.ManifestPath = const_cast<char*>(manifest_path.c_str());
        locator.PackagesDir = const_cast<char*>(packages_dir.c_str());
        locator.UpdateExePath = nullptr;
        locator.IsPortable = false;

        locator_ptr = &locator;

        LL_INFOS("Velopack") << "Explicit locator: RootAppDir=" << bundle_root
                             << " CurrentBinaryDir=" << exe_dir
                             << " Version=" << current_version << LL_ENDL;

        if (!vpkc_new_update_manager_with_source(sUpdateSource, &options, locator_ptr, &sUpdateManager))
        {
            char err2[512];
            vpkc_get_last_error(err2, sizeof(err2));
            LL_WARNS("Velopack") << "Failed to create update manager: " << ll_safe_string(err2) << LL_ENDL;
        }
    }
    return;
#endif

    // Windows: Velopack auto-detection works because the viewer is installed
    // by Velopack's Setup.exe which creates the proper install structure.
    if (!vpkc_new_update_manager_with_source(sUpdateSource, &options, nullptr, &sUpdateManager))
    {
        char err[512];
        vpkc_get_last_error(err, sizeof(err));
        LL_WARNS("Velopack") << "Failed to create update manager: " << ll_safe_string(err) << LL_ENDL;
    }
}

//
// Public API - Cross-platform
//

bool velopack_initialize()
{
#if LL_WINDOWS
    // Needs to be called on each run for consistent taskbar behavior.
    set_runtime_app_user_model_id();
#endif

    vpkc_set_logger(on_log_message, nullptr);
    vpkc_app_set_auto_apply_on_startup(true);

#if LL_WINDOWS || LL_DARWIN
    vpkc_app_set_hook_first_run(on_first_run);
    vpkc_app_set_hook_after_install(on_after_install);
    vpkc_app_set_hook_after_update(on_after_update);
    vpkc_app_set_hook_before_uninstall(on_before_uninstall);
#endif

    vpkc_app_run(nullptr);

#if LL_WINDOWS
    // Repair missing, broken, or outdated SLURL protocol handlers in this Velopack install
    // (for example, after uninstalling legacy NSIS deletes HKCR/HKCU keys or updating from an
    // older build without an after-update hook).
    ensure_protocol_handlers_registered();
#endif
    return true;
}

bool velopack_is_available()
{
    ensure_update_manager(false);
    return sUpdateManager != nullptr;
}

static std::string get_velopack_log_path()
{
#if LL_WINDOWS
    std::string cache_dir = gDirUtilp->getOSCacheDir();
    if (!cache_dir.empty())
    {
        std::string app_name = ll_convert<std::string>(get_app_name());
        return gDirUtilp->add(cache_dir, "velopack", "velopack_" + app_name + ".log");
    }
#elif LL_DARWIN
    std::string cache_dir = gDirUtilp->getOSCacheDir();
    if (!cache_dir.empty())
    {
        std::string app_name = LLVersionInfo::instance().getChannel();
        app_name.erase(std::remove(app_name.begin(), app_name.end(), ' '), app_name.end());
        return gDirUtilp->add(cache_dir, "velopack", "velopack_" + app_name + ".log");
    }
#endif
    return "";
}

// Downloads the update that was found during the check phase.
// Operates on sPendingCheckInfo which was set by velopack_check_for_updates.
static bool velopack_download_pending_update()
{
    if (!sUpdateManager || !sPendingCheckInfo)
    {
        LL_WARNS("Velopack") << "No pending check info to download" << LL_ENDL;
        return false;
    }

    sDownloadIsDelta = (sPendingCheckInfo->DeltasToTargetCount > 0);
    sLastReportedPercent = -1;

    LL_DEBUGS("Velopack") << "Setting up detailed logging";
    vpkc_set_logger(on_vpk_log, nullptr);
    LL_CONT << LL_ENDL;
    LL_INFOS("Velopack") << "Downloading update via Velopack (deltas will be prioritized)..." << LL_ENDL;

    std::atomic<bool> stopWatcher{false};
    std::thread logWatcher;

    if (sDownloadIsDelta)
    {
        std::string logPath = get_velopack_log_path();
        logWatcher = std::thread([logPath, &stopWatcher]()
        {
            S64 lastOffset = 0;
            llstat initStat;
            if (!logPath.empty() && LLFile::stat(logPath, &initStat) == 0)
            {
                lastOffset = initStat.st_size;
            }

            int lastMilestone = 0;

            while (!stopWatcher.load())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                if (stopWatcher.load()) break;

                if (logPath.empty())
                    continue;

                llstat fileStat;
                if (LLFile::stat(logPath, &fileStat) != 0)
                    continue;

                S64 currentSize = fileStat.st_size;
                if (currentSize <= lastOffset)
                    continue;

                std::ifstream logFile(logPath, std::ios::in | std::ios::binary);
                if (!logFile.is_open())
                    continue;

                logFile.seekg(lastOffset);
                size_t bytesToRead = static_cast<size_t>(currentSize - lastOffset);
                std::string buffer(bytesToRead, '\0');
                logFile.read(&buffer[0], bytesToRead);
                lastOffset = currentSize;

                std::istringstream stream(buffer);
                std::string line;
                while (std::getline(stream, line))
                {
                    if (line.empty()) continue;

                    if (lastMilestone < 1 && line.find("Extracting base package") != std::string::npos)
                    {
                        lastMilestone = 1;
                        LLAppViewer::instance()->postToMainCoro([]()
                        {
                            LLFloaterUpdateProgress::setProgress(50.0f, "Extracting base package...");
                        });
                    }
                    else if (lastMilestone < 2 && (line.find("Base package extracted") != std::string::npos ||
                                                   line.find("extracting apply delta patch") != std::string::npos))
                    {
                        lastMilestone = 2;
                        LLAppViewer::instance()->postToMainCoro([]()
                        {
                            LLFloaterUpdateProgress::setProgress(65.0f, "Preparing differential patch...");
                        });
                    }
                    else if (lastMilestone < 3 && line.find("applying zsdiff patch") != std::string::npos)
                    {
                        lastMilestone = 3;
                        LLAppViewer::instance()->postToMainCoro([]()
                        {
                            LLFloaterUpdateProgress::setProgress(75.0f, "Applying differential patch...");
                        });
                    }
                    else if (lastMilestone < 4 && (line.find("Asembling output package") != std::string::npos ||
                                                   line.find("Assembling output package") != std::string::npos))
                    {
                        lastMilestone = 4;
                        LLAppViewer::instance()->postToMainCoro([]()
                        {
                            LLFloaterUpdateProgress::setProgress(85.0f, "Assembling updated package...");
                        });
                    }
                    else if (lastMilestone < 5 && line.find("Successfully applied") != std::string::npos)
                    {
                        lastMilestone = 5;
                        LLAppViewer::instance()->postToMainCoro([]()
                        {
                            LLFloaterUpdateProgress::setProgress(98.0f, "Verifying package...");
                        });
                    }
                }
            }
        });
    }

    bool downloadSuccess = vpkc_download_updates(sUpdateManager, sPendingCheckInfo, on_progress, nullptr);

    stopWatcher = true;
    if (logWatcher.joinable())
    {
        logWatcher.join();
    }

    if (downloadSuccess)
    {
        if (sPendingUpdate && sPendingUpdate != sPendingCheckInfo)
        {
            vpkc_free_update_info(sPendingUpdate);
        }
        sPendingUpdate = sPendingCheckInfo;
        sPendingCheckInfo = nullptr; // Ownership transferred
        LL_INFOS("Velopack") << "Update downloaded and pending application" << LL_ENDL;
        return true;
    }
    else
    {
        char descr[512];
        vpkc_get_last_error(descr, sizeof(descr));
        LL_WARNS("Velopack") << "Failed to download update: " << ll_safe_string((const char*)descr) << LL_ENDL;
        return false;
    }
}

static void on_downloading_closed(const LLSD& notification, const LLSD& response)
{
    sDownloadingNotification = nullptr;
    if (sIsRequired)
    {
        // User closed the downloading dialog during a required update - re-show it
        show_downloading_notification(sTargetVersion);
    }
}

static void show_downloading_notification(const std::string& version)
{
    LLFloaterUpdateProgress::show(version);
}

static void dismiss_downloading_notification()
{
    LLFloaterUpdateProgress::hide();
    if (sDownloadingNotification)
    {
        LLNotificationsUtil::cancel(sDownloadingNotification);
        sDownloadingNotification = nullptr;
    }
}

void velopack_start_download(bool is_required, std::function<void(bool success)> completion_cb)
{
    if (sIsDownloading.exchange(true))
    {
        LL_WARNS("Velopack") << "Download already in progress, ignoring duplicate start request" << LL_ENDL;
        if (completion_cb) completion_cb(false);
        return;
    }

    sIsRequired = is_required;

    // If we don't have pending check info yet, run an update check first
    if (!sPendingCheckInfo)
    {
        ensure_update_manager(false);
        if (!sUpdateManager)
        {
            sIsDownloading = false;
            if (completion_cb) completion_cb(false);
            return;
        }

        vpkc_update_info_t* update_info = nullptr;
        vpkc_update_check_t result = vpkc_check_for_updates(sUpdateManager, &update_info);
        if (result != UPDATE_AVAILABLE || !update_info)
        {
            LL_WARNS("Velopack") << "No update available during start_download (result=" << result << ")" << LL_ENDL;
            sIsDownloading = false;
            if (completion_cb) completion_cb(false);
            return;
        }
        sPendingCheckInfo = update_info;
        if (update_info->TargetFullRelease && update_info->TargetFullRelease->Version)
        {
            sTargetVersion = update_info->TargetFullRelease->Version;
        }
    }

    show_downloading_notification(sTargetVersion);

    std::thread([is_required, completion_cb]()
    {
        bool success = velopack_download_pending_update();
        LLAppViewer::instance()->postToMainCoro([is_required, success, completion_cb]()
        {
            sIsDownloading = false;
            dismiss_downloading_notification();
            if (success)
            {
                if (is_required)
                {
                    LL_INFOS("Velopack") << "Required update downloaded, applying update and restarting" << LL_ENDL;
                    velopack_request_restart_after_update();
                    velopack_apply_pending_update(true);
                    LLAppViewer::instance()->requestQuit();
                }
                else
                {
                    LL_INFOS("Velopack") << "Optional update downloaded, notifying user" << LL_ENDL;
                    LLSD args;
                    args["VERSION"] = sTargetVersion;
                    args["URL"] = sReleaseNotesUrl;
                    LLNotificationsUtil::add("FSUpdateDownloadComplete", args, LLSD(),
                        [](const LLSD& notification, const LLSD& response)
                        {
                            S32 option = LLNotificationsUtil::getSelectedOption(notification, response);
                            if (option == 0) // Install Now
                            {
                                LL_INFOS("Velopack") << "User chose Install Now, applying update and restarting" << LL_ENDL;
                                velopack_request_restart_after_update();
                                velopack_apply_pending_update(true);
                                LLAppViewer::instance()->requestQuit();
                            }
                        });
                }
            }
            else
            {
                LLNotificationsUtil::add("FSUpdateDownloadFailed");
            }

            if (completion_cb)
            {
                completion_cb(success);
            }
        });
    }).detach();
}

static void on_required_update_response(const LLSD& notification, const LLSD& response)
{
    LL_INFOS("Velopack") << "Required update acknowledged, starting download" << LL_ENDL;
    velopack_start_download(true);
}

static void on_optional_update_response(const LLSD& notification, const LLSD& response)
{
    S32 option = LLNotificationsUtil::getSelectedOption(notification, response);
    if (option == 0) // "Install"
    {
        LL_INFOS("Velopack") << "User accepted optional update, starting download" << LL_ENDL;
        velopack_start_download(false);
    }
    else
    {
        LL_INFOS("Velopack") << "User declined optional update (option=" << option << ")" << LL_ENDL;
        // Free the check info since user declined
        if (sPendingCheckInfo)
        {
            vpkc_free_update_info(sPendingCheckInfo);
            sPendingCheckInfo = nullptr;
        }
    }
}

static void show_required_update_prompt()
{
    LLSD args;
    args["VERSION"] = sTargetVersion;
    args["URL"] = sReleaseNotesUrl;
    LLNotificationsUtil::add("PauseForUpdate", args, LLSD(), on_required_update_response);
}

void velopack_check_for_updates(const std::string& required_version, const std::string& relnotes_url)
{
    if (sUpdateUrl.empty())
    {
        sUpdateUrl = "https://github.com/soapyf/soapstorm";
    }

    // Allow downgrades only for rollbacks: VVM requires a version that's
    // strictly lower than what we're running (e.g., a retracted build).
    bool has_required = !required_version.empty();
    int ver_cmp = has_required ? compare_running_version(required_version) : 0;
    bool allow_downgrade = ver_cmp > 0; // running > required -> rollback scenario
    ensure_update_manager(allow_downgrade);
    if (!sUpdateManager)
        return;

    // Ask Velopack to check its feed - this is the source of truth
    vpkc_update_info_t* update_info = nullptr;
    vpkc_update_check_t result = vpkc_check_for_updates(sUpdateManager, &update_info);

    if (result != UPDATE_AVAILABLE || !update_info)
    {
        LL_INFOS("Velopack") << "No update available from feed (result=" << result << ")" << LL_ENDL;
        return;
    }

    // Extract the actual target version from Velopack's feed
    std::string target_version = update_info->TargetFullRelease->Version
        ? update_info->TargetFullRelease->Version : "";
    LL_INFOS("Velopack") << "Update available: " << target_version
                         << " (required_version=" << required_version << ")" << LL_ENDL;

    // Store state for the prompt/download phase
    sReleaseNotesUrl = relnotes_url;
    sTargetVersion = target_version;
    if (sPendingCheckInfo)
    {
        vpkc_free_update_info(sPendingCheckInfo);
    }
    sPendingCheckInfo = update_info;

    // Determine if this is mandatory: running version is below VVM's required floor
    bool is_required = ver_cmp < 0; // running < required -> must update
    sIsRequired = is_required;

    if (is_required)
    {
        LL_INFOS("Velopack") << "Required update (running below " << required_version
                             << "), prompting user for " << target_version << LL_ENDL;
        show_required_update_prompt();
        return;
    }

    // Optional update - check user preference
    U32 updater_setting = gSavedSettings.getU32("UpdaterServiceSetting");

    if (updater_setting == 3)
    {
        // "Install each update automatically" - download silently, apply on quit
        LL_INFOS("Velopack") << "Optional update to " << target_version
                             << ", downloading automatically (UpdaterServiceSetting=3)" << LL_ENDL;
        velopack_start_download(false);
        return;
    }

    // User opted out of optional update reminders entirely. Required
    // updates (blocked-version floor) never reach this point and still
    // prompt; automatic installs (setting 3) are handled above.
    if (gSavedSettings.getBOOL("FSNoUpdateReminders"))
    {
        LL_INFOS("Velopack") << "Optional update available (" << target_version
                             << "), but optional update reminders are disabled" << LL_ENDL;
        return;
    }

    // Default / value 1: "Ask me when an optional update is ready to install"
    LL_INFOS("Velopack") << "Optional update available (" << target_version << "), prompting user" << LL_ENDL;
    LLSD args;
    args["VERSION"] = target_version;
    args["URL"] = relnotes_url;
    LLNotificationsUtil::add("PromptOptionalUpdate", args, LLSD(), on_optional_update_response);
}

std::string velopack_get_current_version()
{
    if (!sUpdateManager)
    {
        return "";
    }

    char version[64];
    size_t len = vpkc_get_current_version(sUpdateManager, version, sizeof(version));
    if (len > 0)
    {
        return std::string(version, len);
    }
    return "";
}

static bool sApplyDispatched = false;

bool velopack_is_update_pending()
{
    if (sApplyDispatched)
    {
        return false;
    }
    if (sPendingUpdate != nullptr)
    {
        return true;
    }
    if (sUpdateManager)
    {
        vpkc_asset_t* asset = nullptr;
        if (vpkc_update_pending_restart(sUpdateManager, &asset))
        {
            if (asset)
            {
                vpkc_free_asset(asset);
            }
            return true;
        }
    }
    return false;
}

bool velopack_is_required_update_in_progress()
{
    return sIsRequired && sPendingCheckInfo != nullptr;
}

std::string velopack_get_required_update_version()
{
    return sTargetVersion;
}

bool velopack_should_restart_after_update()
{
    return sRestartAfterUpdate;
}

void velopack_request_restart_after_update()
{
    sRestartAfterUpdate = true;
}

void velopack_apply_pending_update(bool restart)
{
    if (sApplyDispatched)
    {
        LL_WARNS("Velopack") << "Update application already dispatched, ignoring duplicate call" << LL_ENDL;
        return;
    }

    if (!sUpdateManager)
    {
        LL_WARNS("Velopack") << "Cannot apply update: no update manager" << LL_ENDL;
        return;
    }

    vpkc_asset_t* asset = nullptr;
    bool should_free_asset = false;

    if (sPendingUpdate && sPendingUpdate->TargetFullRelease)
    {
        asset = sPendingUpdate->TargetFullRelease;
    }
    else
    {
        if (vpkc_update_pending_restart(sUpdateManager, &asset))
        {
            should_free_asset = true;
        }
    }

    if (!asset)
    {
        LL_WARNS("Velopack") << "Cannot apply update: no pending asset found" << LL_ENDL;
        return;
    }

    LL_INFOS("Velopack") << "Applying pending update (restart=" << restart 
                         << ", asset=" << (asset->FileName ? asset->FileName : "unknown") << ")" << LL_ENDL;
    sApplyDispatched = true;
    bool success = vpkc_wait_exit_then_apply_updates(sUpdateManager,
                                                     asset,
                                                     false,
                                                     restart,
                                                     nullptr, 0);
    if (!success)
    {
        char descr[512];
        vpkc_get_last_error(descr, sizeof(descr));
        LL_WARNS("Velopack") << "vpkc_wait_exit_then_apply_updates failed: " << ll_safe_string((const char*)descr) << LL_ENDL;
    }
    else
    {
        LL_INFOS("Velopack") << "Update application dispatched successfully to Velopack updater" << LL_ENDL;
    }

    if (should_free_asset && asset)
    {
        vpkc_free_asset(asset);
    }
}

void velopack_cleanup()
{
    sApplyDispatched = false;
    if (sUpdateManager)
    {
        vpkc_free_update_manager(sUpdateManager);
        sUpdateManager = nullptr;
    }
    if (sUpdateSource)
    {
        vpkc_free_source(sUpdateSource);
        sUpdateSource = nullptr;
    }
    if (sPendingUpdate)
    {
        vpkc_free_update_info(sPendingUpdate);
        sPendingUpdate = nullptr;
    }
    if (sPendingCheckInfo)
    {
        vpkc_free_update_info(sPendingCheckInfo);
        sPendingCheckInfo = nullptr;
    }
    sAssetUrlMap.clear();
    LLFloaterUpdateProgress::hide();
}

void velopack_set_update_url(const std::string& url)
{
    sUpdateUrl = url;
    LL_INFOS("Velopack") << "Update URL set to: " << url << LL_ENDL;
}

void velopack_set_progress_callback(std::function<void(int)> callback)
{
    sProgressCallback = callback;
}

#endif // LL_VELOPACK
