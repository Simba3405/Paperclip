// paperclip/include/paperclip/net/http.h
// libcurl wrapper. Thread-safe for concurrent use after globalInit().
#pragma once
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace pc {

struct HttpResponse {
    long status = 0;
    std::string body;
    std::string error;                       // non-empty on transport failure
    bool ok() const { return error.empty() && status >= 200 && status < 300; }
};

struct HttpOptions {
    int timeoutSec = 120;
    int connectTimeoutSec = 15;
    bool followRedirects = true;
    std::map<std::string, std::string> headers;
    std::function<bool()> shouldCancel;
};

class Http {
public:
    static void globalInit();
    static void globalCleanup();

    static HttpResponse postJson(const std::string& url, const std::string& body,
                                 const std::vector<std::string>& headers,
                                 int timeoutSec = 180,
                                 const std::function<bool()>& shouldCancel = {});
    static HttpResponse request(const std::string& url, const std::string& postBody,
                                const HttpOptions& options);
    static HttpResponse get(const std::string& url, const std::vector<std::string>& headers,
                            int timeoutSec = 60);
};

}  // namespace pc
