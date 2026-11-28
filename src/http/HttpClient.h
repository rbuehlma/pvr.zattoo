#ifndef SRC_HTTP_HTTPCLIENT_H_
#define SRC_HTTP_HTTPCLIENT_H_

#include "Curl.h"
#include "../sql/ParameterDB.h"
#include "HttpStatusCodeHandler.h"

#include <cstdint>
#include <mutex>

class HttpClient
{
public:
  HttpClient(ParameterDB *parameterDB);
  ~HttpClient();
  std::string HttpGetCached(const std::string& url, time_t cacheDuration, int &statusCode);
  std::string HttpGet(const std::string& url, int &statusCode);
  std::string HttpDelete(const std::string& url, int &statusCode);
  std::string HttpPost(const std::string& url, const std::string& postData, int &statusCode);
  void ClearSession();
  std::string GetUUID();
   void SetStatusCodeHandler(HttpStatusCodeHandler* statusCodeHandler) {
    m_statusCodeHandler = statusCodeHandler;
  }
private:
  std::string HttpRequest(const std::string& action, const std::string& url, const std::string& postData, int &statusCode);
  std::string HttpRequestToCurl(Curl &curl, const std::string& action, const std::string& url, const std::string& postData, int &statusCode);
  std::string GenerateUUID();
  std::string GetUUIDLocked();
  // Guards m_beakerSessionId, m_uuid and m_sessionGeneration
  std::mutex m_sessionMutex;
  std::string m_beakerSessionId;
  std::string m_uuid;
  // Incremented by ClearSession(). Lets us ignore responses to requests that
  // were sent with a session that has been cleared in the meantime.
  uint64_t m_sessionGeneration = 0;
  ParameterDB *m_parameterDB;
  HttpStatusCodeHandler *m_statusCodeHandler = nullptr;
};

#endif /* SRC_HTTP_HTTPCLIENT_H_ */
