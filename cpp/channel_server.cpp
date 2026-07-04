// Standalone C++17 port of python/channel_server.py.
//
// Protocol:
//   PUB <channel>\n
//   <raw bytes until disconnect>
//
//   SUB <channel>\n
//   SWITCH <channel>\n may be sent later on the same subscriber socket
//
// The server retains one page per channel. A publisher pause longer than --gap
// seconds clears the retained page before appending the next received bytes.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <deque>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "Ws2_32.lib")
using socket_t = SOCKET;
static constexpr socket_t invalid_socket_value = INVALID_SOCKET;
#else
#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
using socket_t = int;
static constexpr socket_t invalid_socket_value = -1;
#endif

namespace {

constexpr double DEFAULT_GAP_SECONDS = 2.0;
constexpr int DEFAULT_INSPECTOR_PORT = 9001;
constexpr std::size_t MAX_COMMAND_LINE = 4096;
constexpr std::size_t PUBLISH_READ_SIZE = 4096;
constexpr std::size_t SUBSCRIBER_QUEUE_LIMIT = 256;
constexpr std::size_t HTTP_READ_LIMIT = 8192;

using clock_type = std::chrono::steady_clock;

void close_socket(socket_t s) {
    if (s == invalid_socket_value) {
        return;
    }
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

bool send_all(socket_t s, const char* data, std::size_t size) {
    while (size > 0) {
        int sent = send(s, data, static_cast<int>(size), 0);
        if (sent <= 0) {
            return false;
        }
        data += sent;
        size -= static_cast<std::size_t>(sent);
    }
    return true;
}

bool send_all(socket_t s, const std::string& text) {
    return send_all(s, text.data(), text.size());
}

bool send_all(socket_t s, const std::vector<char>& data) {
    return data.empty() || send_all(s, data.data(), data.size());
}

std::string trim_ascii(std::string value) {
    auto is_space = [](unsigned char ch) { return std::isspace(ch) != 0; };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), [&](char ch) {
        return !is_space(static_cast<unsigned char>(ch));
    }));
    value.erase(std::find_if(value.rbegin(), value.rend(), [&](char ch) {
        return !is_space(static_cast<unsigned char>(ch));
    }).base(), value.end());
    return value;
}

std::string html_escape(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        switch (ch) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#x27;"; break;
        default: out += ch; break;
        }
    }
    return out;
}

bool is_unreserved_url_char(unsigned char ch) {
    return std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~';
}

std::string url_quote(const std::string& text) {
    std::ostringstream out;
    out << std::uppercase << std::hex;
    for (unsigned char ch : text) {
        if (is_unreserved_url_char(ch)) {
            out << static_cast<char>(ch);
        } else {
            out << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(ch);
        }
    }
    return out.str();
}

int hex_value(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

std::string url_unquote(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            int hi = hex_value(text[i + 1]);
            int lo = hex_value(text[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(text[i] == '+' ? ' ' : text[i]);
    }
    return out;
}

std::string format_age(const std::optional<double>& seconds) {
    if (!seconds) {
        return "never";
    }
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << *seconds << "s ago";
    return out.str();
}

struct Subscriber {
    explicit Subscriber(socket_t socket) : sock(socket) {}

    socket_t sock;
    bool closed = false;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::optional<std::vector<char>>> queue;

    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            closed = true;
            queue.clear();
            queue.push_back(std::nullopt);
        }
        cv.notify_one();
    }

    bool enqueue(const std::vector<char>& data) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closed || queue.size() >= SUBSCRIBER_QUEUE_LIMIT) {
                closed = true;
                queue.clear();
                queue.push_back(std::nullopt);
                cv.notify_one();
                return false;
            }
            queue.push_back(data);
        }
        cv.notify_one();
        return true;
    }

    void replace_queue(const std::vector<std::vector<char>>& items) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closed) {
                return;
            }
            queue.clear();
            for (const auto& item : items) {
                if (!item.empty()) {
                    queue.push_back(item);
                }
            }
        }
        cv.notify_one();
    }

    std::optional<std::vector<char>> wait_pop() {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [&] { return !queue.empty(); });
        auto item = std::move(queue.front());
        queue.pop_front();
        return item;
    }
};

