#include "Session.h"
#include <kodi/AddonBase.h>
#include <kodi/General.h>
#include "ZatData.h"
#include "nlohmann/json.hpp"

using json = nlohmann::json;

Session::Session(HttpClient* httpClient, ZatData* zatData, CSettings* settings, ParameterDB *parameterDB):
  m_httpClient(httpClient),
  m_zatData(zatData),
  m_settings(settings),
  m_parameterDB(parameterDB)
{
  SetProviderUrl();
}

Session::~Session()
{
  Stop();
}

void Session::Stop()
{
  m_running = false;
  if (m_thread.joinable())
    m_thread.join();
}

ADDON_STATUS Session::Start()
{
  if (!m_settings->VerifySettings()) {
    return ADDON_STATUS_NEED_SETTINGS;
  }

  m_running = true;
  m_thread = std::thread([&] { LoginThread(); });
  return ADDON_STATUS_OK;
}

void Session::LoginThread() {
  while (m_running) {

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    if (!m_running) {
      return;
    }

    if (m_isConnected) {
      continue;
    }

    if (m_nextLoginAttempt > std::time(0)) {
      continue;
    }

    {
      // Wait for a Reset() triggered by a 403 on another thread to complete
      std::lock_guard<std::mutex> lock(m_resetMutex);
    }

    m_zatData->UpdateConnectionState("Zattoo Connecting", PVR_CONNECTION_STATE_CONNECTING, "");

    std::string username = m_settings->GetZatUsername();
    std::string password = m_settings->GetZatPassword();

    kodi::Log(ADDON_LOG_DEBUG, "Login Zattoo");
    if (Login(username, password))
    {
      // Don't (re)build the EPG provider if we are shutting down
      if (!m_running) {
        return;
      }
      if (!m_zatData->SessionInitialized()) {
        m_nextLoginAttempt = std::time(0) + 60;
        continue;
      }
      m_isConnected = true;
      m_loginFailureNotified = false;
      kodi::Log(ADDON_LOG_DEBUG, "Login done");
      m_zatData->UpdateConnectionState("Zattoo connection established", PVR_CONNECTION_STATE_CONNECTED, "");
      kodi::QueueNotification(QUEUE_INFO, "", kodi::addon::GetLocalizedString(30202));
    }
    else
    {
      // Login() has set m_nextLoginAttempt according to the kind of failure
      kodi::Log(ADDON_LOG_ERROR, "Login failed. Next attempt in %lds.",
          static_cast<long>(m_nextLoginAttempt - std::time(0)));
      // Notify once per series of failures, not on every retry
      if (!m_loginFailureNotified) {
        m_loginFailureNotified = true;
        kodi::QueueNotification(QUEUE_ERROR, "", kodi::addon::GetLocalizedString(30201));
      }
    }
  }
}

