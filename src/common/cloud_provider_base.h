#pragma once
// Base class for OAuth2 cloud providers (Google Drive, OneDrive).
// Handles token refresh, API throttling, and authenticated redirects.

#include "cloud_provider.h"
#include "http_util.h"

#include <mutex>
#include <condition_variable>
#include <atomic>
#include <functional>
#include <limits>
#include <string>
#include <vector>
#include <cstdint>

// Global counter of HTTP 429/403 rate-limit hits, incremented in ApiRequest.
// Read/reset per batch in UploadBatch for throughput telemetry.
extern std::atomic<uint64_t> g_rateLimitHits;

// Max bytes in flight in UploadBatch (config.json "upload_inflight_mb", default
// 24 MB). Lower keeps each large blob above the request receive timeout.
extern std::atomic<uint64_t> g_uploadInFlightCapBytes;

struct TransportOptions {
    bool allowInsecureHttp = false;   // permit plaintext http:// (LAN MinIO/Garage)
    bool allowInsecureTls  = false;   // skip TLS cert verification (self-signed)
    std::string caCertPath;           // custom CA bundle for internal CAs
    // Least time, in ms, to wait for the reply to a request that sends a body
    // (an upload); 0 keeps the transport's default (10 s on Windows). pCloud
    // stores an upload before it answers and often takes longer than that.
    uint32_t uploadReplyTimeoutMs = 0;
};

class IHttpTransport {
public:
    virtual ~IHttpTransport() = default;

    // Initialize the transport (e.g., open WinHTTP session, call curl_global_init).
    // Called once during CloudProviderBase::Init.
    virtual bool Init() = 0;

    // Tear down the transport (e.g., close WinHTTP session).
    virtual void Shutdown() = 0;

    // Returns true if the transport is ready to make requests.
    virtual bool IsReady() const = 0;

    // Apply insecure-mode options. Default no-op keeps HTTPS-only, verified TLS.
    virtual void SetOptions(const TransportOptions&) {}

    // Execute an HTTPS request to host+path. Returns status code + body.
    // method: "GET", "POST", "PUT", "DELETE", "PATCH"
    virtual HttpUtil::HttpResp Request(const char* method, const char* host,
                                       const std::string& path,
                                       const std::string& body,
                                       const std::vector<std::string>& headers) = 0;

    // Execute an HTTPS request to an arbitrary full URL.
    // Used for CDN redirect targets and upload session URLs.
    virtual HttpUtil::HttpResp RequestUrl(const char* method, const std::string& fullUrl,
                                          const std::string& body,
                                          const std::vector<std::string>& headers) = 0;

    // Authenticated GET that handles 302 redirects by stripping the auth header
    // before following (required by OneDrive /content downloads where the CDN
    // rejects Bearer tokens). On 200: returns body directly. On 302: follows
    // Location without auth header.
    virtual HttpUtil::HttpResp AuthenticatedGetWithRedirect(const std::string& host,
                                                            const std::string& path,
                                                            const std::string& authHeader) = 0;
};

class ITokenStore {
public:
    virtual ~ITokenStore() = default;

    // Read token JSON from the given path. Returns empty string on failure.
    // Implementation handles decryption/keyring lookup internally.
    virtual std::string Read(const std::string& path) = 0;

    // Write token JSON to the given path. Returns true on success.
    // Implementation handles encryption/keyring storage internally.
    virtual bool Write(const std::string& path, const std::string& json) = 0;

    // Returns true if the token store uses encryption (DPAPI, keyring).
    // If false, tokens are stored as plaintext files (0600 perms on Linux).
    virtual bool IsEncryptionAvailable() const = 0;
};

std::unique_ptr<IHttpTransport> CreateHttpTransport(const char* logTag);
std::unique_ptr<ITokenStore> CreateTokenStore();

class CloudProviderBase : public ICloudProvider {
public:
    virtual ~CloudProviderBase() = default;

    // Callback invoked when token refresh fails permanently (refresh-token
    // rejected). Wired by the factory so this layer does not reverse-depend
    // on cloud_storage.
    using AuthFailureCallback = std::function<void(const std::string&)>;
    void SetAuthFailureCallback(AuthFailureCallback cb) {
        m_authFailureCb = std::move(cb);
    }

    // ICloudProvider shared implementations
    bool Init(const std::string& configPath) override;
    void Shutdown() override;
    bool IsAuthenticated() const override;
    uint64_t PacingDelayMs(int calls) const override;

    // Utility

    // Sentinel returned in appId for account-only prefix paths like "{accountId}/".
    static constexpr uint32_t kNoAppId = (std::numeric_limits<uint32_t>::max)();

