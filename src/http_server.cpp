#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cctype>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr std::size_t kMaxRequestLine = 8 * 1024;
constexpr std::size_t kMaxHeaderLine = 8 * 1024;
constexpr std::size_t kMaxHeaderBytes = 32 * 1024;
constexpr int kMaxRequestsPerConnection = 100;
constexpr int kKeepAliveTimeoutSeconds = 5;
constexpr std::size_t kCopyBufferSize = 16 * 1024;

std::atomic<int> g_listener{-1};
std::atomic<bool> g_running{true};

void handleSignal(int) {
    g_running.store(false);
    const int listener = g_listener.exchange(-1);
    if (listener >= 0) {
        close(listener);
    }
}

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::string trim(std::string value) {
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return {};
    }
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

bool endsWith(const std::string& value, std::string_view suffix) {
    return value.size() >= suffix.size()
        && value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool isTokenCharacter(unsigned char ch) {
    if (ch <= 32 || ch >= 127) {
        return false;
    }
    constexpr std::string_view separators = "()<>@,;:\\\"/[]?={}";
    return separators.find(static_cast<char>(ch)) == std::string_view::npos;
}

struct Request {
    std::string method;
    std::string target;
    std::string version;
    std::map<std::string, std::string> headers;
};

class BadRequest : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class SocketReader {
public:
    explicit SocketReader(int socket) : socket_(socket) {}

    std::optional<std::string> readLine(std::size_t limit) {
        std::string line;
        while (true) {
            if (position_ == available_) {
                const ssize_t count = recv(socket_, buffer_.data(), buffer_.size(), 0);
                if (count < 0 && errno == EINTR) {
                    continue;
                }
                if (count < 0) {
                    throw std::runtime_error(std::string("recv: ") + std::strerror(errno));
                }
                if (count == 0) {
                    if (line.empty()) {
                        return std::nullopt;
                    }
                    throw BadRequest("Unexpected end of line.");
                }
                position_ = 0;
                available_ = static_cast<std::size_t>(count);
            }

            const char ch = buffer_[position_++];
            if (ch == '\n') {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                return line;
            }
            if (line.size() >= limit) {
                throw BadRequest("Request line or header is too long.");
            }
            line.push_back(ch);
        }
    }

private:
    int socket_;
    std::array<char, 4096> buffer_{};
    std::size_t position_ = 0;
    std::size_t available_ = 0;
};

Request readRequest(SocketReader& reader) {
    auto requestLine = reader.readLine(kMaxRequestLine);
    if (!requestLine) {
        throw BadRequest("No request");
    }

    const auto firstSpace = requestLine->find(' ');
    const auto secondSpace = firstSpace == std::string::npos
                                 ? std::string::npos
                                 : requestLine->find(' ', firstSpace + 1);
    if (firstSpace == std::string::npos || secondSpace == std::string::npos
        || firstSpace == 0 || secondSpace == firstSpace + 1
        || requestLine->find(' ', secondSpace + 1) != std::string::npos
        || secondSpace + 1 >= requestLine->size()) {
        throw BadRequest("Malformed request line.");
    }

    Request request{
        requestLine->substr(0, firstSpace),
        requestLine->substr(firstSpace + 1, secondSpace - firstSpace - 1),
        requestLine->substr(secondSpace + 1),
        {},
    };
    std::size_t headerBytes = requestLine->size();
    while (true) {
        auto line = reader.readLine(kMaxHeaderLine);
        if (!line) {
            throw BadRequest("Unexpected end of headers.");
        }
        headerBytes += line->size() + 2;
        if (headerBytes > kMaxHeaderBytes) {
            throw BadRequest("Headers are too large.");
        }
        if (line->empty()) {
            break;
        }
        const auto colon = line->find(':');
        if (colon == std::string::npos || colon == 0) {
            throw BadRequest("Malformed header.");
        }
        std::string name = line->substr(0, colon);
        if (!std::all_of(name.begin(), name.end(), [](unsigned char ch) {
                return isTokenCharacter(ch);
            })) {
            throw BadRequest("Invalid header name.");
        }
        name = lower(std::move(name));
        const std::string value = trim(line->substr(colon + 1));
        auto [it, inserted] = request.headers.emplace(name, value);
        if (!inserted) {
            it->second += "," + value;
        }
    }
    return request;
}

bool hasToken(const std::string& value, std::string_view expected) {
    std::istringstream tokens(value);
    std::string token;
    while (std::getline(tokens, token, ',')) {
        if (lower(trim(token)) == expected) {
            return true;
        }
    }
    return false;
}

bool wantsKeepAlive(const Request& request) {
    const auto it = request.headers.find("connection");
    const std::string connection = it == request.headers.end() ? "" : it->second;
    if (hasToken(connection, "close")) {
        return false;
    }
    return request.version == "HTTP/1.1" || hasToken(connection, "keep-alive");
}

std::string contentType(const fs::path& file) {
    const std::string name = lower(file.filename().string());
    if (endsWith(name, ".html") || endsWith(name, ".htm")) return "text/html; charset=utf-8";
    if (endsWith(name, ".css")) return "text/css; charset=utf-8";
    if (endsWith(name, ".js")) return "text/javascript; charset=utf-8";
    if (endsWith(name, ".json")) return "application/json; charset=utf-8";
    if (endsWith(name, ".txt")) return "text/plain; charset=utf-8";
    if (endsWith(name, ".svg")) return "image/svg+xml";
    if (endsWith(name, ".png")) return "image/png";
    if (endsWith(name, ".jpg") || endsWith(name, ".jpeg")) return "image/jpeg";
    if (endsWith(name, ".gif")) return "image/gif";
    return "application/octet-stream";
}

bool sendAll(int socket, const char* data, std::size_t length) {
    while (length > 0) {
#ifdef MSG_NOSIGNAL
        const ssize_t sent = send(socket, data, length, MSG_NOSIGNAL);
#else
        const ssize_t sent = send(socket, data, length, 0);
#endif
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent <= 0) {
            return false;
        }
        data += sent;
        length -= static_cast<std::size_t>(sent);
    }
    return true;
}