struct Channel {
    explicit Channel(std::string channel_name) : name(std::move(channel_name)) {}

    std::string name;
    std::vector<char> retained;
    std::vector<std::weak_ptr<Subscriber>> subscribers;
    bool publisher_active = false;
    std::optional<clock_type::time_point> last_publish_time;

    bool should_start_new_page(clock_type::time_point now, double gap_seconds) const {
        if (!last_publish_time) {
            return false;
        }
        std::chrono::duration<double> age = now - *last_publish_time;
        return age.count() > gap_seconds;
    }

    bool append_published_data(const std::vector<char>& data,
                               clock_type::time_point now,
                               double gap_seconds) {
        bool new_page = should_start_new_page(now, gap_seconds);
        if (new_page) {
            retained.clear();
        }
        retained.insert(retained.end(), data.begin(), data.end());
        last_publish_time = now;
        return new_page;
    }
};

struct ChannelSummary {
    std::string name;
    std::size_t retained_bytes = 0;
    std::size_t subscriber_count = 0;
    bool publisher_active = false;
    std::optional<double> seconds_since_publish;
};

struct ChannelDetail : ChannelSummary {
    std::vector<char> retained;
};

class ChannelPageServer {
public:
    ChannelPageServer(double gap_seconds, bool send_greeting)
        : gap_seconds_(gap_seconds), send_greeting_(send_greeting) {}

    void handle_client(socket_t client) {
        try {
            std::string line;
            if (!read_line(client, line)) {
                return;
            }
            if (line.size() > MAX_COMMAND_LINE) {
                write_error(client, "command line too long");
                return;
            }

            auto [command, channel_name] = parse_command(line);
            auto channel = get_or_create_channel(channel_name);
            if (command == "PUB") {
                handle_publisher(client, channel);
            } else if (command == "SUB") {
                handle_subscriber(client, channel);
            } else {
                write_error(client, "SWITCH is only valid on subscriber sockets");
            }
        } catch (const std::exception& exc) {
            write_error(client, exc.what());
        }
    }

    std::vector<ChannelSummary> inspect_channels() {
        std::lock_guard<std::mutex> lock(mutex_);
        prune_closed_subscribers_locked();
        std::vector<ChannelSummary> summaries;
        for (const auto& [name, channel] : channels_) {
            summaries.push_back(make_summary_locked(*channel));
        }
        return summaries;
    }

