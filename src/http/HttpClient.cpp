#include "HttpClient.h"
#include "Cache.h"
#include <random>
#include "../md5.h"
#include <kodi/AddonBase.h>

static const std::string USER_AGENT = std::string("Kodi/")
    + std::string(STR(KODI_VERSION)) + std::string(" pvr.zattoo/")
    + std::string(STR(ZATTOO_VERSION));

HttpClient::HttpClient(ParameterDB *parameterDB):
  m_parameterDB(parameterDB)
{
  kodi::Log(ADDON_LOG_INFO, "Using useragent: %s", USER_AGENT.c_str());

  m_uuid = m_parameterDB->Get("uuid");
  m_beakerSessionId = m_parameterDB->Get("beakerSessionId");
}

HttpClient::~HttpClient()
{

}

void HttpClient::ClearSession() {
  std::lock_guard<std::mutex> lock(m_sessionMutex);
  m_uuid = GetUUIDLocked();
  m_beakerSessionId = "";
  ++m_sessionGeneration;
}

std::string HttpClient::GetUUID()
{
  std::lock_guard<std::mutex> lock(m_sessionMutex);
  return GetUUIDLocked();
}

std::string HttpClient::GetUUIDLocked()
{
  if (!m_uuid.empty())
  {
    return m_uuid;
  }

  m_uuid = GenerateUUID();
  m_parameterDB->Set("uuid", m_uuid);
  return m_uuid;
}

std::string HttpClient::GenerateUUID()
{
    std::string tmp_s;
    static const char alphanum[] =
        "0123456789"
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz"
        "-";

    srand( (unsigned) time(NULL));

    for (int i = 0; i < 21; ++i)
    {
        tmp_s += alphanum[rand() % (sizeof(alphanum) - 1)];
    }

    return tmp_s;
}

std::string HttpClient::HttpGetCached(const std::string& url, time_t cacheDuration, int &statusCode)
{

  std::string content;
  std::string cacheKey = md5(url);
  statusCode = 200;
  if (!Cache::Read(cacheKey, content))
  {
    content = HttpGet(url, statusCode);
    if (!content.empty())
    {
      time_t validUntil;
      time(&validUntil);
      validUntil += cacheDuration;
      Cache::Write(cacheKey, content, validUntil);
    }
  }
  return content;
}

std::string HttpClient::HttpGet(const std::string& url, int &statusCode)
{
  return HttpRequest("GET", url, "", statusCode);
}

std::string HttpClient::HttpDelete(const std::string& url, int &statusCode)
{
  return HttpRequest("DELETE", url, "", statusCode);
}

std::string HttpClient::HttpPost(const std::string& url, const std::string& postData, int &statusCode)
{
  return HttpRequest("POST", url, postData, statusCode);
}

std::string HttpClient::HttpRequest(const std::string& action, const std::string& url, const std::string& postData, int &statusCode)
{
  Curl curl;

  curl.AddOption("acceptencoding", "gzip,deflate");

  std::string cookie = "";
  uint64_t sessionGeneration;
  {
    std::lock_guard<std::mutex> lock(m_sessionMutex);
    sessionGeneration = m_sessionGeneration;

    if (!m_beakerSessionId.empty())
    {
      cookie += "beaker.session.id=" + m_beakerSessionId + "; ";
    }

    if (!m_uuid.empty())
    {
      cookie += "uuid=" + m_uuid + "; ";
    }
  }

  if (!cookie.empty()) {
    curl.AddOption("Cookie", cookie);
  }

  curl.AddHeader("User-Agent", USER_AGENT);

  std::string content = HttpRequestToCurl(curl, action, url, postData, statusCode);

  if (statusCode >= 400 || statusCode < 200) {
    kodi::Log(ADDON_LOG_ERROR, "Open URL failed with %i.", statusCode);
    bool sessionChanged;
    {
      std::lock_guard<std::mutex> lock(m_sessionMutex);
      sessionChanged = sessionGeneration != m_sessionGeneration;
    }
    // A late error for a request sent with an old session must not reset the
    // session that has been established in the meantime.
    if (m_statusCodeHandler != nullptr && !sessionChanged) {
      m_statusCodeHandler->ErrorStatusCode(statusCode);
    }
    return "";
  }
  std::string sessionId = curl.GetCookie("beaker.session.id");
  if (!sessionId.empty())
  {
    std::lock_guard<std::mutex> lock(m_sessionMutex);
    // Don't let a response to a request with an old session overwrite the
    // current session id.
    if (sessionGeneration == m_sessionGeneration && m_beakerSessionId != sessionId)
    {
      kodi::Log(ADDON_LOG_DEBUG, "Got new beaker.session.id: %s..",
          sessionId.substr(0, 5).c_str());
      m_beakerSessionId = sessionId;
      m_parameterDB->Set("beakerSessionId", sessionId);
    }
  }

  return content;
}

std::string HttpClient::HttpRequestToCurl(Curl &curl, const std::string& action,
    const std::string& url, const std::string& postData, int &statusCode)
{
  kodi::Log(ADDON_LOG_DEBUG, "Http-Request: %s %s.", action.c_str(), url.c_str());
  std::string content;
  if (action == "POST")
  {
    content = curl.Post(url, postData, statusCode);
  }
  else if (action == "DELETE")
  {
    content = curl.Delete(url, statusCode);
  }
  else
  {
    content = curl.Get(url, statusCode);
  }
  return content;

}