bool writeResponseHeaders(int socket, int status, const std::string& reason,
                          const std::string& type, std::uintmax_t length,
                          bool keepAlive, int remaining) {
    std::ostringstream headers;
    headers << "HTTP/1.1 " << status << ' ' << reason << "\r\n"
            << "Content-Type: " << type << "\r\n"
            << "Content-Length: " << length << "\r\n"
            << "Connection: " << (keepAlive ? "keep-alive" : "close") << "\r\n";
    if (keepAlive) {
        headers << "Keep-Alive: timeout=" << kKeepAliveTimeoutSeconds
                << ", max=" << remaining << "\r\n";
    }
    headers << "X-Content-Type-Options: nosniff\r\n\r\n";
    const std::string data = headers.str();
    return sendAll(socket, data.data(), data.size());
}

void sendError(int socket, int status, const std::string& reason, const std::string& message,
               bool head, bool keepAlive = false, int remaining = 0) {
    const std::string body = message + "\n";
    if (!writeResponseHeaders(socket, status, reason, "text/plain; charset=utf-8",
                              body.size(), keepAlive, remaining)) {
        return;
    }
    if (!head) {
        sendAll(socket, body.data(), body.size());
    }
}

int hexDigit(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

std::string decodePath(std::string_view path) {
    std::string decoded;
    decoded.reserve(path.size());
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (path[i] != '%') {
            decoded.push_back(path[i]);
            continue;
        }
        if (i + 2 >= path.size()) {
            throw BadRequest("Invalid URL encoding.");
        }
        const int high = hexDigit(path[i + 1]);
        const int lowDigit = hexDigit(path[i + 2]);
        if (high < 0 || lowDigit < 0) {
            throw BadRequest("Invalid URL encoding.");
        }
        const char decodedChar = static_cast<char>((high << 4) | lowDigit);
        if (decodedChar == '\0') {
            throw BadRequest("Invalid URL encoding.");
        }
        decoded.push_back(decodedChar);
        i += 2;
    }
    return decoded;
}