    std::optional<ChannelDetail> inspect_channel(const std::string& name) {
        std::lock_guard<std::mutex> lock(mutex_);
        prune_closed_subscribers_locked();
        auto found = channels_.find(name);
        if (found == channels_.end()) {
            return std::nullopt;
        }
        ChannelDetail detail;
        static_cast<ChannelSummary&>(detail) = make_summary_locked(*found->second);
        detail.retained = found->second->retained;
        return detail;
    }

private:
    std::shared_ptr<Channel> get_or_create_channel(const std::string& name) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& slot = channels_[name];
        if (!slot) {
            slot = std::make_shared<Channel>(name);
            std::cout << "created channel=" << name << "\n";
        }
        return slot;
    }

    static bool read_line(socket_t sock, std::string& line) {
        line.clear();
        char ch = 0;
        while (line.size() <= MAX_COMMAND_LINE) {
            int received = recv(sock, &ch, 1, 0);
            if (received <= 0) {
                return !line.empty();
            }
            line.push_back(ch);
            if (ch == '\n') {
                return true;
            }
        }
        return true;
    }

    static std::pair<std::string, std::string> parse_command(const std::string& line) {
        std::istringstream in(trim_ascii(line));
        std::string command;
        std::string channel_name;
        std::string extra;
        if (!(in >> command >> channel_name) || (in >> extra)) {
            throw std::runtime_error("usage: PUB channel, SUB channel, or SWITCH channel");
        }
        std::transform(command.begin(), command.end(), command.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
        if (command != "PUB" && command != "SUB" && command != "SWITCH") {
            throw std::runtime_error("command must be PUB, SUB, or SWITCH");
        }
        if (channel_name.empty()) {
            throw std::runtime_error("channel name may not be empty");
        }
        for (unsigned char ch : channel_name) {
            if (std::isspace(ch)) {
                throw std::runtime_error("channel name may not contain whitespace");
            }
        }
        return {command, channel_name};
    }

    void handle_publisher(socket_t client, const std::shared_ptr<Channel>& channel) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (channel->publisher_active) {
                write_error(client, "channel already has an active publisher");
                return;
            }
            channel->publisher_active = true;
        }

        if (send_greeting_) {
            std::ostringstream greeting;
            greeting << "OK publishing channel=" << channel->name
                     << " gap_seconds=" << std::fixed << std::setprecision(3)
                     << gap_seconds_ << "\n";
            if (!send_all(client, greeting.str())) {
                finish_publisher(channel);
                return;
            }
        }

        std::cout << "publisher started channel=" << channel->name << "\n";
        std::vector<char> buffer(PUBLISH_READ_SIZE);
        while (true) {
            int received = recv(client, buffer.data(), static_cast<int>(buffer.size()), 0);
            if (received <= 0) {
                break;
            }

            std::vector<char> data(buffer.begin(), buffer.begin() + received);
            auto now = clock_type::now();
            std::vector<std::shared_ptr<Subscriber>> subscribers;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                bool new_page = channel->append_published_data(data, now, gap_seconds_);
                if (new_page) {
                    std::cout << "new retained page channel=" << channel->name << "\n";
                }
                prune_closed_subscribers_locked();
                for (auto it = channel->subscribers.begin(); it != channel->subscribers.end();) {
                    if (auto subscriber = it->lock()) {
                        subscribers.push_back(subscriber);
                        ++it;
                    } else {
                        it = channel->subscribers.erase(it);
                    }
                }
            }

            for (const auto& subscriber : subscribers) {
                if (!subscriber->enqueue(data)) {
                    subscriber->close();
                }
            }
        }

        finish_publisher(channel);
    }

    void finish_publisher(const std::shared_ptr<Channel>& channel) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            channel->publisher_active = false;
        }
        std::cout << "publisher stopped channel=" << channel->name << "\n";
    }

    void handle_subscriber(socket_t client, const std::shared_ptr<Channel>& channel) {
        auto subscriber = std::make_shared<Subscriber>(client);
        std::vector<char> retained;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            retained = channel->retained;
            channel->subscribers.push_back(subscriber);
        }

        std::cout << "subscriber started channel=" << channel->name
                  << " retained_bytes=" << retained.size() << "\n";

        bool ok = true;
        if (send_greeting_) {
            std::ostringstream greeting;
            greeting << "OK subscribed channel=" << channel->name
                     << " retained_bytes=" << retained.size()
                     << " gap_seconds=" << std::fixed << std::setprecision(3)
                     << gap_seconds_ << "\n";
            ok = send_all(client, greeting.str());
        }
        if (ok && !retained.empty()) {
            ok = send_all(client, retained);
        }

        if (ok) {
            std::thread([this, subscriber] {
                while (true) {
                    std::string line;
                    if (!read_line(subscriber->sock, line)) {
                        subscriber->close();
                        return;
                    }
                    if (line.size() > MAX_COMMAND_LINE) {
                        subscriber->close();
                        return;
                    }
                    try {
                        auto [command, channel_name] = parse_command(line);
                        if (command != "SWITCH") {
                            subscriber->close();
                            return;
                        }
                        switch_subscriber(subscriber, channel_name);
                    } catch (const std::exception&) {
                        subscriber->close();
                        return;
                    }
                }
            }).detach();
        }

        while (ok) {
            auto item = subscriber->wait_pop();
            if (!item) {
                break;
            }
            ok = send_all(client, *item);
        }

        subscriber->close();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& [_, item] : channels_) {
                item->subscribers.erase(
                    std::remove_if(item->subscribers.begin(), item->subscribers.end(),
                                   [&](const std::weak_ptr<Subscriber>& weak) {
                                       auto locked = weak.lock();
                                       return !locked || locked == subscriber || locked->closed;
                                   }),
                    item->subscribers.end());
            }
        }
        std::cout << "subscriber stopped channel=" << channel->name << "\n";
    }

    void switch_subscriber(const std::shared_ptr<Subscriber>& subscriber,
                           const std::string& channel_name) {
        std::shared_ptr<Channel> channel;
        std::vector<char> retained;
        std::size_t retained_size = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& [_, item] : channels_) {
                item->subscribers.erase(
                    std::remove_if(item->subscribers.begin(), item->subscribers.end(),
                                   [&](const std::weak_ptr<Subscriber>& weak) {
                                       auto locked = weak.lock();
                                       return !locked || locked == subscriber || locked->closed;
                                   }),
                    item->subscribers.end());
            }

            auto& slot = channels_[channel_name];
            if (!slot) {
                slot = std::make_shared<Channel>(channel_name);
                std::cout << "created channel=" << channel_name << "\n";
            }
            channel = slot;
            retained = channel->retained;
            retained_size = retained.size();

            std::vector<std::vector<char>> items;
            if (send_greeting_) {
                std::ostringstream greeting;
                greeting << "OK subscribed channel=" << channel->name
                         << " retained_bytes=" << retained.size()
                         << " gap_seconds=" << std::fixed << std::setprecision(3)
                         << gap_seconds_ << "\n";
                std::string text = greeting.str();
                items.emplace_back(text.begin(), text.end());
            }
            if (!retained.empty()) {
                items.push_back(std::move(retained));
            }
            subscriber->replace_queue(items);
            channel->subscribers.push_back(subscriber);
        }

        std::cout << "subscriber switched channel=" << channel->name
                  << " retained_bytes=" << retained_size << "\n";
    }

    static void write_error(socket_t client, const std::string& message) {
        send_all(client, "ERR " + message + "\n");
    }

    void prune_closed_subscribers_locked() {
        for (auto& [_, channel] : channels_) {
            channel->subscribers.erase(
                std::remove_if(channel->subscribers.begin(), channel->subscribers.end(),
                               [](const std::weak_ptr<Subscriber>& weak) {
                                   auto subscriber = weak.lock();
                                   return !subscriber || subscriber->closed;
                               }),
                channel->subscribers.end());
        }
    }

    ChannelSummary make_summary_locked(const Channel& channel) const {
        ChannelSummary summary;
        summary.name = channel.name;
        summary.retained_bytes = channel.retained.size();
        summary.subscriber_count = channel.subscribers.size();
        summary.publisher_active = channel.publisher_active;
        if (channel.last_publish_time) {
            std::chrono::duration<double> age = clock_type::now() - *channel.last_publish_time;
            summary.seconds_since_publish = std::max(0.0, age.count());
        }
        return summary;
    }

    double gap_seconds_;
    bool send_greeting_;
    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<Channel>> channels_;
};

