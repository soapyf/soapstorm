/**
 * @file llautoupdatechecker.cpp
 * @brief Implementation of automatic update checker
 */

#include "llviewerprecompiledheaders.h"

#include "llautoupdatechecker.h"
#include "llversioninfo.h"
#include "llcorehttputil.h"
#include "llnotificationsutil.h"
#include "llviewercontrol.h"
#include "llsdjson.h"
#include "llweb.h"
#include "llviewerwindow.h"
#include "llwindow.h"
#include "llappviewer.h"
#include <boost/json.hpp>

#if LL_VELOPACK
#include "llvelopack.h"
#endif

#include <sstream>

#include <algorithm>
#include <cctype>

// Update check URL
const std::string UPDATE_CHECK_URL = "https://api.github.com/repos/soapyf/soapstorm/releases/latest";

static std::string extract_version_from_tag(const std::string& tagName)
{
    if (tagName.empty()) return {};
    std::string ver = tagName;
    size_t vPos = ver.find_last_of('v');
    if (vPos != std::string::npos && vPos + 1 < ver.length() && std::isdigit(static_cast<unsigned char>(ver[vPos + 1])))
    {
        return ver.substr(vPos + 1);
    }
    else if (ver[0] == 'v')
    {
        return ver.substr(1);
    }
    return ver;
}

LLAutoUpdateChecker::LLAutoUpdateChecker()
:   mUpdateAvailable(false),
    mUpdateRequired(false),
    mCheckInProgress(false),
    mIsManualCheck(false)
{
    LL_INFOS("AutoUpdate") << "Auto-update checker initialized" << LL_ENDL;
}

LLAutoUpdateChecker::~LLAutoUpdateChecker()
{
}

void LLAutoUpdateChecker::checkForUpdate(bool is_manual)
{
    // Don't check if already checking
    if (mCheckInProgress)
    {
        LL_DEBUGS("AutoUpdate") << "Update check already in progress" << LL_ENDL;
        return;
    }

    mIsManualCheck = is_manual;

    // SkoomaStorm party build: never check for updates. The feed only
    // knows Soapstorm builds, so any offer would "upgrade" this install
    // to stock Soapstorm.
    if (LLVersionInfo::instance().getChannel().find("SkoomaStorm") != std::string::npos)
    {
        LL_INFOS("AutoUpdate") << "SkoomaStorm build, skipping update check" << LL_ENDL;
        return;
    }

    LL_INFOS("AutoUpdate") << "Starting update check" << LL_ENDL;
    mCheckInProgress = true;
    LLCoros::instance().launch("AutoUpdateCheck", 
        [this]() { checkUpdateCoro(); });
}