bool Session::Login(std::string u, std::string p)
{

  if (!LoadAppId())
  {
    Reset();
    m_zatData->UpdateConnectionState("Failed to get appId", PVR_CONNECTION_STATE_SERVER_UNREACHABLE, kodi::addon::GetLocalizedString(30203));
    m_nextLoginAttempt = std::time(0) + 60;
    return false;
  }

  SendHello();

  int statusCode;
  std::string jsonString = m_httpClient->HttpGet(GetProviderUrl() + "/zapi/v3/session", statusCode);

  if (statusCode != 200)
  {
    Reset();
    m_zatData->UpdateConnectionState("Not reachable", PVR_CONNECTION_STATE_SERVER_UNREACHABLE, kodi::addon::GetLocalizedString(30203));
    m_nextLoginAttempt = std::time(0) + 60;
    return false;
  }

  json doc;
  doc = json::parse(jsonString, nullptr, false);
  if (doc.is_discarded() || !doc["active"].get<bool>())
  {
    kodi::Log(ADDON_LOG_ERROR, "Initialize session failed.");
    m_nextLoginAttempt = std::time(0) + 300;
    return false;
  }

  if (doc["account"].is_null())
  {
     kodi::Log(ADDON_LOG_DEBUG, "Need to login.");
     m_httpClient->ClearSession();

     kodi::Log(ADDON_LOG_DEBUG, "Try to login.");

     std::ostringstream dataStream;
     dataStream << "login=" << Utils::UrlEncode(m_settings->GetZatUsername()) << "&password="
         << Utils::UrlEncode(m_settings->GetZatPassword()) << "&format=json&remember=true";
     int statusCode;
     std::string jsonString = m_httpClient->HttpPost(GetProviderUrl() + "/zapi/v3/account/login", dataStream.str(), statusCode);
     doc = json::parse(jsonString, nullptr, false);

     if (doc.is_discarded() || !doc["active"].get<bool>())
     {
       // A 4xx or an inactive session means the server rejected the login
       // (e.g. wrong credentials): don't retry too often. Anything else
       // (network error, aborted request, 5xx) is likely transient.
       bool rejected = (statusCode >= 400 && statusCode < 500) || !doc.is_discarded();
       kodi::Log(ADDON_LOG_ERROR, "Login failed (status %i).", statusCode);
       m_nextLoginAttempt = std::time(0) + (rejected ? 3600 : 60);
       Reset();
       return false;
     }
     else
     {
       kodi::Log(ADDON_LOG_DEBUG, "Login was successful.");
     }
  }

  const json& account = doc["account"];
  const json& nonlive = doc["nonlive"];

  std::string countryCode = Utils::JsonStringOrEmpty(doc, "current_country");
  std::string serviceRegionCountry = Utils::JsonStringOrEmpty(account, "service_country");
  std::string powerHash = Utils::JsonStringOrEmpty(doc, "power_guide_hash");
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_countryCode = countryCode;
    m_serviceRegionCountry = serviceRegionCountry;
    m_powerHash = powerHash;
  }
  m_recallEnabled = Utils::JsonStringOrEmpty(nonlive, "replay_availability") == "available";
  m_recordingEnabled = Utils::JsonBoolOrFalse(nonlive, "recording_number_limit");
  kodi::Log(ADDON_LOG_INFO, "Current country code: %s", countryCode.c_str());
  kodi::Log(ADDON_LOG_INFO, "Service region country: %s",
      serviceRegionCountry.c_str());
  kodi::Log(ADDON_LOG_INFO, "Recall are %s",
      m_recallEnabled ? "enabled" : "disabled");
  kodi::Log(ADDON_LOG_INFO, "Recordings are %s",
      m_recordingEnabled ? "enabled" : "disabled");

  return true;
}

bool Session::LoadAppId()
{
  if (!GetAppToken().empty()) {
    return true;
  }

  if (!LoadAppTokenFromTokenJson("token.json")) {
    int statusCode;
    std::string html = m_httpClient->HttpGet(GetProviderUrl() + "/login", statusCode);

    if (!LoadAppTokenFromHtml(html)) {
      if (!LoadAppTokenFromJson(html)) {
        std::string appToken = m_parameterDB->Get("appToken");
        SetAppToken(appToken);
        return !appToken.empty();
      }
    }
  }
  m_parameterDB->Set("appToken", GetAppToken());
  return true;
}

bool Session::LoadAppTokenFromTokenJson(std::string tokenJsonPath) {
  int statusCode;
  std::string jsonString = m_httpClient->HttpGet(GetProviderUrl() + "/" + tokenJsonPath, statusCode);

  json doc;
  doc = json::parse(jsonString, nullptr, false);
  if (doc.is_discarded() || !doc["success"].get<bool>())
  {
    kodi::Log(ADDON_LOG_DEBUG, "Failed to load json from %s", tokenJsonPath.c_str());
    return false;
  }

  SetAppToken(doc["session_token"].get<std::string>());
  return true;
}

bool Session::LoadAppTokenFromHtml(std::string html) {
  size_t basePos = html.find("window.appToken = '") + 19;
  if (basePos > 19)
  {
    size_t endPos = html.find("'", basePos);
    SetAppToken(html.substr(basePos, endPos - basePos));
    return true;
  }
  return false;
}

bool Session::LoadAppTokenFromJson(std::string html) {
  size_t basePos = html.find("src=\"/app-") + 5;
  if (basePos < 6) {
    kodi::Log(ADDON_LOG_ERROR, "Unable to find app-*.js");
    return false;
  }
  size_t endPos = html.find("\"", basePos);
  std::string appJsPath = html.substr(basePos, endPos - basePos);
  int statusCode;
  std::string content = m_httpClient->HttpGet(GetProviderUrl() + appJsPath, statusCode);

  basePos = content.find("\"token-") + 1;
  if (basePos < 6) {
    kodi::Log(ADDON_LOG_ERROR, "Unable to find token-*.json in %s", appJsPath.c_str());
    return false;
  }
  endPos = content.find("\"", basePos);
  std::string tokenJsonPath = content.substr(basePos, endPos - basePos);
  return LoadAppTokenFromTokenJson(tokenJsonPath);
}