std::string render_page(const std::string& title, const std::string& body) {
    return "<!doctype html>\n"
           "<html lang=\"en\">\n"
           "<head>\n"
           "  <meta charset=\"utf-8\">\n"
           "  <meta http-equiv=\"refresh\" content=\"2\">\n"
           "  <meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
           "  <title>" + html_escape(title) + " - Channel Inspector</title>\n"
           "  <style>\n"
           "    :root { color-scheme: light; font-family: Arial, sans-serif; }\n"
           "    body { margin: 0; background: #f5f7fa; color: #17212b; }\n"
           "    header { background: #18354f; color: white; padding: 16px 22px; }\n"
           "    main { max-width: 1120px; margin: 0 auto; padding: 22px; }\n"
           "    h1 { margin: 0; font-size: 22px; }\n"
           "    h2 { margin: 0 0 14px; font-size: 19px; }\n"
           "    a { color: #0a638d; }\n"
           "    table { width: 100%; border-collapse: collapse; background: white; box-shadow: 0 1px 4px rgba(20,35,50,.12); }\n"
           "    th, td { text-align: left; padding: 10px; border-bottom: 1px solid #d9e1e8; vertical-align: top; }\n"
           "    th { background: #e8eef4; font-size: 13px; }\n"
           "    .button { display: inline-block; border: 0; background: #0a638d; color: white; padding: 8px 11px; border-radius: 6px; text-decoration: none; font-size: 14px; }\n"
           "    .secondary { background: #52616f; }\n"
           "    .empty, .panel { background: white; padding: 16px; box-shadow: 0 1px 4px rgba(20,35,50,.12); }\n"
           "    .meta { display: flex; gap: 14px; flex-wrap: wrap; margin: 0 0 14px; color: #425365; font-size: 14px; }\n"
           "    pre { margin: 0; padding: 14px; overflow: auto; background: #111820; color: #e9f0f7; min-height: 180px; white-space: pre-wrap; word-break: break-word; }\n"
           "  </style>\n"
           "</head>\n"
           "<body><header><h1>Channel Inspector</h1></header><main>" + body + "</main></body>\n"
           "</html>";
}

