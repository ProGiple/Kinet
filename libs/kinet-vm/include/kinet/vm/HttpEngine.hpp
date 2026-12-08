#pragma once

#if defined(__linux__)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <atomic>
#include <mutex>

namespace kinet::vm::http {

inline bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

inline std::string_view trimView(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

inline std::string toLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

struct HeaderSlice {
    std::string_view name;
    std::string_view value;
};

struct HttpRequestView {
    std::string_view method;
    std::string_view target;
    std::string_view path;
    std::string_view queryString;
    std::string_view version;
    std::vector<HeaderSlice> headers;
    std::string_view body;
    bool keepAlive = true;

    std::vector<std::pair<std::string_view, std::string_view>> pathParams;

    std::string_view getHeader(std::string_view key) const noexcept {
        for (const auto& h : headers) {
            if (iequals(h.name, key)) return h.value;
        }
        return {};
    }

    std::string_view getQuery(std::string_view key) const noexcept {
        std::string_view q = queryString;
        while (!q.empty()) {
            const size_t amp = q.find('&');
            std::string_view pair = (amp == std::string_view::npos) ? q : q.substr(0, amp);
            const size_t eq = pair.find('=');
            if (eq != std::string_view::npos) {
                if (pair.substr(0, eq) == key) return pair.substr(eq + 1);
            } else if (pair == key) {
                return {};
            }
            if (amp == std::string_view::npos) break;
            q.remove_prefix(amp + 1);
        }
        return {};
    }

    std::string_view getParam(std::string_view key) const noexcept {
        for (const auto& [k, v] : pathParams) {
            if (k == key) return v;
        }
        return {};
    }
};

struct HttpResponseData {
    int statusCode = 200;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    bool bodyExplicitlySet = false;

    void setHeader(std::string_view name, std::string_view value) {
        for (auto& [k, v] : headers) {
            if (iequals(k, name)) {
                v.assign(value);
                return;
            }
        }
        headers.emplace_back(std::string(name), std::string(value));
    }

    std::string_view getHeader(std::string_view name) const noexcept {
        for (const auto& [k, v] : headers) {
            if (iequals(k, name)) return v;
        }
        return {};
    }
};

enum class ParseStatus {
    Incomplete,
    Complete,
    Error
};

inline ParseStatus parseHttpRequest(std::string_view buf, HttpRequestView& out, size_t& consumedBytes) {
    const size_t hdrEnd = buf.find("\r\n\r\n");
    if (hdrEnd == std::string_view::npos) {
        if (buf.size() > 65536) return ParseStatus::Error;
        return ParseStatus::Incomplete;
    }

    const std::string_view head = buf.substr(0, hdrEnd);
    const size_t lineEnd = head.find("\r\n");
    const std::string_view reqLine = (lineEnd == std::string_view::npos) ? head : head.substr(0, lineEnd);

    const size_t sp1 = reqLine.find(' ');
    if (sp1 == std::string_view::npos) return ParseStatus::Error;
    const size_t sp2 = reqLine.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) return ParseStatus::Error;

    out.method = reqLine.substr(0, sp1);
    out.target = reqLine.substr(sp1 + 1, sp2 - (sp1 + 1));
    out.version = reqLine.substr(sp2 + 1);

    const size_t qPos = out.target.find('?');
    if (qPos == std::string_view::npos) {
        out.path = out.target;
        out.queryString = {};
    } else {
        out.path = out.target.substr(0, qPos);
        out.queryString = out.target.substr(qPos + 1);
    }

    out.headers.clear();
    out.pathParams.clear();
    size_t contentLength = 0;
    out.keepAlive = (out.version != "HTTP/1.0");

    if (lineEnd != std::string_view::npos) {
        size_t pos = lineEnd + 2;
        while (pos < head.size()) {
            const size_t next = head.find("\r\n", pos);
            const std::string_view line = (next == std::string_view::npos)
                ? head.substr(pos)
                : head.substr(pos, next - pos);
            const size_t colon = line.find(':');
            if (colon != std::string_view::npos) {
                const std::string_view name = trimView(line.substr(0, colon));
                const std::string_view val = trimView(line.substr(colon + 1));
                out.headers.push_back(HeaderSlice{name, val});
                if (iequals(name, "Content-Length")) {
                    size_t len = 0;
                    auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), len);
                    if (ec != std::errc{}) return ParseStatus::Error;
                    contentLength = len;
                } else if (iequals(name, "Connection")) {
                    if (iequals(val, "close")) out.keepAlive = false;
                    else if (iequals(val, "keep-alive")) out.keepAlive = true;
                }
            }
            if (next == std::string_view::npos) break;
            pos = next + 2;
        }
    }

    constexpr size_t kMaxHttpBodyBytes = 16u * 1024u * 1024u;
    const size_t bodyStart = hdrEnd + 4;
    if (contentLength > kMaxHttpBodyBytes || contentLength > (std::numeric_limits<size_t>::max)() - bodyStart) {
        return ParseStatus::Error;
    }
    if (buf.size() < bodyStart + contentLength) {
        return ParseStatus::Incomplete;
    }

    out.body = buf.substr(bodyStart, contentLength);
    consumedBytes = bodyStart + contentLength;
    return ParseStatus::Complete;
}