void LLAutoUpdateChecker::checkUpdateCoro()
{
    // Fetch update info from server
    LLCore::HttpRequest::policy_t httpPolicy(LLCore::HttpRequest::DEFAULT_POLICY_ID);
    LLCoreHttpUtil::HttpCoroutineAdapter::ptr_t httpAdapter =
        std::make_shared<LLCoreHttpUtil::HttpCoroutineAdapter>("AutoUpdateCheck", httpPolicy);

    LLCore::HttpRequest::ptr_t httpRequest = std::make_shared<LLCore::HttpRequest>();
    LLCore::HttpOptions::ptr_t httpOpts = std::make_shared<LLCore::HttpOptions>();
    httpOpts->setFollowRedirects(true);

    bool check_beta = gSavedSettings.getBOOL("UpdaterWillingToTest");

    std::string update_check_url = check_beta
        ? "https://api.github.com/repos/soapyf/soapstorm/releases?per_page=10"
        : "https://api.github.com/repos/soapyf/soapstorm/releases/latest";

    LL_INFOS("AutoUpdate") << "Fetching update info from: " << update_check_url
                           << " (include_beta=" << (check_beta ? "true" : "false") << ")" << LL_ENDL;

    // Add headers for User-Agent (required by GitHub API) and JSON format
    LLCore::HttpHeaders::ptr_t headers = std::make_shared<LLCore::HttpHeaders>();
    headers->append(HTTP_OUT_HEADER_USER_AGENT, "Soapstorm-Viewer-Updater");
    headers->append(HTTP_OUT_HEADER_ACCEPT, "application/json");
    headers->append(HTTP_OUT_HEADER_CONTENT_TYPE, "application/json");

    // Use getRawAndSuspend to get raw JSON instead of getAndSuspend which expects LLSD format
    LLSD result = httpAdapter->getRawAndSuspend(httpRequest, update_check_url, httpOpts, headers);

    LLCore::HttpStatus status = LLCoreHttpUtil::HttpCoroutineAdapter::getStatusFromLLSD(result);
    
    if (!status)
    {
        LL_WARNS("AutoUpdate") << "Failed to fetch update info: " << status.toString() << LL_ENDL;
        mCheckInProgress = false;
        return;
    }

    // Parse the response
    const LLSD::Binary &rawBody = result[LLCoreHttpUtil::HttpCoroutineAdapter::HTTP_RESULTS_RAW].asBinary();
    std::string body(rawBody.begin(), rawBody.end());
    
    LL_INFOS("AutoUpdate") << "Response body length: " << body.length() << " bytes" << LL_ENDL;
    LL_DEBUGS("AutoUpdate") << "Response body: " << body << LL_ENDL;
    
    // Parse JSON using boost::json with error handling
    boost::system::error_code ec;
    boost::json::value jsonVal = boost::json::parse(body, ec);
    
    if (ec.failed())
    {
        LL_WARNS("AutoUpdate") << "Failed to parse update info JSON: " << ec.message() << LL_ENDL;
        mCheckInProgress = false;
        return;
    }
    
    boost::json::object jsonObj;
    if (jsonVal.is_array())
    {
        const auto& arr = jsonVal.as_array();
        if (arr.empty())
        {
            LL_WARNS("AutoUpdate") << "Releases array is empty" << LL_ENDL;
            mCheckInProgress = false;
            return;
        }

        std::string bestVersion;
        const boost::json::object* bestObj = nullptr;

        for (const auto& item : arr)
        {
            if (!item.is_object()) continue;
            const auto& obj = item.as_object();

            bool isPrerelease = false;
            if (obj.contains("prerelease") && obj.at("prerelease").is_bool())
            {
                isPrerelease = obj.at("prerelease").as_bool();
            }

            if (isPrerelease && !check_beta)
            {
                continue; // Skip pre-releases if user didn't opt in
            }

            if (!obj.contains("tag_name") || !obj.at("tag_name").is_string())
            {
                continue;
            }

            std::string ver = extract_version_from_tag(obj.at("tag_name").as_string().c_str());
            if (ver.empty()) continue;

            if (bestObj == nullptr || isNewerVersion(ver, bestVersion))
            {
                bestVersion = ver;
                bestObj = &obj;
            }
        }

        if (!bestObj)
        {
            LL_INFOS("AutoUpdate") << "No suitable releases found in feed" << LL_ENDL;
            mCheckInProgress = false;
            if (mIsManualCheck)
            {
                showUpToDateNotification();
            }
            return;
        }
        jsonObj = *bestObj;
    }
    else if (jsonVal.is_object())
    {
        jsonObj = jsonVal.as_object();
    }
    else
    {
        LL_WARNS("AutoUpdate") << "Parsed JSON is neither an object nor an array" << LL_ENDL;
        mCheckInProgress = false;
        return;
    }
    
    LLSD updateData;
    std::string remoteVersion;
    std::string downloadUrl;
    double fileSizeMB = 0.0;
    
    if (jsonObj.contains("tag_name") && jsonObj.at("tag_name").is_string())
    {
        remoteVersion = extract_version_from_tag(jsonObj.at("tag_name").as_string().c_str());
    }
    
    // Choose appropriate file extension based on client OS
    std::string targetExt;
#if defined(LL_WINDOWS)
    targetExt = ".exe";
#elif defined(LL_LINUX)
    targetExt = ".tar.xz";
#endif

    if (jsonObj.contains("assets") && jsonObj.at("assets").is_array())
    {
        bool preferAVX2 = LLCPUFeatures::hasAVX2() && LLCPUFeatures::hasFMA3();
        std::string fallbackUrl;
        double fallbackSizeMB = 0.0;

        for (const auto& assetVal : jsonObj.at("assets").as_array())
        {
            if (assetVal.is_object())
            {
                const auto& assetObj = assetVal.as_object();
                if (assetObj.contains("name") && assetObj.contains("browser_download_url"))
                {
                    std::string assetName;
                    if (assetObj.at("name").is_string())
                    {
                        assetName = assetObj.at("name").as_string().c_str();
                    }
                    
                    std::string assetNameLower = assetName;
                    std::transform(assetNameLower.begin(), assetNameLower.end(), assetNameLower.begin(), ::tolower);
                    
                    bool match = false;
                    if (!targetExt.empty() && assetNameLower.size() >= targetExt.size())
                    {
                        if (assetNameLower.compare(assetNameLower.size() - targetExt.size(), targetExt.size(), targetExt) == 0)
                        {
                            match = true;
                        }
                    }
                    
                    if (match)
                    {
                        std::string url;
                        if (assetObj.at("browser_download_url").is_string())
                        {
                            url = assetObj.at("browser_download_url").as_string().c_str();
                        }
                        
                        double sizeMB = 0.0;
                        if (assetObj.contains("size"))
                        {
                            const auto& sizeVal = assetObj.at("size");
                            double sizeBytes = 0.0;
                            if (sizeVal.is_int64())
                            {
                                sizeBytes = static_cast<double>(sizeVal.as_int64());
                            }
                            else if (sizeVal.is_uint64())
                            {
                                sizeBytes = static_cast<double>(sizeVal.as_uint64());
                            }
                            else if (sizeVal.is_double())
                            {
                                sizeBytes = sizeVal.as_double();
                            }
                            sizeMB = sizeBytes / (1024.0 * 1024.0);
                        }

                        bool isAvx = (assetNameLower.find("avx") != std::string::npos);
                        bool isLegacy = (assetNameLower.find("legacy") != std::string::npos);

                        if ((preferAVX2 && isAvx) || (!preferAVX2 && isLegacy))
                        {
                            downloadUrl = url;
                            fileSizeMB = sizeMB;
                            break;
                        }
                        else if (fallbackUrl.empty())
                        {
                            fallbackUrl = url;
                            fallbackSizeMB = sizeMB;
                        }
                    }
                }
            }
        }

        if (downloadUrl.empty() && !fallbackUrl.empty())
        {
            downloadUrl = fallbackUrl;
            fileSizeMB = fallbackSizeMB;
        }
    }
    
    // Fallback: if no OS-specific asset was found, use the release page URL
    if (downloadUrl.empty() && jsonObj.contains("html_url") && jsonObj.at("html_url").is_string())
    {
        downloadUrl = jsonObj.at("html_url").as_string().c_str();
    }
    
    updateData["version"] = remoteVersion;
    updateData["download_url"] = downloadUrl;
    if (fileSizeMB > 0.0)
    {
        updateData["file_size_mb"] = fileSizeMB;
    }

    if (remoteVersion.empty() || downloadUrl.empty())
    {
        LL_WARNS("AutoUpdate") << "Update info missing version or download URL" << LL_ENDL;
        mCheckInProgress = false;
        return;
    }

    mUpdateInfo = updateData;
    std::string currentVersion = LLVersionInfo::instance().getVersion();

    LL_INFOS("AutoUpdate") << "Remote version: " << remoteVersion 
                           << " Current version: " << currentVersion << LL_ENDL;

    // Parse release body for minimum required build or version
    std::string releaseBody;
    if (jsonObj.contains("body") && jsonObj.at("body").is_string())
    {
        releaseBody = jsonObj.at("body").as_string().c_str();
    }

    S32 minRequiredBuild = 0;
    std::string minRequiredVersion;

    if (!releaseBody.empty())
    {
        // 1. Look for min_build: <number>
        // Supports: <!-- min_build: 82229 --> or min_build: 82229
        size_t buildPos = releaseBody.find("min_build:");
        if (buildPos != std::string::npos)
        {
            std::istringstream iss(releaseBody.substr(buildPos + 10));
            iss >> minRequiredBuild;
        }

        // 2. Look for min_version: <version_str>
        // Supports: <!-- min_version: 7.2.5.82229 --> or min_version: 7.2.5.82229
        size_t verPos = releaseBody.find("min_version:");
        if (verPos != std::string::npos)
        {
            std::string sub = releaseBody.substr(verPos + 12);
            size_t start = sub.find_first_not_of(" \t");
            if (start != std::string::npos)
            {
                sub = sub.substr(start);
                size_t end = sub.find_first_of(" \t\r\n->");
                if (end != std::string::npos)
                {
                    minRequiredVersion = sub.substr(0, end);
                }
                else
                {
                    minRequiredVersion = sub;
                }
            }
        }
    }

    S32 current_major, current_minor, current_patch, current_build;
    parseVersion(currentVersion, current_major, current_minor, current_patch, current_build);

    mUpdateRequired = false;
    if (minRequiredBuild > 0 && current_build < minRequiredBuild)
    {
        LL_INFOS("AutoUpdate") << "Current build (" << current_build 
                               << ") is below minimum required build (" << minRequiredBuild << ")" << LL_ENDL;
        mUpdateRequired = true;
    }
    else if (!minRequiredVersion.empty() && isNewerVersion(minRequiredVersion, currentVersion))
    {
        LL_INFOS("AutoUpdate") << "Current version (" << currentVersion 
                               << ") is below minimum required version (" << minRequiredVersion << ")" << LL_ENDL;
        mUpdateRequired = true;
    }
    else if ((releaseBody.find("[MANDATORY]") != std::string::npos || 
              releaseBody.find("[REQUIRED]") != std::string::npos) &&
             isNewerVersion(remoteVersion, currentVersion))
    {
        LL_INFOS("AutoUpdate") << "Release marked as mandatory/required in release notes" << LL_ENDL;
        mUpdateRequired = true;
    }

    if (mUpdateRequired)
    {
        mUpdateInfo["required"] = true;
    }

    // Check if user skipped this version (cannot skip if update is required, or if user explicitly clicked "Check for Updates Now")
    std::string skippedVersion = gSavedSettings.getString("FSSkippedUpdateVersion");
    if (remoteVersion == skippedVersion && !mUpdateRequired && !mIsManualCheck)
    {
        LL_INFOS("AutoUpdate") << "User has skipped version " << remoteVersion << LL_ENDL;
        mCheckInProgress = false;
        return;
    }

    // Compare versions or check if required
    if (mUpdateRequired || isNewerVersion(remoteVersion, currentVersion))
    {
        LL_INFOS("AutoUpdate") << "Update available: " << remoteVersion 
                               << (mUpdateRequired ? " [REQUIRED]" : " [OPTIONAL]") << LL_ENDL;
        mUpdateAvailable = true;

        if (!mUpdateRequired && !mIsManualCheck && gSavedSettings.getBOOL("FSNoUpdateReminders"))
        {
            LL_INFOS("AutoUpdate") << "Optional update available, but user suppressed update reminders" << LL_ENDL;
        }
        else if (!mUpdateRequired && !mIsManualCheck && !gSavedSettings.getBOOL("FSAutoUpdateCheck"))
        {
            LL_DEBUGS("AutoUpdate") << "Optional update available, but auto-update check disabled in preferences" << LL_ENDL;
        }
        else
        {
            showUpdateNotification();
        }
    }
    else
    {
        LL_INFOS("AutoUpdate") << "No update available" << LL_ENDL;
        mUpdateAvailable = false;
        if (mIsManualCheck)
        {
            showUpToDateNotification();
        }
    }
    
    mCheckInProgress = false;
}

