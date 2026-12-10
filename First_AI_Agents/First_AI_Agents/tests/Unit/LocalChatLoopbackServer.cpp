#ifdef _WIN32

#include "LocalChatLoopbackServer.hpp"

#include <algorithm>
#include <cctype>
#include <exception>
#include <utility>

namespace ai::testing {

namespace {

using Clock = std::chrono::steady_clock;
constexpr int kSliceMs = 50;
constexpr std::size_t kMaxHead = 64 * 1024;
constexpr std::size_t kMaxBody = 1024 * 1024;

enum class Wait { Ready, Slice, Failed };

bool isPeerGone(int error) noexcept
{
    return error == WSAECONNRESET || error == WSAECONNABORTED || error == WSAESHUTDOWN || error == WSAENOTCONN || error == WSAENETRESET;
}

Wait waitSocket(SOCKET socket, bool forWrite) noexcept
{
    fd_set set;
    FD_ZERO(&set);
    FD_SET(socket, &set);
    timeval slice {0, kSliceMs * 1000};
    const int ready = ::select(0, forWrite ? nullptr : &set, forWrite ? &set : nullptr, nullptr, &slice);
    if (ready == SOCKET_ERROR) return Wait::Failed;
    return ready == 0 ? Wait::Slice : Wait::Ready;
}

std::string lower(std::string text)
{
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

} // namespace

LocalChatLoopbackServer::LocalChatLoopbackServer(std::vector<ChatReply> replies, ChatServerOptions options)
    : replies_(std::move(replies)), options_(options)
{
    if (replies_.empty()) {
        fault(Fault::Start, "no reply was scripted");
        return;
    }
    listener_ = bindLoopbackSocket("127.0.0.1", true, port_);
    if (listener_ == INVALID_SOCKET) {
        fault(Fault::Start, "the listener could not be bound");
        return;
    }
    u_long nonBlocking = 1;
    if (::ioctlsocket(listener_, FIONBIO, &nonBlocking) != 0) {
        closeListener();
        fault(Fault::Start, "the listener could not be made non-blocking");
        return;
    }
    listenerNonBlocking_ = true;
    try {
        worker_ = std::thread([this] { serve(); });
        ready_ = true;
    } catch (...) {
        closeListener();
        fault(Fault::Start, "the worker thread could not be started");
    }
}

LocalChatLoopbackServer::~LocalChatLoopbackServer()
{
    finish();
}

void LocalChatLoopbackServer::finish() noexcept
{
    stopping_.store(true);
    if (worker_.joinable()) worker_.join();
    closeListener();
}

void LocalChatLoopbackServer::closeListener() noexcept
{
    if (listener_ != INVALID_SOCKET) {
        ::closesocket(listener_);
        listener_ = INVALID_SOCKET;
    }
}

std::string LocalChatLoopbackServer::base(const std::string& path) const
{
    return "http://127.0.0.1:" + std::to_string(port_) + path;
}

ChatFaultCounts LocalChatLoopbackServer::faults() const noexcept
{
    ChatFaultCounts counts;
    counts.headOrBodyDeadline = requestDeadline_.load();
    counts.sendDeadline = sendDeadline_.load();
    counts.holdDeadline = holdDeadline_.load();
    counts.protocol = protocol_.load();
    counts.socketError = socketError_.load();
    counts.workerException = workerException_.load();
    counts.startFailure = startFailure_.load();
    return counts;
}

std::string LocalChatLoopbackServer::failureText() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return failureText_;
}

std::vector<ChatCapturedRequest> LocalChatLoopbackServer::captured() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return captured_;
}