inline ParseStatus parseHttpResponse(std::string_view buf,
                                     bool eofReached,
                                     int& outStatus,
                                     std::vector<std::pair<std::string, std::string>>& outHeaders,
                                     std::string& outBody,
                                     bool& outKeepAlive) {
    const size_t hdrEnd = buf.find("\r\n\r\n");
    if (hdrEnd == std::string_view::npos) {
        if (buf.size() > 65536) return ParseStatus::Error;
        return eofReached ? ParseStatus::Error : ParseStatus::Incomplete;
    }

    const std::string_view head = buf.substr(0, hdrEnd);
    const size_t lineEnd = head.find("\r\n");
    const std::string_view statusLine = (lineEnd == std::string_view::npos) ? head : head.substr(0, lineEnd);

    const size_t sp1 = statusLine.find(' ');
    if (sp1 == std::string_view::npos) return ParseStatus::Error;
    size_t codeStart = sp1 + 1;
    while (codeStart < statusLine.size() && statusLine[codeStart] == ' ') ++codeStart;
    size_t codeEnd = codeStart;
    while (codeEnd < statusLine.size() && std::isdigit(static_cast<unsigned char>(statusLine[codeEnd]))) ++codeEnd;
    if (codeEnd == codeStart) return ParseStatus::Error;

    int code = 0;
    auto [ptr, ec] = std::from_chars(statusLine.data() + codeStart, statusLine.data() + codeEnd, code);
    if (ec != std::errc{}) return ParseStatus::Error;

    bool hasContentLength = false;
    bool isChunked = false;
    size_t contentLength = 0;
    bool keepAlive = (statusLine.substr(0, sp1) != "HTTP/1.0");
    outHeaders.clear();

    if (lineEnd != std::string_view::npos) {
        size_t pos = lineEnd + 2;
        while (pos < head.size()) {
            const size_t next = head.find("\r\n", pos);
            const std::string_view line = (next == std::string_view::npos)
                ? head.substr(pos)
                : head.substr(pos, next - pos);
            const size_t colon = line.find(':');
            if (colon != std::string_view::npos) {
                const std::string_view name = trimView(line.substr(0, colon));
                const std::string_view val = trimView(line.substr(colon + 1));
                outHeaders.emplace_back(std::string(name), std::string(val));
                if (iequals(name, "Content-Length")) {
                    size_t len = 0;
                    auto [p2, ec2] = std::from_chars(val.data(), val.data() + val.size(), len);
                    if (ec2 != std::errc{}) return ParseStatus::Error;
                    hasContentLength = true;
                    contentLength = len;
                } else if (iequals(name, "Transfer-Encoding")) {
                    if (val.find("chunked") != std::string_view::npos ||
                        val.find("CHUNKED") != std::string_view::npos) {
                        isChunked = true;
                    }
                } else if (iequals(name, "Connection")) {
                    if (iequals(val, "close")) keepAlive = false;
                    else if (iequals(val, "keep-alive")) keepAlive = true;
                }
            }
            if (next == std::string_view::npos) break;
            pos = next + 2;
        }
    }

    constexpr size_t kMaxHttpBodyBytes = 16u * 1024u * 1024u;
    const size_t bodyStart = hdrEnd + 4;
    if (isChunked) {
        std::string decoded;
        size_t cur = bodyStart;
        while (true) {
            const size_t crlf = buf.find("\r\n", cur);
            if (crlf == std::string_view::npos) return eofReached ? ParseStatus::Error : ParseStatus::Incomplete;
            std::string_view szStr = buf.substr(cur, crlf - cur);
            const size_t semi = szStr.find(';');
            if (semi != std::string_view::npos) szStr = szStr.substr(0, semi);
            size_t chunkSz = 0;
            auto [p3, ec3] = std::from_chars(szStr.data(), szStr.data() + szStr.size(), chunkSz, 16);
            if (ec3 != std::errc{} || chunkSz > kMaxHttpBodyBytes || decoded.size() + chunkSz > kMaxHttpBodyBytes) {
                return ParseStatus::Error;
            }
            cur = crlf + 2;
            if (chunkSz == 0) {
                if (buf.size() < cur + 2) return eofReached ? ParseStatus::Error : ParseStatus::Incomplete;
                break;
            }
            if (chunkSz > (std::numeric_limits<size_t>::max)() - cur - 2) return ParseStatus::Error;
            if (buf.size() < cur + chunkSz + 2) return eofReached ? ParseStatus::Error : ParseStatus::Incomplete;
            decoded.append(buf.substr(cur, chunkSz));
            cur += chunkSz + 2;
        }
        outBody = std::move(decoded);
    } else if (hasContentLength) {
        if (contentLength > kMaxHttpBodyBytes || contentLength > (std::numeric_limits<size_t>::max)() - bodyStart) {
            return ParseStatus::Error;
        }
        if (buf.size() < bodyStart + contentLength) {
            return eofReached ? ParseStatus::Error : ParseStatus::Incomplete;
        }
        outBody.assign(buf.substr(bodyStart, contentLength));
    } else {
        if (!eofReached && keepAlive) {
            return ParseStatus::Incomplete;
        }
        if (!eofReached) return ParseStatus::Incomplete;
        outBody.assign(buf.substr(bodyStart));
        keepAlive = false;
    }

    outStatus = code;
    outKeepAlive = keepAlive;
    return ParseStatus::Complete;
}