void serveFile(int socket, const Request& request, const fs::path& root,
               bool keepAlive, int remaining) {
    const bool head = request.method == "HEAD";
    const auto query = request.target.find_first_of("?#");
    const std::string rawPath = request.target.substr(0, query);
    if (rawPath.empty() || rawPath.front() != '/' || request.target.find("://") != std::string::npos) {
        sendError(socket, 400, "Bad Request", "Only origin-form request targets are supported.", head);
        return;
    }

    fs::path requested;
    fs::path file;
    try {
        const std::string decoded = decodePath(rawPath);
        requested = (root / decoded.substr(1)).lexically_normal();
        const fs::path relative = requested.lexically_relative(root);
        if (relative.empty() || relative.is_absolute()
            || (!relative.empty() && *relative.begin() == "..")) {
            sendError(socket, 403, "Forbidden", "Path is outside the document root.", head);
            return;
        }
        file = fs::canonical(requested);
        const fs::path canonicalRelative = file.lexically_relative(root);
        if (canonicalRelative.empty() || canonicalRelative.is_absolute()
            || (!canonicalRelative.empty() && *canonicalRelative.begin() == "..")) {
            sendError(socket, 403, "Forbidden", "Path is outside the document root.", head);
            return;
        }
        if (fs::is_directory(file)) {
            file = fs::canonical(file / "index.html");
            const fs::path indexRelative = file.lexically_relative(root);
            if (indexRelative.empty() || indexRelative.is_absolute()
                || (!indexRelative.empty() && *indexRelative.begin() == "..")) {
                sendError(socket, 403, "Forbidden", "Path is outside the document root.", head);
                return;
            }
        }
        if (!fs::is_regular_file(file)) {
            sendError(socket, 404, "Not Found", "The requested file was not found.",
                      head, keepAlive, remaining);
            return;
        }
    } catch (const BadRequest& error) {
        sendError(socket, 400, "Bad Request", error.what(), head);
        return;
    } catch (const fs::filesystem_error&) {
        sendError(socket, 404, "Not Found", "The requested file was not found.",
                  head, keepAlive, remaining);
        return;
    } catch (const std::exception&) {
        sendError(socket, 400, "Bad Request", "Invalid file path.", head);
        return;
    }

    std::error_code error;
    const auto length = fs::file_size(file, error);
    if (error || !writeResponseHeaders(socket, 200, "OK", contentType(file),
                                       length, keepAlive, remaining)) {
        if (error) {
            sendError(socket, 404, "Not Found", "The requested file was not found.",
                      head, keepAlive, remaining);
        }
        return;
    }
    if (head) {
        return;
    }

    std::ifstream input(file, std::ios::binary);
    if (!input) {
        return;
    }
    std::array<char, kCopyBufferSize> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0 && !sendAll(socket, buffer.data(), static_cast<std::size_t>(count))) {
            return;
        }
    }
}

void handleConnection(int socket, const fs::path& root) {
    timeval timeout{};
    timeout.tv_sec = kKeepAliveTimeoutSeconds;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    int noDelay = 1;
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof(noDelay));

    SocketReader reader(socket);
    for (int handled = 0; handled < kMaxRequestsPerConnection; ++handled) {
        Request request;
        try {
            request = readRequest(reader);
        } catch (const BadRequest& error) {
            if (std::string_view(error.what()) != "No request") {
                sendError(socket, 400, "Bad Request", error.what(), false);
            }
            return;
        } catch (const std::exception& error) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                std::cerr << "Connection read failed: " << error.what() << '\n';
            }
            return;
        }

        if (request.version != "HTTP/1.0" && request.version != "HTTP/1.1") {
            sendError(socket, 505, "HTTP Version Not Supported",
                      "Only HTTP/1.0 and HTTP/1.1 are supported.", false);
            return;
        }
        if (request.method != "GET" && request.method != "HEAD") {
            sendError(socket, 405, "Method Not Allowed", "Supported methods: GET, HEAD.", false);
            return;
        }
        const auto contentLength = request.headers.find("content-length");
        if (request.headers.find("transfer-encoding") != request.headers.end()
            || (contentLength != request.headers.end() && contentLength->second != "0")) {
            sendError(socket, 400, "Bad Request", "Request bodies are not supported.", false);
            return;
        }

        const int remaining = kMaxRequestsPerConnection - handled - 1;
        const bool keepAlive = remaining > 0 && wantsKeepAlive(request);
        serveFile(socket, request, root, keepAlive, remaining);
        if (!keepAlive) {
            return;
        }
    }
}

class ThreadPool {
public:
    ThreadPool(std::size_t threadCount, std::size_t queueLimit, fs::path root)
        : queueLimit_(queueLimit), root_(std::move(root)) {
        workers_.reserve(threadCount);
        for (std::size_t i = 0; i < threadCount; ++i) {
            workers_.emplace_back([this] { workerLoop(); });
        }
    }

    ~ThreadPool() {
        stop();
    }

    bool submit(int socket) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || queue_.size() >= queueLimit_) {
            return false;
        }
        queue_.push_back(socket);
        condition_.notify_one();
        return true;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) {
                return;
            }
            stopping_ = true;
            while (!queue_.empty()) {
                close(queue_.front());
                queue_.pop_front();
            }
        }
        condition_.notify_all();
        for (auto& worker : workers_) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        workers_.clear();
        std::lock_guard<std::mutex> lock(mutex_);
        while (!queue_.empty()) {
            close(queue_.front());
            queue_.pop_front();
        }
    }

