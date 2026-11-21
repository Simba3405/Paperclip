// paperclip/src/net/http.cpp
#include "paperclip/net/http.h"

#include <curl/curl.h>

#include <mutex>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"

namespace pc {

namespace {
std::once_flag g_curlOnce;

size_t writeCallback(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = (std::string*)userdata;
    size_t bytes = size * nmemb;
    if (out->size() < 64u * 1024u * 1024u) out->append((const char*)ptr, bytes);
    return bytes;
}

struct curl_slist* buildHeaders(const std::vector<std::string>& headers) {
    struct curl_slist* list = nullptr;
    for (auto& h : headers) list = curl_slist_append(list, h.c_str());
    return list;
}
}  // namespace

void Http::globalInit() {
    std::call_once(g_curlOnce, []() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    });
}

void Http::globalCleanup() {
    // Intentionally a no-op: the process exits right after and tearing curl down
    // races with in-flight worker threads.
}

HttpResponse Http::request(const std::string& url, const std::string& postBody,
                           const HttpOptions& options) {
    HttpResponse result;
    globalInit();
    CURL* curl = curl_easy_init();
    if (!curl) {
        result.error = "curl_easy_init_failed";
        return result;
    }
    std::vector<std::string> headers;
    headers.reserve(options.headers.size());
    for (auto& kv : options.headers) headers.push_back(kv.first + ": " + kv.second);
    struct curl_slist* hdr = buildHeaders(headers);

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &result.body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)options.timeoutSec);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, (long)options.connectTimeoutSec);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, options.followRedirects ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");  // enable gzip
    if (postBody.empty()) {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    } else {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, postBody.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)postBody.size());
    }
    if (options.shouldCancel) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &options);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                         +[](void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                             try {
                                 return static_cast<const HttpOptions*>(data)->shouldCancel() ? 1 : 0;
                             } catch (...) {
                                 return 1;
                             }
                         });
    }
    CURLcode rc = options.shouldCancel && options.shouldCancel()
                      ? CURLE_ABORTED_BY_CALLBACK : curl_easy_perform(curl);
    if (rc != CURLE_OK) result.error = curl_easy_strerror(rc);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.status);
    curl_slist_free_all(hdr);
    curl_easy_cleanup(curl);
    return result;
}

HttpResponse Http::postJson(const std::string& url, const std::string& body,
                            const std::vector<std::string>& headers, int timeoutSec,
                            const std::function<bool()>& shouldCancel) {
    HttpOptions opts;
    opts.timeoutSec = timeoutSec;
    opts.shouldCancel = shouldCancel;
    opts.headers["Content-Type"] = "application/json";
    // headers arrive as "Name: value" strings; split them.
    for (auto& h : headers) {
        size_t pos = h.find(':');
        if (pos == std::string::npos) continue;
        opts.headers[trim(h.substr(0, pos))] = trim(h.substr(pos + 1));
    }
    return request(url, body, opts);
}

HttpResponse Http::get(const std::string& url, const std::vector<std::string>& headers,
                       int timeoutSec) {
    HttpOptions opts;
    opts.timeoutSec = timeoutSec;
    for (auto& h : headers) {
        size_t pos = h.find(':');
        if (pos == std::string::npos) continue;
        opts.headers[trim(h.substr(0, pos))] = trim(h.substr(pos + 1));
    }
    return request(url, "", opts);
}

}  // namespace pc