std::string render_channel_list(const std::vector<ChannelSummary>& channels) {
    if (channels.empty()) {
        return render_page("Channels", "<h2>Active Channels</h2><div class=\"empty\">No channels have been created yet.</div>");
    }

    std::ostringstream rows;
    for (const auto& channel : channels) {
        rows << "<tr>\n"
             << "  <td>" << html_escape(channel.name) << "</td>\n"
             << "  <td>" << channel.retained_bytes << "</td>\n"
             << "  <td>" << channel.subscriber_count << "</td>\n"
             << "  <td>" << (channel.publisher_active ? "yes" : "no") << "</td>\n"
             << "  <td>" << format_age(channel.seconds_since_publish) << "</td>\n"
             << "  <td><a class=\"button\" href=\"/channel/" << url_quote(channel.name) << "\">View contents</a></td>\n"
             << "</tr>";
    }

    return render_page("Channels",
        "<h2>Active Channels</h2>\n"
        "<table><thead><tr><th>Name</th><th>Retained Bytes</th><th>Subscribers</th>"
        "<th>Publishing</th><th>Last Publish</th><th>Contents</th></tr></thead><tbody>" +
        rows.str() + "</tbody></table>");
}

std::string render_channel_contents(const ChannelDetail& channel) {
    std::string retained_text(channel.retained.begin(), channel.retained.end());
    std::ostringstream body;
    body << "<p><a class=\"button secondary\" href=\"/\">Back to channels</a></p>\n"
         << "<h2>" << html_escape(channel.name) << "</h2>\n"
         << "<div class=\"meta\">"
         << "<span>" << channel.retained.size() << " retained byte(s)</span>"
         << "<span>" << channel.subscriber_count << " subscriber(s)</span>"
         << "<span>publishing: " << (channel.publisher_active ? "yes" : "no") << "</span>"
         << "<span>last publish: " << format_age(channel.seconds_since_publish) << "</span>"
         << "</div>\n"
         << "<pre>" << html_escape(retained_text) << "</pre>";
    return render_page(channel.name, body.str());
}