private:
    void workerLoop() {
        while (true) {
            int socket;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                condition_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
                if (stopping_ && queue_.empty()) {
                    return;
                }
                socket = queue_.front();
                queue_.pop_front();
            }
            handleConnection(socket, root_);
            close(socket);
        }
    }

private:
    std::size_t queueLimit_;
    fs::path root_;
    std::deque<int> queue_;
    std::mutex mutex_;
    std::condition_variable condition_;
    bool stopping_ = false;
    std::vector<std::thread> workers_;
};

struct Options {
    int port = 8080;
    std::size_t threads = 4;
    std::size_t queue = 256;
    fs::path root = "public";
};

int parsePositive(const std::string& value, const std::string& option, bool allowZero = false) {
    std::size_t consumed = 0;
    long parsed;
    try {
        parsed = std::stol(value, &consumed);
    } catch (const std::exception&) {
        throw std::invalid_argument("Invalid value for " + option);
    }
    if (consumed != value.size() || parsed < (allowZero ? 0 : 1) || parsed > 65535) {
        throw std::invalid_argument("Invalid value for " + option);
    }
    return static_cast<int>(parsed);
}

Options parseOptions(int argc, char** argv) {
    Options options;
    if (options.threads == 0) {
        options.threads = 2;
    }
    for (int i = 1; i < argc; ++i) {
        const std::string option = argv[i];
        if (i + 1 >= argc) {
            throw std::invalid_argument("Missing value for " + option);
        }
        const std::string value = argv[++i];
        if (option == "--port") {
            options.port = parsePositive(value, option, true);
        } else if (option == "--threads") {
            options.threads = static_cast<std::size_t>(parsePositive(value, option));
        } else if (option == "--queue") {
            options.queue = static_cast<std::size_t>(parsePositive(value, option));
        } else if (option == "--root") {
            options.root = value;
        } else {
            throw std::invalid_argument("Unknown option: " + option);
        }
    }
    return options;
}

int runServer(const Options& options) {
    std::error_code error;
    const fs::path root = fs::canonical(options.root, error);
    if (error || !fs::is_directory(root)) {
        throw std::runtime_error("Document root is not a readable directory: " + options.root.string());
    }

    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
        throw std::runtime_error(std::string("socket: ") + std::strerror(errno));
    }
    int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(static_cast<std::uint16_t>(options.port));
    if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
        const std::string errorMessage = std::string("bind: ") + std::strerror(errno);
        close(listener);
        throw std::runtime_error(errorMessage);
    }
    if (listen(listener, 256) < 0) {
        const std::string errorMessage = std::string("listen: ") + std::strerror(errno);
        close(listener);
        throw std::runtime_error(errorMessage);
    }

    sockaddr_in boundAddress{};
    socklen_t addressLength = sizeof(boundAddress);
    if (getsockname(listener, reinterpret_cast<sockaddr*>(&boundAddress), &addressLength) < 0) {
        const std::string errorMessage = std::string("getsockname: ") + std::strerror(errno);
        close(listener);
        throw std::runtime_error(errorMessage);
    }
    g_running.store(true);
    g_listener.store(listener);
    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);

    ThreadPool workers(options.threads, options.queue, root);
    std::cout << "Listening on port " << ntohs(boundAddress.sin_port)
              << ", root=" << root << ", workers=" << options.threads
              << ", queue=" << options.queue << std::endl;

    while (g_running.load()) {
        const int client = accept(listener, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (!g_running.load() || errno == EBADF || errno == EINVAL) {
                break;
            }
            std::cerr << "accept failed: " << std::strerror(errno) << '\n';
            continue;
        }
        int noSignal = 1;
#ifdef SO_NOSIGPIPE
        setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &noSignal, sizeof(noSignal));
#endif
        if (!workers.submit(client)) {
            sendError(client, 503, "Service Unavailable",
                      "Server is busy; try again shortly.", false);
            close(client);
        }
    }

    const int currentListener = g_listener.exchange(-1);
    if (currentListener >= 0) {
        close(currentListener);
    }
    workers.stop();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return runServer(parseOptions(argc, argv));
    } catch (const std::exception& error) {
        std::cerr << "http_server: " << error.what() << '\n';
        return 1;
    }
}