inline const char* statusReasonPhrase(int code) noexcept {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 500: return "Internal Server Error";
        default: return "OK";
    }
}

inline std::string serializeHttpResponse(const HttpResponseData& resp, bool keepAlive) {
    std::string out;
    out.reserve(128 + resp.body.size());
    out += "HTTP/1.1 ";
    out += std::to_string(resp.statusCode);
    out += ' ';
    out += statusReasonPhrase(resp.statusCode);
    out += "\r\n";

    bool hasContentType = false;
    bool hasContentLength = false;
    bool hasConnection = false;

    auto stripCrlf = [](std::string_view s) {
        std::string clean;
        clean.reserve(s.size());
        for (const char ch : s) {
            if (ch != '\r' && ch != '\n') clean.push_back(ch);
        }
        return clean;
    };

    for (const auto& [k, v] : resp.headers) {
        if (iequals(k, "Content-Type")) hasContentType = true;
        else if (iequals(k, "Content-Length")) hasContentLength = true;
        else if (iequals(k, "Connection")) hasConnection = true;
        out += stripCrlf(k);
        out += ": ";
        out += stripCrlf(v);
        out += "\r\n";
    }

    if (!hasContentType) {
        out += "Content-Type: text/plain; charset=utf-8\r\n";
    }
    if (!hasContentLength) {
        out += "Content-Length: ";
        out += std::to_string(resp.body.size());
        out += "\r\n";
    }
    if (!hasConnection) {
        out += keepAlive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    }
    out += "\r\n";
    out += resp.body;
    return out;
}

inline bool matchRoutePattern(std::string_view pattern,
                              std::string_view path,
                              std::vector<std::pair<std::string_view, std::string_view>>& outParams) {
    outParams.clear();
    if (pattern == path) return true;

    auto nextSeg = [](std::string_view& sv) -> std::string_view {
        while (!sv.empty() && sv.front() == '/') sv.remove_prefix(1);
        if (sv.empty()) return {};
        const size_t slash = sv.find('/');
        if (slash == std::string_view::npos) {
            std::string_view seg = sv;
            sv = {};
            return seg;
        }
        std::string_view seg = sv.substr(0, slash);
        sv.remove_prefix(slash + 1);
        return seg;
    };

    std::string_view p = pattern;
    std::string_view u = path;
    while (true) {
        std::string_view pSeg = nextSeg(p);
        std::string_view uSeg = nextSeg(u);
        if (pSeg.empty() && uSeg.empty()) return true;
        if (pSeg.empty() || uSeg.empty()) {
            outParams.clear();
            return false;
        }
        if (pSeg.size() > 1 && pSeg.front() == ':') {
            outParams.emplace_back(pSeg.substr(1), uSeg);
        } else if (pSeg.size() > 2 && pSeg.front() == '{' && pSeg.back() == '}') {
            outParams.emplace_back(pSeg.substr(1, pSeg.size() - 2), uSeg);
        } else if (pSeg != uSeg) {
            outParams.clear();
            return false;
        }
    }
}