bool LocalChatLoopbackServer::waitForRequests(int count, std::chrono::milliseconds limit) const
{
    const auto deadline = Clock::now() + limit;
    while (requests_.load() < count) {
        if (Clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

void LocalChatLoopbackServer::fault(Fault kind, const std::string& reason)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (failureText_.empty()) failureText_ = reason;
    }
    switch (kind) {
    case Fault::RequestDeadline: ++requestDeadline_; break;
    case Fault::SendDeadline: ++sendDeadline_; break;
    case Fault::HoldDeadline: ++holdDeadline_; break;
    case Fault::Protocol: ++protocol_; break;
    case Fault::Socket: ++socketError_; break;
    case Fault::Exception: ++workerException_; break;
    case Fault::Start: ++startFailure_; break;
    }
}

void LocalChatLoopbackServer::serve()
{
    try {
        while (!stopping_.load()) {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(listener_, &readable);
            timeval slice {0, kSliceMs * 1000};
            const int ready = ::select(0, &readable, nullptr, nullptr, &slice);
            if (ready == SOCKET_ERROR) {
                fault(Fault::Socket, "select on the listener failed: " + std::to_string(WSAGetLastError()));
                return;
            }
            if (ready == 0) continue;
            const SOCKET client = ::accept(listener_, nullptr, nullptr);
            if (client == INVALID_SOCKET) {
                const int error = WSAGetLastError();
                if (error == WSAEWOULDBLOCK || isPeerGone(error)) continue;
                fault(Fault::Socket, "accept failed: " + std::to_string(error));
                return;
            }
            ++accepts_;
            try {
                handle(client);
            } catch (...) {
                ::closesocket(client);
                throw;
            }
            ::closesocket(client);
        }
    } catch (...) {
        fault(Fault::Exception, "an exception escaped the worker");
    }
}

LocalChatLoopbackServer::Io LocalChatLoopbackServer::readRequest(SOCKET client, ChatCapturedRequest& out)
{
    const auto deadline = Clock::now() + std::chrono::milliseconds(options_.requestBudgetMs);
    std::string buffer;
    char chunk[4096];
    bool haveHead = false;
    bool sentContinue = false;
    bool expectContinue = false;
    std::size_t headEnd = 0;
    std::size_t contentLength = 0;

    for (;;) {
        if (stopping_.load()) { ++stopInterrupts_; return Io::Stopped; }
        if (Clock::now() >= deadline) {
            fault(Fault::RequestDeadline, "the request was not complete within its deadline");
            return Io::DeadlineHit;
        }
        const Wait wait = waitSocket(client, false);
        if (wait == Wait::Failed) {
            const int error = WSAGetLastError();
            if (isPeerGone(error)) { ++clientGone_; return Io::ClientGone; }
            fault(Fault::Socket, "select (read) failed: " + std::to_string(error));
            return Io::Failed;
        }
        if (wait == Wait::Slice) continue;
        const int count = ::recv(client, chunk, sizeof(chunk), 0);
        if (count == 0) { ++clientGone_; return Io::ClientGone; }
        if (count < 0) {
            const int error = WSAGetLastError();
            if (error == WSAEWOULDBLOCK) continue;
            if (isPeerGone(error)) { ++clientGone_; return Io::ClientGone; }
            fault(Fault::Socket, "recv failed: " + std::to_string(error));
            return Io::Failed;
        }
        buffer.append(chunk, static_cast<std::size_t>(count));

        if (!haveHead) {
            const std::size_t end = buffer.find("\r\n\r\n");
            if (end == std::string::npos) {
                if (buffer.size() > kMaxHead) {
                    fault(Fault::Protocol, "request head larger than 64 KiB");
                    return Io::Failed;
                }
                continue;
            }
            haveHead = true;
            headEnd = end + 4;
            out.head = buffer.substr(0, headEnd);
            out.requestLine = out.head.substr(0, out.head.find("\r\n"));

            const std::string head = lower(out.head);
            if (head.find("\r\ntransfer-encoding:") != std::string::npos) {
                fault(Fault::Protocol, "a Transfer-Encoding request is not supported by this fixture");
                return Io::Failed;
            }
            const std::size_t at = head.find("\r\ncontent-length:");
            if (at == std::string::npos) {
                fault(Fault::Protocol, "a request without Content-Length");
                return Io::Failed;
            }
            std::size_t pos = at + std::string("\r\ncontent-length:").size();
            while (pos < head.size() && (head[pos] == ' ' || head[pos] == '\t')) ++pos;
            std::size_t digits = 0;
            std::size_t value = 0;
            while (pos < head.size() && std::isdigit(static_cast<unsigned char>(head[pos]))) {
                value = value * 10 + static_cast<std::size_t>(head[pos] - '0');
                ++pos;
                if (++digits > 8 || value > kMaxBody) {
                    fault(Fault::Protocol, "Content-Length is not a bounded number");
                    return Io::Failed;
                }
            }
            if (digits == 0 || pos + 1 >= head.size() || head[pos] != '\r') {
                fault(Fault::Protocol, "Content-Length is malformed");
                return Io::Failed;
            }
            contentLength = value;
            expectContinue = head.find("\r\nexpect: 100-continue") != std::string::npos;
        }

        const std::size_t bodyHave = buffer.size() - headEnd;
        if (bodyHave < contentLength && expectContinue && !sentContinue) {
            sentContinue = true;
            const char continueLine[] = "HTTP/1.1 100 Continue\r\n\r\n";
            (void)::send(client, continueLine, static_cast<int>(sizeof(continueLine) - 1), 0);
        }
        if (bodyHave > contentLength) {
            fault(Fault::Protocol, "bytes beyond Content-Length");
            return Io::Failed;
        }
        if (bodyHave == contentLength) {
            out.body = buffer.substr(headEnd);
            return Io::Done;
        }
    }
}

LocalChatLoopbackServer::Io LocalChatLoopbackServer::sendAll(SOCKET client, const std::string& bytes)
{
    const auto deadline = Clock::now() + std::chrono::milliseconds(options_.sendBudgetMs);
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        if (stopping_.load()) { ++stopInterrupts_; return Io::Stopped; }
        if (Clock::now() >= deadline) {
            fault(Fault::SendDeadline, "the reply was not fully sent within its deadline");
            return Io::DeadlineHit;
        }
        const std::size_t part = (std::min)(bytes.size() - sent, static_cast<std::size_t>(64 * 1024));
        const int written = ::send(client, bytes.data() + sent, static_cast<int>(part), 0);
        if (written > 0) {
            sent += static_cast<std::size_t>(written);
            continue;
        }
        const int error = WSAGetLastError();
        if (error == WSAEWOULDBLOCK) {
            if (waitSocket(client, true) == Wait::Failed) {
                const int waitError = WSAGetLastError();
                if (isPeerGone(waitError)) { ++clientGone_; return Io::ClientGone; }
                fault(Fault::Socket, "select (write) failed: " + std::to_string(waitError));
                return Io::Failed;
            }
            continue;
        }
        if (isPeerGone(error)) { ++clientGone_; return Io::ClientGone; }
        fault(Fault::Socket, "send failed: " + std::to_string(error));
        return Io::Failed;
    }
    return Io::Done;
}