    // Parse "{accountId}/{appId}/rest/of/path" into components.
    static bool ParsePath(const std::string& path,
                          uint32_t& accountId, uint32_t& appId,
                          std::string& relFilename);

protected:
    // Subclass must implement these

    virtual const char* LogTag() const = 0;
    virtual const char* ProviderTag() const = 0;
    virtual const char* TokenEndpointHost() const = 0;
    virtual const char* TokenEndpointPath() const = 0;
    virtual std::string BuildRefreshBody(const std::string& refreshToken) const = 0;
    virtual const char* AuthFailureName() const = 0;
    virtual const char* ApiHost() const = 0;
    virtual bool IsRateLimited(int status, const std::string& body) const = 0;

    // False for a provider whose OAuth access token never expires and comes
    // with no refresh token (pCloud). Its token file then needs only an
    // access_token, which is never refreshed.
    virtual bool TokensExpire() const { return true; }
    // The token file's full JSON, after LoadTokens read it, for fields of the
    // provider's own (pCloud: the API host of the account's region).
    virtual void OnTokensLoaded(const std::string& /*tokenJson*/) {}

    // Shared state

    struct Tokens {
        std::string access;
        std::string refresh;
        int64_t expiresAt = 0;
    };

    Tokens m_tok;
    std::string m_tokenPath;
    mutable std::mutex m_mtx;
    std::condition_variable m_refreshCv;
    bool m_refreshing = false;
    int64_t m_lastRefreshFailTime = 0;
    static constexpr int64_t REFRESH_BACKOFF_SECS = 30;
    std::atomic<uint64_t> m_lastApiCallTick{0};
    std::atomic<uint64_t> m_cooldownUntilTick{0};
    std::atomic<uint32_t> m_cooldownMs{0};
    static constexpr uint32_t kMinCooldownMs = 1000;
    static constexpr uint32_t kMaxCooldownMs = 30000;
    std::atomic<uint64_t> m_probeClaimedTick{0};
    static constexpr uint64_t kProbeTimeoutMs = 20000;
    std::atomic<uint32_t> m_spacingMs{kMinSpacingMs};
    static constexpr uint32_t kMinSpacingMs = 100;
    std::atomic<uint32_t> m_minSpacingMs{kMinSpacingMs};
    void SetMinSpacing(uint32_t ms) {
        m_minSpacingMs.store(ms, std::memory_order_release);
        m_spacingMs.store(ms, std::memory_order_release);
    }
    virtual bool ThrottleQuery(const std::string& /*method*/, const std::string& /*path*/) {
        return true;
    }
    virtual void OnQuotaRejected() {}
    virtual void OnRequestAccepted() {}
    static constexpr uint32_t kMaxSpacingMs = 10000;
    std::mutex m_acceptedMutex;
    uint64_t m_acceptedTicks[128] = {};
    size_t m_acceptedNext = 0;
    uint32_t AcceptedInLastMinute(uint64_t now);
    std::atomic<int> m_urgentWaiters{0};
    std::atomic<int> m_normalWaiters{0};
    std::atomic<int> m_criticalWaiters{0};
    bool m_initialized = false;
    AuthFailureCallback m_authFailureCb;

    std::unique_ptr<IHttpTransport> m_transport;
    std::unique_ptr<ITokenStore> m_tokenStore;

    // Shared methods

    bool ThrottleApiCall();
    void NoteRateLimited(uint32_t minPauseMs = 0);
    static bool IsPerMinuteQuota(const std::string& body);
    static constexpr uint32_t kPerMinuteQuotaPauseMs = 60000;
    void NoteRequestSucceeded();
    bool LoadTokens();
    bool SaveTokens();
    bool TokenValid() const;
    std::string GetAccessToken();

    // Authenticated API GET with retry on rate limit (3 attempts + final).
    HttpUtil::HttpResp ApiGet(const std::string& path);
    // Authenticated API request with retry on rate limit.
    HttpUtil::HttpResp ApiRequest(const char* method, const std::string& path,
                                  const std::string& body = {},
                                  const std::string& contentType = "application/json");

    // Convenience wrappers that delegate to transport
    HttpUtil::HttpResp Request(const char* method, const char* host,
                               const std::string& path,
                               const std::string& body = {},
                               const std::vector<std::string>& hdrs = {});

    HttpUtil::HttpResp RequestUrl(const char* method, const std::string& fullUrl,
                                  const std::string& body = {},
                                  const std::vector<std::string>& hdrs = {});

    HttpUtil::HttpResp AuthenticatedGetWithRedirect(const std::string& path);

private:
    bool InitSession(const std::string& tokenPath);
    bool RefreshAccessToken();
};