bool LLAutoUpdateChecker::isNewerVersion(const std::string& remote_version, const std::string& current_version)
{
    S32 remote_major, remote_minor, remote_patch, remote_build;
    S32 current_major, current_minor, current_patch, current_build;

    parseVersion(remote_version, remote_major, remote_minor, remote_patch, remote_build);
    parseVersion(current_version, current_major, current_minor, current_patch, current_build);

    if (remote_major > current_major) return true;
    if (remote_major < current_major) return false;

    if (remote_minor > current_minor) return true;
    if (remote_minor < current_minor) return false;

    if (remote_patch > current_patch) return true;
    if (remote_patch < current_patch) return false;

    if (remote_build > current_build) return true;

    return false;
}

void LLAutoUpdateChecker::parseVersion(const std::string& version_str, S32& major, S32& minor, S32& patch, S32& build)
{
    major = minor = patch = build = 0;

    std::istringstream iss(version_str);
    char dot;
    
    iss >> major;
    if (iss.peek() == '.') iss >> dot;
    iss >> minor;
    if (iss.peek() == '.') iss >> dot;
    iss >> patch;
    if (iss.peek() == '.') iss >> dot;
    iss >> build;
}

void LLAutoUpdateChecker::showUpdateNotification()
{
    LLSD args;
    args["VERSION"] = mUpdateInfo["version"].asString();
    args["CURRENT_VERSION"] = LLVersionInfo::instance().getVersion();
    
    if (mUpdateInfo.has("file_size_mb"))
    {
#if LL_VELOPACK
        if (velopack_is_available())
        {
            args["SIZE"] = llformat("Full: %.1f MB (Differential patch: ~14 MB)", mUpdateInfo["file_size_mb"].asReal());
        }
        else
#endif
        {
            args["SIZE"] = llformat("%.1f MB", mUpdateInfo["file_size_mb"].asReal());
        }
    }
    else
    {
        args["SIZE"] = "N/A";
    }
    
    LLSD payload;
    payload["update_info"] = mUpdateInfo;

    if (mUpdateRequired)
    {
        LLNotificationsUtil::add("FSUpdateRequired", args, payload,
            [this](const LLSD& notification, const LLSD& response)
            {
                S32 option = LLNotificationsUtil::getSelectedOption(notification, response);
                
                if (option == 0) // Update Now
                {
#if LL_VELOPACK
                    if (velopack_is_available())
                    {
                        LL_INFOS("AutoUpdate") << "Starting Velopack download for required update" << LL_ENDL;
                        velopack_start_download(true);
                        return;
                    }
#endif
                    openDownloadPage();
                }
                // Both "Update Now" (if Velopack unavailable) and "Exit" quit the application
                LLAppViewer::instance()->forceQuit();
            });
    }
    else
    {
        LLNotificationsUtil::add("FSUpdateAvailable", args, payload,
            [this](const LLSD& notification, const LLSD& response)
            {
                S32 option = LLNotificationsUtil::getSelectedOption(notification, response);
                
                if (option == 0) // Download Now
                {
#if LL_VELOPACK
                    if (velopack_is_available())
                    {
                        LL_INFOS("AutoUpdate") << "Starting Velopack download for optional update" << LL_ENDL;
                        velopack_start_download(false);
                        return;
                    }
#endif
                    openDownloadPage();
                }
                else if (option == 1) // Remind Later
                {
                    // Do nothing, will check again next startup
                }
                else if (option == 2) // Skip This Version
                {
                    skipThisVersion();
                }
            });
    }
}