bool Session::SendHello()
{
  std::string uuid = m_httpClient->GetUUID();
  kodi::Log(ADDON_LOG_DEBUG, "Send hello.");
  std::ostringstream dataStream;
  dataStream << "lang=en&";
  if (m_settings->GetSmartTV()) {
    dataStream << "app_version=2.2409.1&"
        << "app_tid=01054a65-1f0d-4a00-a441-44c2ec5fa357&"
        << "device_type=android_bigscreen 30/zattoo_2.2409.1/NVIDIA/SHIELD Android TV/mdarcy/1920x1080";
  } else {
    dataStream << "app_version=3.2038.0&client_app_token=" << GetAppToken();
  }
  dataStream << "&uuid=" << uuid << "&format=json";
  int statusCode;
  std::string jsonString = m_httpClient->HttpPost(GetProviderUrl() + "/zapi/v3/session/hello", dataStream.str(), statusCode);

  json doc;
  doc = json::parse(jsonString, nullptr, false);
  if (!doc.is_discarded() && doc["active"].get<bool>())
  {
    kodi::Log(ADDON_LOG_DEBUG, "Hello was successful.");
    return true;
  }
  else
  {
    kodi::Log(ADDON_LOG_INFO, "Hello failed.");
    return false;
  }
}

void Session::Reset()
{
  std::lock_guard<std::mutex> lock(m_resetMutex);
  SetProviderUrl();
  m_isConnected = false;
  m_httpClient->ClearSession();
  SetAppToken("");
  m_parameterDB->Set("appToken", "");
  m_zatData->UpdateConnectionState("Zattoo session expired", PVR_CONNECTION_STATE_CONNECTING, "");
}

void Session::ErrorStatusCode (int statusCode) {
  if (statusCode != 403)
  {
    return;
  }
  // Only the first thread that sees the 403 of a connected session resets
  // it. Further 403s, and 403s while the login thread is (re)connecting,
  // are ignored. The login thread handles its own failures.
  bool wasConnected = true;
  if (!m_isConnected.compare_exchange_strong(wasConnected, false))
  {
    return;
  }
  kodi::Log(ADDON_LOG_ERROR, "Got 403. Try to re-init session.");
  Reset();
}

void Session::SetAppToken(const std::string& appToken)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_appToken = appToken;
}

void Session::SetProviderUrl() {
  std::string providerUrl;
  switch (m_settings->GetProvider())
    {
    case 1:
      providerUrl = "https://www.netplus.tv";
      break;
    case 2:
      providerUrl = "https://mobiltv.quickline.com";
      break;
    case 3:
      providerUrl = "https://tvplus.m-net.de";
      break;
    case 4:
      providerUrl = "https://player.waly.tv";
      break;
    case 5:
      providerUrl = "https://www.meinewelt.cc";
      break;
    case 6:
      providerUrl = "https://www.bbv-tv.net";
      break;
    case 7:
      providerUrl = "https://www.vtxtv.ch";
      break;
    case 8:
      providerUrl = "https://www.myvisiontv.ch";
      break;
    case 9:
      providerUrl = "https://iptv.glattvision.ch";
      break;
    case 10:
      providerUrl = "https://www.saktv.ch";
      break;
    case 11:
      providerUrl = "https://nettv.netcologne.de";
      break;
    case 12:
      providerUrl = "https://tvonline.ewe.de";
      break;
    case 13:
      providerUrl = "https://www.quantum-tv.com";
      break;
    case 14:
      providerUrl = "https://tv.salt.ch";
      break;
    case 15:
      providerUrl = "https://tvonline.swb-gruppe.de";
      break;
    case 16:
      providerUrl = "https://www.1und1.tv";
      break;
    case 17:
      providerUrl = "https://tv.galaxus.ch";
      break;
    default:
      providerUrl = "https://zattoo.com";
    }
  std::lock_guard<std::mutex> lock(m_mutex);
  m_providerUrl = providerUrl;
}
