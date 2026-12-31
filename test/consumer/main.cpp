#ifdef _WIN32
#include <windows.h> // without NOMINMAX on purpose: its min/max macros must not break nghttp2.hpp
#endif
#include <nghttp2.hpp>
#include <iostream>
#include <string>

// Everything one side has to say, given to the other. In a real program: to and from a socket.
template <class From, class To>
bool pass(From& from, To& to)
{
    while (from.wantWrite()) {
        const auto bytes = from.send();
        if (!bytes) {
            std::cerr << "send: " << bytes.error().message << '\n';
            return false;
        }
        if (bytes->empty())
            break;
        if (const auto r = to.receive(*bytes); !r) {
            std::cerr << "receive: " << r.error().message << '\n';
            return false;
        }
    }
    return true;
}

int main()
{
    nghttp2::ServerHandlers onServer;
    onServer.headers = [](nghttp2::ServerSession& session, std::int32_t stream, nghttp2::Headers request) {
        const std::string* path = nghttp2::find(request, ":path");
        nghttp2::orThrow(session.respond(stream, {{":status", "200"}, {"content-type", "text/plain"}},
                                         "You asked for " + *path));
    };

    std::string answer;
    bool complete = false;
    nghttp2::ClientHandlers onClient;
    onClient.data = [&](nghttp2::ClientSession&, std::int32_t, nghttp2::span<const std::uint8_t> data) {
        answer += nghttp2::asText(data);
    };
    onClient.end = [&](nghttp2::ClientSession&, std::int32_t) { complete = true; }; // else it was cut off

    auto server = nghttp2::ServerSession::create(onServer);
    auto client = nghttp2::ClientSession::create(onClient);
    if (!server || !client)
        return 1;
    const auto stream = client->request(
        {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.org"}, {":path", "/index.html"}});
    if (!stream) {
        std::cerr << "request: " << stream.error().message << '\n';
        return 1;
    }
    while (client->wantWrite() || server->wantWrite())
        if (!pass(*client, *server) || !pass(*server, *client))
            return 1;
    std::cout << answer << '\n';
    return complete && answer == "You asked for /index.html" ? 0 : 1;
}