struct ParsedUrl {
    std::string host;
    std::string port;
    std::string target;
};

inline bool parseHttpUrl(std::string_view url, ParsedUrl& out, std::string& outErr) {
    constexpr std::string_view kHttp = "http://";
    if (url.size() <= kHttp.size() || !iequals(url.substr(0, kHttp.size()), kHttp)) {
        outErr = "Unsupported URL scheme (expected http://): " + std::string(url);
        return false;
    }
    std::string_view rest = url.substr(kHttp.size());
    const size_t slash = rest.find('/');
    const std::string_view authority = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
    out.target = (slash == std::string_view::npos) ? "/" : std::string(rest.substr(slash));

    if (authority.empty()) {
        outErr = "Empty host in URL: " + std::string(url);
        return false;
    }
    const size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
        out.host = std::string(authority.substr(0, colon));
        out.port = std::string(authority.substr(colon + 1));
    } else {
        out.host = std::string(authority);
        out.port = "80";
    }
    if (out.host.empty() || out.port.empty()) {
        outErr = "Invalid authority in URL: " + std::string(url);
        return false;
    }
    return true;
}

class HttpClientState {
public:
    explicit HttpClientState(int timeoutMs = 5000) : timeoutMs_(timeoutMs > 0 ? timeoutMs : 5000) {}

    ~HttpClientState() { closeAll(); }

    HttpClientState(const HttpClientState&) = delete;
    HttpClientState& operator=(const HttpClientState&) = delete;

    void closeAll() {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& [key, fd] : pool_) {
            if (fd >= 0) ::close(fd);
        }
        pool_.clear();
    }

    bool performRequest(std::string_view method,
                        std::string_view url,
                        std::string_view body,
                        std::string_view contentType,
                        HttpResponseData& outResp,
                        std::string& outErr) {
        ParsedUrl parsed;
        if (!parseHttpUrl(url, parsed, outErr)) return false;
        auto hasCrlf = [](std::string_view sv) {
            return sv.find('\r') != std::string_view::npos || sv.find('\n') != std::string_view::npos;
        };
        if (hasCrlf(method) || hasCrlf(parsed.target) || hasCrlf(parsed.host) || hasCrlf(contentType)) {
            outErr = "Invalid CRLF characters in HTTP request";
            return false;
        }

        std::string reqBuf;
        reqBuf.reserve(160 + body.size());
        reqBuf.append(method);
        reqBuf.push_back(' ');
        reqBuf.append(parsed.target);
        reqBuf.append(" HTTP/1.1\r\nHost: ");
        reqBuf.append(parsed.host);
        if (parsed.port != "80") {
            reqBuf.push_back(':');
            reqBuf.append(parsed.port);
        }
        reqBuf.append("\r\nConnection: keep-alive\r\n");
        if (!body.empty() || iequals(method, "POST") || iequals(method, "PUT")) {
            reqBuf.append("Content-Type: ");
            reqBuf.append(contentType.empty() ? "text/plain" : contentType);
            reqBuf.append("\r\nContent-Length: ");
            reqBuf.append(std::to_string(body.size()));
            reqBuf.append("\r\n");
        }
        reqBuf.append("\r\n");
        reqBuf.append(body);

        const std::string poolKey = parsed.host + ":" + parsed.port;

        for (int attempt = 0; attempt < 2; ++attempt) {
            bool fromPool = false;
            int fd = -1;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = pool_.find(poolKey);
                if (it != pool_.end()) {
                    fd = it->second;
                    pool_.erase(it);
                    fromPool = true;
                }
            }
            if (fd < 0) {
                fd = connectNonBlocking(parsed.host, parsed.port, outErr);
                if (fd < 0) return false;
                fromPool = false;
            }

            bool keepAlive = false;
            bool ok = exchangeOnSocket(fd, reqBuf, outResp, keepAlive, outErr);
            if (ok) {
                if (keepAlive) {
                    std::lock_guard<std::mutex> lk(mu_);
                    auto [it, inserted] = pool_.emplace(poolKey, fd);
                    if (!inserted) {
                        ::close(fd);
                    }
                } else {
                    ::close(fd);
                }
                return true;
            }

            ::close(fd);
            if (!fromPool) {
                return false;
            }
            outErr.clear();
        }
        return false;
    }