std::string render_not_found(const std::string& path) {
    return render_page("Not Found",
        "<p><a class=\"button secondary\" href=\"/\">Back to channels</a></p>"
        "<div class=\"empty\">No inspector page exists for " + html_escape(path) + ".</div>");
}

void write_http_response(socket_t client,
                         int status,
                         const std::string& reason,
                         const std::string& body,
                         const std::string& content_type = "text/html; charset=utf-8") {
    std::ostringstream response;
    response << "HTTP/1.1 " << status << ' ' << reason << "\r\n"
             << "Content-Type: " << content_type << "\r\n"
             << "Content-Length: " << body.size() << "\r\n"
             << "Cache-Control: no-store, no-cache, must-revalidate, max-age=0\r\n"
             << "Pragma: no-cache\r\n"
             << "Expires: 0\r\n"
             << "Connection: close\r\n\r\n"
             << body;
    send_all(client, response.str());
}

void handle_inspector_client(ChannelPageServer& server, socket_t client) {
    std::string request;
    request.reserve(1024);
    char ch = 0;
    while (request.size() <= HTTP_READ_LIMIT) {
        int received = recv(client, &ch, 1, 0);
        if (received <= 0) {
            return;
        }
        request.push_back(ch);
        if (request.size() >= 4 && request.substr(request.size() - 4) == "\r\n\r\n") {
            break;
        }
    }
    if (request.size() > HTTP_READ_LIMIT) {
        write_http_response(client, 431, "Request Header Fields Too Large", "request too large\n", "text/plain; charset=utf-8");
        return;
    }

    std::string request_line = request.substr(0, request.find("\r\n"));
    std::istringstream line(request_line);
    std::string method;
    std::string target;
    line >> method >> target;
    if (method.empty() || target.empty()) {
        write_http_response(client, 400, "Bad Request", "bad request\n", "text/plain; charset=utf-8");
        return;
    }
    if (method != "GET") {
        write_http_response(client, 405, "Method Not Allowed", "GET only\n", "text/plain; charset=utf-8");
        return;
    }

    std::string path = target.substr(0, target.find('?'));
    if (path == "/") {
        write_http_response(client, 200, "OK", render_channel_list(server.inspect_channels()));
        return;
    }
    const std::string prefix = "/channel/";
    if (path.rfind(prefix, 0) == 0) {
        std::string name = url_unquote(path.substr(prefix.size()));
        auto channel = server.inspect_channel(name);
        if (!channel) {
            write_http_response(client, 404, "Not Found", render_not_found(path));
            return;
        }
        write_http_response(client, 200, "OK", render_channel_contents(*channel));
        return;
    }
    write_http_response(client, 404, "Not Found", render_not_found(path));
}

socket_t make_listening_socket(const std::string& host, int port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    addrinfo* raw_results = nullptr;
    std::string port_text = std::to_string(port);
    const char* node = host.empty() ? nullptr : host.c_str();
    int rc = getaddrinfo(node, port_text.c_str(), &hints, &raw_results);
    if (rc != 0) {
        throw std::runtime_error("getaddrinfo failed for " + host + ":" + port_text);
    }
    std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> results(raw_results, freeaddrinfo);

    for (addrinfo* item = results.get(); item != nullptr; item = item->ai_next) {
        socket_t sock = socket(item->ai_family, item->ai_socktype, item->ai_protocol);
        if (sock == invalid_socket_value) {
            continue;
        }

        int yes = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));

        if (bind(sock, item->ai_addr, static_cast<int>(item->ai_addrlen)) == 0 &&
            listen(sock, SOMAXCONN) == 0) {
            return sock;
        }
        close_socket(sock);
    }

    throw std::runtime_error("could not bind " + host + ":" + port_text);
}

void accept_loop(socket_t listener, const std::string& label, const std::function<void(socket_t)>& handler) {
    std::cout << label << " listening\n";
    while (true) {
        socket_t client = accept(listener, nullptr, nullptr);
        if (client == invalid_socket_value) {
            continue;
        }
        std::thread([client, handler] {
            handler(client);
            close_socket(client);
        }).detach();
    }
}

