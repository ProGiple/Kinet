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
#elif !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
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

namespace sock {

#if defined(_WIN32)
using SocketHandle = SOCKET;
inline constexpr SocketHandle kInvalid = INVALID_SOCKET;
using PollFd = WSAPOLLFD;

inline void ensureInit() noexcept {
    static std::once_flag flag;
    std::call_once(flag, []() {
        WSADATA wsa{};
        (void)::WSAStartup(MAKEWORD(2, 2), &wsa);
    });
}

inline void close(SocketHandle s) noexcept {
    if (s != kInvalid) ::closesocket(s);
}

inline bool setNonBlocking(SocketHandle s) noexcept {
    u_long mode = 1;
    return ::ioctlsocket(s, FIONBIO, &mode) == 0;
}

inline SocketHandle createTcp(int family, int socktype, int protocol) noexcept {
    ensureInit();
    SocketHandle s = ::socket(family, socktype, protocol);
    if (s != kInvalid && !setNonBlocking(s)) {
        close(s);
        return kInvalid;
    }
    return s;
}

inline SocketHandle acceptNonBlocking(SocketHandle listenFd) noexcept {
    struct sockaddr_in cliAddr{};
    int cliLen = sizeof(cliAddr);
    SocketHandle s = ::accept(listenFd, reinterpret_cast<struct sockaddr*>(&cliAddr), &cliLen);
    if (s != kInvalid && !setNonBlocking(s)) {
        close(s);
        return kInvalid;
    }
    return s;
}

inline void setTcpNoDelay(SocketHandle s) noexcept {
    char one = 1;
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

inline void setReuseAddr(SocketHandle s) noexcept {
    char one = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
}

inline int poll(PollFd* fds, unsigned long count, int timeoutMs) noexcept {
    return ::WSAPoll(fds, count, timeoutMs);
}

inline long long sendData(SocketHandle s, const char* buf, size_t len) noexcept {
    return static_cast<long long>(::send(s, buf, static_cast<int>(len), 0));
}

inline long long recvData(SocketHandle s, char* buf, size_t len) noexcept {
    return static_cast<long long>(::recv(s, buf, static_cast<int>(len), 0));
}

inline bool isInProgress() noexcept {
    const int e = ::WSAGetLastError();
    return e == WSAEINPROGRESS || e == WSAEWOULDBLOCK;
}

inline bool isWouldBlock() noexcept {
    const int e = ::WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
}

inline bool isInterrupted() noexcept {
    return ::WSAGetLastError() == WSAEINTR;
}

#else
using SocketHandle = int;
inline constexpr SocketHandle kInvalid = -1;
using PollFd = struct pollfd;

inline void ensureInit() noexcept {}

inline void close(SocketHandle s) noexcept {
    if (s >= 0) ::close(s);
}

inline bool setNonBlocking(SocketHandle s) noexcept {
    const int flags = ::fcntl(s, F_GETFL, 0);
    if (flags < 0 || ::fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    const int fdFlags = ::fcntl(s, F_GETFD, 0);
    if (fdFlags >= 0) (void)::fcntl(s, F_SETFD, fdFlags | FD_CLOEXEC);
    return true;
}

inline SocketHandle createTcp(int family, int socktype, int protocol) noexcept {
#if defined(__linux__)
    SocketHandle s = ::socket(family, socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
#else
    SocketHandle s = ::socket(family, socktype, protocol);
    if (s >= 0 && !setNonBlocking(s)) {
        close(s);
        return kInvalid;
    }
#endif
#ifdef SO_NOSIGPIPE
    if (s >= 0) {
        int one = 1;
        (void)::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif
    return s;
}

inline SocketHandle acceptNonBlocking(SocketHandle listenFd) noexcept {
    struct sockaddr_in cliAddr{};
    socklen_t cliLen = sizeof(cliAddr);
#if defined(__linux__)
    SocketHandle s = ::accept4(
        listenFd, reinterpret_cast<struct sockaddr*>(&cliAddr), &cliLen,
        SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    SocketHandle s = ::accept(listenFd, reinterpret_cast<struct sockaddr*>(&cliAddr), &cliLen);
    if (s >= 0 && !setNonBlocking(s)) {
        close(s);
        return kInvalid;
    }
#endif
#ifdef SO_NOSIGPIPE
    if (s >= 0) {
        int one = 1;
        (void)::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif
    return s;
}

inline void setTcpNoDelay(SocketHandle s) noexcept {
    int one = 1;
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

inline void setReuseAddr(SocketHandle s) noexcept {
    int one = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
}

inline int poll(PollFd* fds, unsigned long count, int timeoutMs) noexcept {
    return ::poll(fds, static_cast<nfds_t>(count), timeoutMs);
}

inline long long sendData(SocketHandle s, const char* buf, size_t len) noexcept {
#ifdef MSG_NOSIGNAL
    return static_cast<long long>(::send(s, buf, len, MSG_NOSIGNAL));
#else
    return static_cast<long long>(::send(s, buf, len, 0));
#endif
}

inline long long recvData(SocketHandle s, char* buf, size_t len) noexcept {
    return static_cast<long long>(::recv(s, buf, len, 0));
}

inline bool isInProgress() noexcept { return errno == EINPROGRESS; }
inline bool isWouldBlock() noexcept { return errno == EAGAIN || errno == EWOULDBLOCK; }
inline bool isInterrupted() noexcept { return errno == EINTR; }
#endif

} // namespace sock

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
    bool hasContentLength = false;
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
                    const char* end = val.data() + val.size();
                    auto [ptr, ec] = std::from_chars(val.data(), end, len);
                    if (ec != std::errc{} || ptr != end) return ParseStatus::Error;
                    if (hasContentLength && contentLength != len) return ParseStatus::Error;
                    hasContentLength = true;
                    contentLength = len;
                } else if (iequals(name, "Transfer-Encoding")) {
                    return ParseStatus::Error;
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
                    const char* end = val.data() + val.size();
                    auto [p2, ec2] = std::from_chars(val.data(), end, len);
                    if (ec2 != std::errc{} || p2 != end) return ParseStatus::Error;
                    if (hasContentLength && contentLength != len) return ParseStatus::Error;
                    hasContentLength = true;
                    contentLength = len;
                } else if (iequals(name, "Transfer-Encoding")) {
                    if (iequals(val, "chunked")) {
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
            const char* szEnd = szStr.data() + szStr.size();
            auto [p3, ec3] = std::from_chars(szStr.data(), szEnd, chunkSz, 16);
            if (ec3 != std::errc{} || p3 != szEnd || chunkSz > kMaxHttpBodyBytes || decoded.size() + chunkSz > kMaxHttpBodyBytes) {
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
        int portNum = 0;
        auto [pPtr, pEc] = std::from_chars(out.port.data(), out.port.data() + out.port.size(), portNum);
        if (pEc != std::errc{} || pPtr != out.port.data() + out.port.size() || portNum <= 0 || portNum > 65535) {
            outErr = "Invalid port in URL: " + std::string(url);
            return false;
        }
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
            sock::close(fd);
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
        auto hasCtlOrSpace = [](std::string_view sv) {
            for (unsigned char ch : sv) {
                if (ch <= 0x20 || ch == 0x7F) return true;
            }
            return false;
        };
        if (method.empty() || hasCtlOrSpace(method) || hasCtlOrSpace(parsed.target) ||
            hasCtlOrSpace(parsed.host) || parsed.target.find('\r') != std::string_view::npos ||
            contentType.find('\r') != std::string_view::npos || contentType.find('\n') != std::string_view::npos) {
            outErr = "Invalid characters in HTTP request";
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
            sock::SocketHandle fd = sock::kInvalid;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = pool_.find(poolKey);
                if (it != pool_.end()) {
                    fd = it->second;
                    pool_.erase(it);
                    fromPool = true;
                }
            }
            if (fd == sock::kInvalid) {
                fd = connectNonBlocking(parsed.host, parsed.port, outErr);
                if (fd == sock::kInvalid) return false;
                fromPool = false;
            }

            bool keepAlive = false;
            bool ok = exchangeOnSocket(fd, reqBuf, outResp, keepAlive, outErr);
            if (ok) {
                if (keepAlive) {
                    std::lock_guard<std::mutex> lk(mu_);
                    auto [it, inserted] = pool_.emplace(poolKey, fd);
                    if (!inserted) {
                        sock::close(fd);
                    }
                } else {
                    sock::close(fd);
                }
                return true;
            }

            sock::close(fd);
            if (!fromPool) {
                return false;
            }
            outErr.clear();
        }
        return false;
    }

private:
    sock::SocketHandle connectNonBlocking(const std::string& host, const std::string& port, std::string& outErr) const {
        sock::ensureInit();
        struct addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = nullptr;
        const int gai = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
        if (gai != 0 || !res) {
            outErr = std::string("DNS resolution failed: ") + ::gai_strerror(gai);
            return sock::kInvalid;
        }

        sock::SocketHandle sockFd = sock::kInvalid;
        for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
            sockFd = sock::createTcp(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (sockFd == sock::kInvalid) continue;
            sock::setTcpNoDelay(sockFd);

            const int rc = ::connect(sockFd, p->ai_addr, static_cast<socklen_t>(p->ai_addrlen));
            if (rc == 0) break;
            if (sock::isInProgress()) {
                sock::PollFd pfd{sockFd, POLLOUT, 0};
                const int pr = sock::poll(&pfd, 1, timeoutMs_);
                if (pr > 0) {
                    int soErr = 0;
                    socklen_t len = sizeof(soErr);
                    if (::getsockopt(sockFd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &len) == 0 && soErr == 0) {
                        break;
                    }
                }
            }
            sock::close(sockFd);
            sockFd = sock::kInvalid;
        }
        ::freeaddrinfo(res);
        if (sockFd == sock::kInvalid) {
            outErr = "Connection failed to " + host + ":" + port;
        }
        return sockFd;
    }

    bool exchangeOnSocket(sock::SocketHandle fd,
                          const std::string& reqBuf,
                          HttpResponseData& outResp,
                          bool& outKeepAlive,
                          std::string& outErr) const {
        size_t sent = 0;
        while (sent < reqBuf.size()) {
            const long long n = sock::sendData(fd, reqBuf.data() + sent, reqBuf.size() - sent);
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && sock::isWouldBlock()) {
                sock::PollFd pfd{fd, POLLOUT, 0};
                const int pr = sock::poll(&pfd, 1, timeoutMs_);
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
            constexpr size_t kMaxClientRxBytes = 16u * 1024u * 1024u + 65536u;
            const long long n = sock::recvData(fd, chunk, sizeof(chunk));
            if (n > 0) {
                if (rx.size() + static_cast<size_t>(n) > kMaxClientRxBytes) {
                    outErr = "HTTP response exceeds maximum allowed size";
                    return false;
                }
                rx.append(chunk, static_cast<size_t>(n));
            } else if (n == 0) {
                eof = true;
            } else {
                if (sock::isWouldBlock()) {
                    sock::PollFd pfd{fd, POLLIN, 0};
                    const int pr = sock::poll(&pfd, 1, timeoutMs_);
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
    std::unordered_map<std::string, sock::SocketHandle> pool_;
};

class HttpServerState {
public:
    using RequestCallback = std::function<void(const HttpRequestView&, HttpResponseData&)>;

    HttpServerState() = default;
    ~HttpServerState() { stop(); }

    HttpServerState(const HttpServerState&) = delete;
    HttpServerState& operator=(const HttpServerState&) = delete;

    bool initSocket(std::string_view host, int port, std::string& outErr) {
        if (listenFd_ != sock::kInvalid) return true;
        host_ = host.empty() ? "127.0.0.1" : std::string(host);

        listenFd_ = sock::createTcp(AF_INET, SOCK_STREAM, 0);
        if (listenFd_ == sock::kInvalid) {
            outErr = "Failed to create server socket";
            return false;
        }
        sock::setReuseAddr(listenFd_);

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        if (host_ == "0.0.0.0") {
            addr.sin_addr.s_addr = INADDR_ANY;
        } else if (::inet_pton(AF_INET, host_.c_str(), &addr.sin_addr) != 1) {
            sock::close(listenFd_);
            listenFd_ = sock::kInvalid;
            outErr = "Invalid bind host: " + host_;
            return false;
        }

        if (::bind(listenFd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            sock::close(listenFd_);
            listenFd_ = sock::kInvalid;
            outErr = "Failed to bind " + host_ + ":" + std::to_string(port);
            return false;
        }

        if (::listen(listenFd_, SOMAXCONN) != 0) {
            sock::close(listenFd_);
            listenFd_ = sock::kInvalid;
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
        if (listenFd_ == sock::kInvalid && !initSocket(host_, boundPort_, outErr)) {
            return false;
        }

#if defined(__linux__)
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
#endif

        callback_ = std::move(cb);
        stopRequested_.store(false, std::memory_order_release);
        running_.store(true, std::memory_order_release);

        worker_ = std::thread([this]() { eventLoop(); });
        return true;
    }

    void stop() {
        if (running_.exchange(false, std::memory_order_acq_rel)) {
            stopRequested_.store(true, std::memory_order_release);
#if defined(__linux__)
            if (wakeFd_ >= 0) {
                const uint64_t one = 1;
                (void)::write(wakeFd_, &one, sizeof(one));
            }
#endif
            if (worker_.joinable()) {
                worker_.join();
            }
        }
#if defined(__linux__)
        if (epollFd_ >= 0) {
            ::close(epollFd_);
            epollFd_ = -1;
        }
        if (wakeFd_ >= 0) {
            ::close(wakeFd_);
            wakeFd_ = -1;
        }
#endif
        if (listenFd_ != sock::kInvalid) {
            sock::close(listenFd_);
            listenFd_ = sock::kInvalid;
        }
    }

private:
    struct ConnState {
        sock::SocketHandle fd = sock::kInvalid;
        std::string readBuf;
        std::string writeBuf;
        size_t writeOffset = 0;
        bool closeAfterWrite = false;
        std::chrono::steady_clock::time_point lastActivity = std::chrono::steady_clock::now();
    };

    void handleReadable(ConnState& conn, bool& closed, char* chunk, size_t chunkSize) {
        constexpr size_t kMaxReadBufBytes = 16u * 1024u * 1024u + 65536u;
        while (true) {
            const long long n = sock::recvData(conn.fd, chunk, chunkSize);
            if (n > 0) {
                if (conn.readBuf.size() + static_cast<size_t>(n) > kMaxReadBufBytes) {
                    closed = true;
                    return;
                }
                conn.readBuf.append(chunk, static_cast<size_t>(n));
                conn.lastActivity = std::chrono::steady_clock::now();
            } else if (n == 0) {
                closed = true;
                break;
            } else {
                if (sock::isWouldBlock()) break;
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
            const long long n = sock::sendData(
                conn.fd, conn.writeBuf.data() + conn.writeOffset,
                conn.writeBuf.size() - conn.writeOffset);
            if (n > 0) {
                conn.writeOffset += static_cast<size_t>(n);
            } else if (n < 0 && sock::isWouldBlock()) {
                break;
            } else {
                closed = true;
                break;
            }
        }
    }

    void handleWritable(ConnState& conn, bool& closed) {
        while (conn.writeOffset < conn.writeBuf.size()) {
            const long long n = sock::sendData(
                conn.fd, conn.writeBuf.data() + conn.writeOffset,
                conn.writeBuf.size() - conn.writeOffset);
            if (n > 0) {
                conn.writeOffset += static_cast<size_t>(n);
                conn.lastActivity = std::chrono::steady_clock::now();
            } else if (n < 0 && sock::isWouldBlock()) {
                break;
            } else {
                closed = true;
                break;
            }
        }
    }

    void closeConn(std::unordered_map<sock::SocketHandle, ConnState>& conns, sock::SocketHandle fd) {
#if defined(__linux__)
        ::epoll_ctl(epollFd_, EPOLL_CTL_DEL, fd, nullptr);
#endif
        sock::close(fd);
        conns.erase(fd);
    }

    void updateEvents(sock::SocketHandle fd, uint32_t events) const {
#if defined(__linux__)
        struct epoll_event ev{};
        ev.events = events;
        ev.data.fd = fd;
        ::epoll_ctl(epollFd_, EPOLL_CTL_MOD, fd, &ev);
#else
        (void)fd; (void)events;
#endif
    }

    void eventLoop() {
        std::unordered_map<sock::SocketHandle, ConnState> conns;
        char chunk[4096];
#if defined(__linux__)
        constexpr int kMaxEvents = 64;
        struct epoll_event events[kMaxEvents];

        while (!stopRequested_.load(std::memory_order_acquire)) {
            const int nfds = ::epoll_wait(epollFd_, events, kMaxEvents, 100);
            if (nfds < 0) {
                if (sock::isInterrupted()) continue;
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
                    constexpr size_t kMaxServerConns = 4096;
                    while (true) {
                        const sock::SocketHandle cfd = sock::acceptNonBlocking(listenFd_);
                        if (cfd == sock::kInvalid) break;
                        if (conns.size() >= kMaxServerConns) {
                            sock::close(cfd);
                            continue;
                        }
                        sock::setTcpNoDelay(cfd);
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
                    handleReadable(conn, closed, chunk, sizeof(chunk));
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
                    handleWritable(conn, closed);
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
#else
        std::vector<sock::PollFd> pfds;
        while (!stopRequested_.load(std::memory_order_acquire)) {
            pfds.clear();
            pfds.push_back(sock::PollFd{listenFd_, POLLIN, 0});
            for (const auto& [fd, conn] : conns) {
                short ev = POLLIN;
                if (conn.writeOffset < conn.writeBuf.size()) ev |= POLLOUT;
                pfds.push_back(sock::PollFd{fd, ev, 0});
            }
            const int pr = sock::poll(pfds.data(), static_cast<unsigned long>(pfds.size()), 50);
            if (pr < 0) {
                if (sock::isInterrupted()) continue;
                break;
            }
            if (pr > 0) {
                if (pfds[0].revents & POLLIN) {
                    constexpr size_t kMaxServerConns = 4096;
                    while (true) {
                        const sock::SocketHandle cfd = sock::acceptNonBlocking(listenFd_);
                        if (cfd == sock::kInvalid) break;
                        if (conns.size() >= kMaxServerConns) {
                            sock::close(cfd);
                            continue;
                        }
                        sock::setTcpNoDelay(cfd);
                        conns.emplace(cfd, ConnState{cfd, {}, {}, 0, false, std::chrono::steady_clock::now()});
                    }
                }
                for (size_t i = 1; i < pfds.size(); ++i) {
                    const sock::SocketHandle fd = pfds[i].fd;
                    const short rev = pfds[i].revents;
                    if (rev == 0) continue;
                    auto it = conns.find(fd);
                    if (it == conns.end()) continue;
                    ConnState& conn = it->second;
                    if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                        closeConn(conns, fd);
                        continue;
                    }
                    bool closed = false;
                    if (rev & POLLIN) {
                        handleReadable(conn, closed, chunk, sizeof(chunk));
                    }
                    if (!closed && (rev & POLLOUT)) {
                        handleWritable(conn, closed);
                    }
                    if (!closed && conn.writeOffset >= conn.writeBuf.size()) {
                        conn.writeBuf.clear();
                        conn.writeOffset = 0;
                        if (conn.closeAfterWrite) closed = true;
                    }
                    if (closed) closeConn(conns, fd);
                }
            }
#endif
            const auto now = std::chrono::steady_clock::now();
            for (auto cit = conns.begin(); cit != conns.end();) {
                if (now - cit->second.lastActivity > std::chrono::seconds(30)) {
                    const sock::SocketHandle cfd = cit->first;
                    ++cit;
                    closeConn(conns, cfd);
                } else {
                    ++cit;
                }
            }
        }

        for (auto& [fd, conn] : conns) {
            sock::close(fd);
        }
        conns.clear();
    }

    std::string host_ = "127.0.0.1";
    int boundPort_ = 0;
    sock::SocketHandle listenFd_ = sock::kInvalid;
#if defined(__linux__)
    int epollFd_ = -1;
    int wakeFd_ = -1;
#endif
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    RequestCallback callback_;
    std::thread worker_;
};

}