private:
    int connectNonBlocking(const std::string& host, const std::string& port, std::string& outErr) const {
        struct addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = nullptr;
        const int gai = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
        if (gai != 0 || !res) {
            outErr = std::string("DNS resolution failed: ") + ::gai_strerror(gai);
            return -1;
        }

        int sock = -1;
        for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
            sock = ::socket(p->ai_family, p->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, p->ai_protocol);
            if (sock < 0) continue;
            int one = 1;
            ::setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

            const int rc = ::connect(sock, p->ai_addr, p->ai_addrlen);
            if (rc == 0) break;
            if (errno == EINPROGRESS) {
                struct pollfd pfd{sock, POLLOUT, 0};
                const int pr = ::poll(&pfd, 1, timeoutMs_);
                if (pr > 0) {
                    int soErr = 0;
                    socklen_t len = sizeof(soErr);
                    if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, &soErr, &len) == 0 && soErr == 0) {
                        break;
                    }
                }
            }
            ::close(sock);
            sock = -1;
        }
        ::freeaddrinfo(res);
        if (sock < 0) {
            outErr = "Connection failed to " + host + ":" + port;
        }
        return sock;
    }

    bool exchangeOnSocket(int fd,
                          const std::string& reqBuf,
                          HttpResponseData& outResp,
                          bool& outKeepAlive,
                          std::string& outErr) const {
        size_t sent = 0;
        while (sent < reqBuf.size()) {
            const ssize_t n = ::send(fd, reqBuf.data() + sent, reqBuf.size() - sent, MSG_NOSIGNAL);
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfd{fd, POLLOUT, 0};
                const int pr = ::poll(&pfd, 1, timeoutMs_);
                if (pr <= 0) {
                    outErr = "HTTP send timeout";
                    return false;
                }
                continue;
            }
            outErr = "HTTP send failed";
            return false;
        }

        std::string rx;
        rx.reserve(4096);
        char chunk[4096];
        bool eof = false;

        while (true) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n > 0) {
                rx.append(chunk, static_cast<size_t>(n));
            } else if (n == 0) {
                eof = true;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    struct pollfd pfd{fd, POLLIN, 0};
                    const int pr = ::poll(&pfd, 1, timeoutMs_);
                    if (pr <= 0) {
                        outErr = "HTTP recv timeout";
                        return false;
                    }
                    continue;
                }
                outErr = "HTTP recv failed";
                return false;
            }

            const ParseStatus st = parseHttpResponse(
                rx, eof, outResp.statusCode, outResp.headers, outResp.body, outKeepAlive);
            if (st == ParseStatus::Complete) {
                return true;
            }
            if (st == ParseStatus::Error) {
                outErr = "Malformed HTTP response";
                return false;
            }
        }
    }

    int timeoutMs_;
    std::mutex mu_;
    std::unordered_map<std::string, int> pool_;
};

class HttpServerState {
public:
    using RequestCallback = std::function<void(const HttpRequestView&, HttpResponseData&)>;

    HttpServerState() = default;
    ~HttpServerState() { stop(); }

    HttpServerState(const HttpServerState&) = delete;
    HttpServerState& operator=(const HttpServerState&) = delete;