void LLAutoUpdateChecker::showUpToDateNotification()
{
    LLSD args;
    args["MESSAGE"] = "You are currently running the latest version of SoapStorm (" + LLVersionInfo::instance().getVersion() + ").";
    LLNotificationsUtil::add("GenericAlertOK", args);
}

void LLAutoUpdateChecker::openDownloadPage()
{
    if (!mUpdateInfo.has("download_url"))
    {
        LL_WARNS("AutoUpdate") << "No download URL available" << LL_ENDL;
        return;
    }

    std::string downloadUrl = mUpdateInfo["download_url"].asString();
    LL_INFOS("AutoUpdate") << "Opening download page: " << downloadUrl << LL_ENDL;

    if (gSavedSettings.getBOOL("DisableExternalBrowser"))
    {
        LL_WARNS("AutoUpdate") << "Cannot open update URL because DisableExternalBrowser is enabled." << LL_ENDL;
        return;
    }

    // Launch the OS default browser directly and synchronously (bypassing LLWeb::loadURLExternal's
    // confirmation dialog and SEE_MASK_ASYNCOK) so mandatory updates don't forceQuit() before the
    // browser opens.
    if (gViewerWindow && gViewerWindow->getWindow())
    {
        gViewerWindow->getWindow()->spawnWebBrowser(LLWeb::escapeURL(downloadUrl), false);
    }
    else
    {
        LL_WARNS("AutoUpdate") << "No viewer window available to open download URL." << LL_ENDL;
    }
}

void LLAutoUpdateChecker::skipThisVersion()
{
    if (mUpdateInfo.has("version"))
    {
        std::string version = mUpdateInfo["version"].asString();
        gSavedSettings.setString("FSSkippedUpdateVersion", version);
        LL_INFOS("AutoUpdate") << "Skipped version: " << version << LL_ENDL;
    }
}