struct Args {
    std::string host = "0.0.0.0";
    int port = 9000;
    std::string http_host = "0.0.0.0";
    int http_port = DEFAULT_INSPECTOR_PORT;
    bool http_inspector = true;
    double gap_seconds = DEFAULT_GAP_SECONDS;
    bool send_greeting = true;
};

int parse_port(const std::string& value) {
    int port = std::stoi(value);
    if (port < 1 || port > 65535) {
        throw std::runtime_error("port must be in range 1..65535");
    }
    return port;
}

Args parse_args(int argc, char** argv) {
    Args args;
    for (int i = 1; i < argc; ++i) {
        std::string option = argv[i];
        auto need_value = [&](const std::string& name) -> std::string {
            if (i + 1 >= argc) {
                throw std::runtime_error(name + " requires a value");
            }
            return argv[++i];
        };

        if (option == "--host") {
            args.host = need_value(option);
        } else if (option == "--port") {
            args.port = parse_port(need_value(option));
        } else if (option == "--http-host") {
            args.http_host = need_value(option);
        } else if (option == "--http-port") {
            args.http_port = parse_port(need_value(option));
        } else if (option == "--no-http-inspector") {
            args.http_inspector = false;
        } else if (option == "--gap") {
            args.gap_seconds = std::stod(need_value(option));
        } else if (option == "--no-greeting") {
            args.send_greeting = false;
        } else if (option == "--log") {
            (void)need_value(option);
        } else if (option == "--help" || option == "-h") {
            std::cout << "Usage: channel_server [--host HOST] [--port PORT] [--gap SECONDS]\n"
                         "                      [--http-host HOST] [--http-port PORT]\n"
                         "                      [--no-http-inspector] [--no-greeting]\n";
            std::exit(0);
        } else {
            throw std::runtime_error("unknown option: " + option);
        }
    }
    if (args.gap_seconds <= 0.0) {
        throw std::runtime_error("--gap must be > 0");
    }
    return args;
}

#ifdef _WIN32
struct WinsockRuntime {
    WinsockRuntime() {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            throw std::runtime_error("WSAStartup failed");
        }
    }
    ~WinsockRuntime() {
        WSACleanup();
    }
};
#endif

} // namespace

int main(int argc, char** argv) {
    try {
#ifdef _WIN32
        WinsockRuntime winsock;
#endif
        Args args = parse_args(argc, argv);
        ChannelPageServer server(args.gap_seconds, args.send_greeting);

        socket_t tcp_listener = make_listening_socket(args.host, args.port);
        std::cout << "serving on " << args.host << ":" << args.port
                  << " gap_seconds=" << std::fixed << std::setprecision(3)
                  << args.gap_seconds << " greeting=" << (args.send_greeting ? "true" : "false") << "\n";

        socket_t http_listener = invalid_socket_value;
        if (args.http_inspector) {
            http_listener = make_listening_socket(args.http_host, args.http_port);
            std::cout << "HTTP inspector serving on " << args.http_host << ":" << args.http_port << "\n";
        }

        std::vector<std::thread> threads;
        threads.emplace_back([&] {
            accept_loop(tcp_listener, "TCP channel server", [&](socket_t client) {
                server.handle_client(client);
            });
        });

        if (args.http_inspector) {
            threads.emplace_back([&] {
                accept_loop(http_listener, "HTTP inspector", [&](socket_t client) {
                    handle_inspector_client(server, client);
                });
            });
        }

        for (auto& thread : threads) {
            thread.join();
        }
        close_socket(tcp_listener);
        close_socket(http_listener);
        return 0;
    } catch (const std::exception& exc) {
        std::cerr << "error: " << exc.what() << "\n";
        return 1;
    }
}