    bool initSocket(std::string_view host, int port, std::string& outErr) {
        if (listenFd_ >= 0) return true;
        host_ = host.empty() ? "127.0.0.1" : std::string(host);

        listenFd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (listenFd_ < 0) {
            outErr = "Failed to create server socket";
            return false;
        }
        int one = 1;
        ::setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        if (host_ == "0.0.0.0") {
            addr.sin_addr.s_addr = INADDR_ANY;
        } else if (::inet_pton(AF_INET, host_.c_str(), &addr.sin_addr) != 1) {
            ::close(listenFd_);
            listenFd_ = -1;
            outErr = "Invalid bind host: " + host_;
            return false;
        }

        if (::bind(listenFd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(listenFd_);
            listenFd_ = -1;
            outErr = "Failed to bind " + host_ + ":" + std::to_string(port);
            return false;
        }

        if (::listen(listenFd_, SOMAXCONN) != 0) {
            ::close(listenFd_);
            listenFd_ = -1;
            outErr = "Failed to listen on socket";
            return false;
        }

        struct sockaddr_in bound{};
        socklen_t len = sizeof(bound);
        if (::getsockname(listenFd_, reinterpret_cast<struct sockaddr*>(&bound), &len) == 0) {
            boundPort_ = ntohs(bound.sin_port);
        } else {
            boundPort_ = port;
        }
        return true;
    }

    int port() const noexcept { return boundPort_; }

    bool start(RequestCallback cb, std::string& outErr) {
        if (running_.load(std::memory_order_acquire)) {
            outErr = "HttpServer already running";
            return false;
        }
        if (listenFd_ < 0 && !initSocket(host_, boundPort_, outErr)) {
            return false;
        }

        epollFd_ = ::epoll_create1(EPOLL_CLOEXEC);
        if (epollFd_ < 0) {
            outErr = "epoll_create1 failed";
            return false;
        }
        wakeFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wakeFd_ < 0) {
            ::close(epollFd_);
            epollFd_ = -1;
            outErr = "eventfd failed";
            return false;
        }

        struct epoll_event evListen{};
        evListen.events = EPOLLIN;
        evListen.data.fd = listenFd_;
        ::epoll_ctl(epollFd_, EPOLL_CTL_ADD, listenFd_, &evListen);

        struct epoll_event evWake{};
        evWake.events = EPOLLIN;
        evWake.data.fd = wakeFd_;
        ::epoll_ctl(epollFd_, EPOLL_CTL_ADD, wakeFd_, &evWake);

        callback_ = std::move(cb);
        stopRequested_.store(false, std::memory_order_release);
        running_.store(true, std::memory_order_release);

        worker_ = std::thread([this]() { eventLoop(); });
        return true;
    }

    void stop() {
        if (running_.exchange(false, std::memory_order_acq_rel)) {
            stopRequested_.store(true, std::memory_order_release);
            if (wakeFd_ >= 0) {
                const uint64_t one = 1;
                (void)::write(wakeFd_, &one, sizeof(one));
            }
            if (worker_.joinable()) {
                worker_.join();
            }
        }
        if (epollFd_ >= 0) {
            ::close(epollFd_);
            epollFd_ = -1;
        }
        if (wakeFd_ >= 0) {
            ::close(wakeFd_);
            wakeFd_ = -1;
        }
        if (listenFd_ >= 0) {
            ::close(listenFd_);
            listenFd_ = -1;
        }
    }

private:
    struct ConnState {
        int fd = -1;
        std::string readBuf;
        std::string writeBuf;
        size_t writeOffset = 0;
        bool closeAfterWrite = false;
        std::chrono::steady_clock::time_point lastActivity = std::chrono::steady_clock::now();
    };

    void closeConn(std::unordered_map<int, ConnState>& conns, int fd) {
        ::epoll_ctl(epollFd_, EPOLL_CTL_DEL, fd, nullptr);
        ::close(fd);
        conns.erase(fd);
    }

    void updateEvents(int fd, uint32_t events) const {
        struct epoll_event ev{};
        ev.events = events;
        ev.data.fd = fd;
        ::epoll_ctl(epollFd_, EPOLL_CTL_MOD, fd, &ev);
    }