LocalChatLoopbackServer::Io LocalChatLoopbackServer::holdUntilReleasedOrGone(SOCKET client)
{
    const auto deadline = Clock::now() + std::chrono::milliseconds(options_.holdBudgetMs);
    for (;;) {
        int tokens = releaseTokens_.load();
        if (tokens > 0 && releaseTokens_.compare_exchange_strong(tokens, tokens - 1)) return Io::Done;
        if (stopping_.load()) { ++stopInterrupts_; return Io::Stopped; }
        if (Clock::now() >= deadline) {
            fault(Fault::HoldDeadline, "a held reply was neither released nor abandoned by the client");
            return Io::DeadlineHit;
        }
        const Wait wait = waitSocket(client, false);
        if (wait == Wait::Failed) {
            const int error = WSAGetLastError();
            if (isPeerGone(error)) { ++clientGone_; return Io::ClientGone; }
            fault(Fault::Socket, "select (hold) failed: " + std::to_string(error));
            return Io::Failed;
        }
        if (wait == Wait::Slice) continue;
        char scratch[256];
        const int count = ::recv(client, scratch, sizeof(scratch), 0);
        if (count == 0) { ++clientGone_; return Io::ClientGone; }           // the client closed: its own cancellation
        if (count < 0) {
            const int error = WSAGetLastError();
            if (error == WSAEWOULDBLOCK) continue;
            if (isPeerGone(error)) { ++clientGone_; return Io::ClientGone; }   // a reset: also an abort
            fault(Fault::Socket, "recv (hold) failed: " + std::to_string(error));
            return Io::Failed;
        }
    }
}

void LocalChatLoopbackServer::handle(SOCKET client)
{
    u_long nonBlocking = 1;
    if (::ioctlsocket(client, FIONBIO, &nonBlocking) != 0) {
        fault(Fault::Socket, "ioctlsocket(FIONBIO) on a client failed: " + std::to_string(WSAGetLastError()));
        return;
    }
    ChatCapturedRequest request;
    if (readRequest(client, request) != Io::Done) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        captured_.push_back(std::move(request));
    }
    const int index = requests_.fetch_add(1);   // the barrier: the capture above is already visible
    const ChatReply& reply = replies_[static_cast<std::size_t>(index) < replies_.size()
                                          ? static_cast<std::size_t>(index) : replies_.size() - 1];
    if (reply.holdUntilReleased && holdUntilReleasedOrGone(client) != Io::Done) return;
    if (!reply.bytes.empty()) {
        if (sendAll(client, reply.bytes) != Io::Done) return;
        ++repliesSent_;
    }
}

} // namespace ai::testing

#endif // _WIN32