    void eventLoop() {
        std::unordered_map<int, ConnState> conns;
        constexpr int kMaxEvents = 64;
        struct epoll_event events[kMaxEvents];
        char chunk[4096];

        while (!stopRequested_.load(std::memory_order_acquire)) {
            const int nfds = ::epoll_wait(epollFd_, events, kMaxEvents, 100);
            if (nfds < 0) {
                if (errno == EINTR) continue;
                break;
            }
            for (int i = 0; i < nfds; ++i) {
                const int fd = events[i].data.fd;
                const uint32_t ev = events[i].events;

                if (fd == wakeFd_) {
                    uint64_t tmp = 0;
                    (void)::read(wakeFd_, &tmp, sizeof(tmp));
                    continue;
                }

                if (fd == listenFd_) {
                    while (true) {
                        struct sockaddr_in cliAddr{};
                        socklen_t cliLen = sizeof(cliAddr);
                        const int cfd = ::accept4(
                            listenFd_, reinterpret_cast<struct sockaddr*>(&cliAddr), &cliLen,
                            SOCK_NONBLOCK | SOCK_CLOEXEC);
                        if (cfd < 0) break;
                        int one = 1;
                        ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                        struct epoll_event cev{};
                        cev.events = EPOLLIN;
                        cev.data.fd = cfd;
                        ::epoll_ctl(epollFd_, EPOLL_CTL_ADD, cfd, &cev);
                        conns.emplace(cfd, ConnState{cfd, {}, {}, 0, false, std::chrono::steady_clock::now()});
                    }
                    continue;
                }

                auto it = conns.find(fd);
                if (it == conns.end()) continue;
                ConnState& conn = it->second;

                if (ev & (EPOLLERR | EPOLLHUP)) {
                    closeConn(conns, fd);
                    continue;
                }

                if (ev & EPOLLIN) {
                    bool closed = false;
                    while (true) {
                        const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
                        if (n > 0) {
                            conn.readBuf.append(chunk, static_cast<size_t>(n));
                            conn.lastActivity = std::chrono::steady_clock::now();
                        } else if (n == 0) {
                            closed = true;
                            break;
                        } else {
                            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                            closed = true;
                            break;
                        }
                    }

                    while (!conn.readBuf.empty()) {
                        HttpRequestView req;
                        size_t consumed = 0;
                        const ParseStatus st = parseHttpRequest(conn.readBuf, req, consumed);
                        if (st == ParseStatus::Incomplete) break;
                        if (st == ParseStatus::Error) {
                            closed = true;
                            break;
                        }

                        HttpResponseData resp;
                        if (callback_) callback_(req, resp);
                        const std::string wire = serializeHttpResponse(resp, req.keepAlive);
                        conn.writeBuf.append(wire);
                        if (!req.keepAlive) conn.closeAfterWrite = true;
                        conn.readBuf.erase(0, consumed);
                    }

                    while (conn.writeOffset < conn.writeBuf.size()) {
                        const ssize_t n = ::send(
                            fd, conn.writeBuf.data() + conn.writeOffset,
                            conn.writeBuf.size() - conn.writeOffset, MSG_NOSIGNAL);
                        if (n > 0) {
                            conn.writeOffset += static_cast<size_t>(n);
                        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                            break;
                        } else {
                            closed = true;
                            break;
                        }
                    }
                    if (conn.writeOffset >= conn.writeBuf.size()) {
                        conn.writeBuf.clear();
                        conn.writeOffset = 0;
                        if (conn.closeAfterWrite) closed = true;
                    } else if (!closed) {
                        updateEvents(fd, EPOLLIN | EPOLLOUT);
                    }

                    if (closed) {
                        closeConn(conns, fd);
                        continue;
                    }
                }

                if (ev & EPOLLOUT) {
                    bool closed = false;
                    while (conn.writeOffset < conn.writeBuf.size()) {
                        const ssize_t n = ::send(
                            fd, conn.writeBuf.data() + conn.writeOffset,
                            conn.writeBuf.size() - conn.writeOffset, MSG_NOSIGNAL);
                        if (n > 0) {
                            conn.writeOffset += static_cast<size_t>(n);
                            conn.lastActivity = std::chrono::steady_clock::now();
                        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                            break;
                        } else {
                            closed = true;
                            break;
                        }
                    }
                    if (closed) {
                        closeConn(conns, fd);
                        continue;
                    }
                    if (conn.writeOffset >= conn.writeBuf.size()) {
                        conn.writeBuf.clear();
                        conn.writeOffset = 0;
                        if (conn.closeAfterWrite) {
                            closeConn(conns, fd);
                        } else {
                            updateEvents(fd, EPOLLIN);
                        }
                    }
                }
            }
            const auto now = std::chrono::steady_clock::now();
            for (auto cit = conns.begin(); cit != conns.end();) {
                if (now - cit->second.lastActivity > std::chrono::seconds(30)) {
                    const int cfd = cit->first;
                    ++cit;
                    closeConn(conns, cfd);
                } else {
                    ++cit;
                }
            }
        }

        for (auto& [fd, conn] : conns) {
            ::close(fd);
        }
        conns.clear();
    }

    std::string host_ = "127.0.0.1";
    int boundPort_ = 0;
    int listenFd_ = -1;
    int epollFd_ = -1;
    int wakeFd_ = -1;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    RequestCallback callback_;
    std::thread worker_;
};

}
