#pragma once
// C++17/C++23 RAII wrapper for nghttp2 1.72.0, the HTTP/2 protocol without the network: a ClientSession and a
// ServerSession turn requests and responses into bytes and back, with C++ callables as handlers. You move the bytes.
// Errors carry NGHTTP2_ERR_* (nghttp2::errc) or an HTTP/2 error code (nghttp2::reason) as std::error_code.

#include <nghttp2/nghttp2.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace nghttp2 {

// Everything up to the first inline namespace is shared by the C++17 and C++23 variants below: one object per
// category, so error codes compare equal in a program that mixes both standards.

// What goes wrong on this side: the NGHTTP2_ERR_* codes that the functions here return.
enum class errc {
    invalid_argument = NGHTTP2_ERR_INVALID_ARGUMENT,
    stream_id_not_available = NGHTTP2_ERR_STREAM_ID_NOT_AVAILABLE, // 2^30 requests made: open a new connection
    stream_closed = NGHTTP2_ERR_STREAM_CLOSED,
    stream_closing = NGHTTP2_ERR_STREAM_CLOSING,
    invalid_stream_state = NGHTTP2_ERR_INVALID_STREAM_STATE,
    start_stream_not_allowed = NGHTTP2_ERR_START_STREAM_NOT_ALLOWED,
    invalid_state = NGHTTP2_ERR_INVALID_STATE,
    frame_size_error = NGHTTP2_ERR_FRAME_SIZE_ERROR,
    http_header = NGHTTP2_ERR_HTTP_HEADER,
    http_messaging = NGHTTP2_ERR_HTTP_MESSAGING,
    // These end the session.
    nomem = NGHTTP2_ERR_NOMEM,
    callback_failure = NGHTTP2_ERR_CALLBACK_FAILURE,
    bad_client_magic = NGHTTP2_ERR_BAD_CLIENT_MAGIC,
    flooded = NGHTTP2_ERR_FLOODED,
    too_many_continuations = NGHTTP2_ERR_TOO_MANY_CONTINUATIONS,
};

// The error codes of HTTP/2 itself (RFC 9113, section 7), which the two sides send each other in RST_STREAM and
// GOAWAY. A peer may send other numbers too.
enum class reason : std::uint32_t {
    no_error = NGHTTP2_NO_ERROR,
    protocol_error = NGHTTP2_PROTOCOL_ERROR,
    internal_error = NGHTTP2_INTERNAL_ERROR,
    flow_control_error = NGHTTP2_FLOW_CONTROL_ERROR,
    settings_timeout = NGHTTP2_SETTINGS_TIMEOUT,
    stream_closed = NGHTTP2_STREAM_CLOSED,
    frame_size_error = NGHTTP2_FRAME_SIZE_ERROR,
    refused_stream = NGHTTP2_REFUSED_STREAM, // not processed at all: safe to send again
    cancel = NGHTTP2_CANCEL,
    compression_error = NGHTTP2_COMPRESSION_ERROR,
    connect_error = NGHTTP2_CONNECT_ERROR,
    enhance_your_calm = NGHTTP2_ENHANCE_YOUR_CALM,
    inadequate_security = NGHTTP2_INADEQUATE_SECURITY,
    http_1_1_required = NGHTTP2_HTTP_1_1_REQUIRED,
};

} // namespace nghttp2

template <>
struct std::is_error_code_enum<nghttp2::errc> : std::true_type {};
template <>
struct std::is_error_code_enum<nghttp2::reason> : std::true_type {};

namespace nghttp2 {

// name() "nghttp2"; message() is nghttp2_strerror()'s text.
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "nghttp2"; }
        std::string message(int c) const override { return nghttp2_strerror(c); }
    };
    static const Category c;
    return c;
}

// name() "http2"; message() is nghttp2_http2_strerror()'s text, such as "REFUSED_STREAM".
inline const std::error_category& reasonCategory() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "http2"; }
        std::string message(int c) const override { return nghttp2_http2_strerror(static_cast<std::uint32_t>(c)); }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }
inline std::error_code make_error_code(reason r) noexcept { return {static_cast<int>(r), reasonCategory()}; }

struct Error {
    std::error_code code; // compare: e.code == nghttp2::errc::stream_closed, e.code == nghttp2::reason::cancel
    std::string message;  // what exactly is wrong, else code.message()
};

// One header line. Owns its text, so it can be kept.
struct Header {
    std::string name;       // lower case; ":method" and the like come before the others
    std::string value;
    bool sensitive = false; // never put into the compression table, here or in a proxy: for short secrets
};
using Headers = std::vector<Header>;

// The value of the first header of that name, or nullptr. The name is in lower case.
inline const std::string* find(const Headers& headers, std::string_view name) noexcept
{
    for (const Header& h : headers)
        if (h.name == name)
            return &h.value;
    return nullptr;
}

// What one side tells the other about itself; the values here are the ones sent when you set nothing.
struct Settings {
    // How many streams the peer may have open at once. Sent by a server only; C has no limit.
    std::uint32_t maxConcurrentStreams = 100;
    // How many bytes of one body the peer may send ahead of what was consumed. At most 2^31-1.
    std::uint32_t streamWindow = 65535;
    std::uint32_t maxFrameSize = 16384; // 16384 .. 16777215
    // The most memory for the headers of one message: names, values and 32 bytes for each header. A stream that
    // goes over it is reset with reason::protocol_error. C has no limit. One name or value over 65536 bytes ends
    // the whole connection, whatever is set here: C gives up reading it, with reason::compression_error.
    std::uint32_t maxHeaderListSize = 65536;
};

struct Options {
    Settings settings;
    // As Settings::streamWindow, but for all streams of the connection together.
    std::uint32_t connectionWindow = 65535;
    // false: what the data handler got counts as consumed at once, and the peer goes on sending.
    // true: the peer stops when a window is full, until you call consume(). For a reader slower than the network.
    bool manualConsume = false;
};

using Bytes = std::vector<std::uint8_t>;
using PingData = std::array<std::uint8_t, 8>;

// What a body's source did when it was asked for the next bytes.
struct Chunk {
    enum Kind { More, End, Wait, Fail };

    // It wrote `size` bytes, at least 1, and has more.
    static Chunk more(std::size_t size) { return {More, size, {}}; }
    // It wrote `size` bytes, maybe 0, and these are the last. Trailers are headers that follow the body.
    static Chunk end(std::size_t size = 0, Headers trailers = {}) { return {End, size, std::move(trailers)}; }
    // Nothing yet: it is asked again after resume(stream).
    static Chunk wait() { return {Wait, 0, {}}; }
    // The rest cannot be had: the stream is reset with reason::internal_error, so the peer sees a broken message.
    static Chunk fail() { return {Fail, 0, {}}; }

    Kind kind;
    std::size_t size;
    Headers trailers;
};

namespace shared {

struct Delete {
    void operator()(nghttp2_session* s) const noexcept { nghttp2_session_del(s); }
    void operator()(nghttp2_session_callbacks* c) const noexcept { nghttp2_session_callbacks_del(c); }
    void operator()(nghttp2_option* o) const noexcept { nghttp2_option_del(o); }
};

inline std::error_code reasonCode(std::uint32_t c) noexcept { return make_error_code(static_cast<reason>(c)); }

// The seed of C's stream table: from the clock alone a peer could guess it and make the table slow.
inline void random(std::uint8_t* out, std::size_t size) noexcept
{
    auto seed = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    try {
        std::random_device device;
        seed ^= (static_cast<std::uint64_t>(device()) << 32) ^ device();
    } catch (...) { // no source of random numbers: the clock, as C does by itself
    }
    for (std::size_t i = 0; i < size; ++i)
        out[i] = static_cast<std::uint8_t>(seed >> (i % 8 * 8));
}

enum class Kind { Request, Response, Trailers };

// Finds what makes nghttp2 on the other side reset the stream or drop a header (lib/nghttp2_http.c), and what C
// changes or refuses without telling (upper case, more than 64 KiB).
inline std::optional<Error> check(const Headers& headers, Kind kind)
{
    const auto wrong = [](errc e, const Header& h, const char* why) {
        return Error{e, "header \"" + h.name + "\": " + why};
    };
    const auto u8 = [](const std::string& s) { return reinterpret_cast<const std::uint8_t*>(s.data()); };
    const auto is = [](std::string_view a, std::string_view lower) { // ASCII, whatever the case of a
        return a.size() == lower.size() && std::equal(a.begin(), a.end(), lower.begin(), [](char x, char y) {
                   return (x >= 'A' && x <= 'Z' ? static_cast<char>(x + ('a' - 'A')) : x) == y;
               });
    };
    const auto digits = [](std::string_view s) { return s.find_first_not_of("0123456789") == s.npos; };
    const auto authority = [&](const std::string& s) { // C's check for received ones refuses user@host as well
        return !s.empty() && nghttp2_check_authority(u8(s), s.size()) && s.find('@') == s.npos;
    };

    std::optional<std::string_view> method, scheme, path, host, status, length;
    std::size_t size = 12 + 5; // C's own estimate of the largest possible size: nghttp2_hd_deflate_bound() + 5
    bool regular = false;
    bool hasAuthority = false;
    for (const Header& h : headers) {
        size += 12 + h.name.size() + h.value.size();
        const auto once = [&](std::optional<std::string_view>& seen) {
            const bool first = !seen;
            seen = h.value;
            return first;
        };
        if (!h.name.empty() && h.name[0] == ':') {
            if (regular)
                return wrong(errc::http_header, h, "the ones with a colon go before all others");
            bool valid = false;
            bool first = true;
            if (kind == Kind::Request && h.name == ":method") {
                first = once(method);
                valid = nghttp2_check_method(u8(h.value), h.value.size());
            } else if (kind == Kind::Request && h.name == ":scheme") {
                first = once(scheme);
                valid = !h.value.empty() && !digits(h.value.substr(0, 1)) &&
                        h.value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-.") ==
                            h.value.npos &&
                        h.value.find_first_of("+-.") != 0;
            } else if (kind == Kind::Request && h.name == ":path") {
                first = once(path);
                valid = !h.value.empty() && nghttp2_check_path(u8(h.value), h.value.size());
            } else if (kind == Kind::Request && h.name == ":authority") {
                first = !std::exchange(hasAuthority, true);
                valid = authority(h.value);
            } else if (kind == Kind::Response && h.name == ":status") {
                first = once(status);
                valid = h.value.size() == 3 && digits(h.value) && h.value[0] != '0' && h.value != "101";
            } else {
                return wrong(errc::http_header, h, "does not belong in this message");
            }
            if (!first)
                return wrong(errc::http_header, h, "given twice");
            if (!valid)
                return wrong(errc::http_header, h, "the value is not valid");
            continue;
        }
        regular = true;
        if (!nghttp2_check_header_name(u8(h.name), h.name.size()))
            return wrong(errc::http_header, h, "a name is made of lower case letters, digits and !#$%&'*+-.^_`|~");
        if (!nghttp2_check_header_value_rfc9113(u8(h.value), h.value.size()))
            return wrong(errc::http_header, h, "the value has a control character, or a space at its start or end");
        if (h.name == "connection" || h.name == "keep-alive" || h.name == "proxy-connection" ||
            h.name == "transfer-encoding" || h.name == "upgrade" || (h.name == "te" && !is(h.value, "trailers")))
            return wrong(errc::http_header, h, "HTTP/2 does not allow it");
        if (h.name == "host" && kind != Kind::Response) {
            if (kind == Kind::Trailers)
                return wrong(errc::http_header, h, "does not belong in trailers");
            if (!authority(h.value))
                return wrong(errc::http_header, h, "the value is not valid");
            if (!once(host))
                return wrong(errc::http_header, h, "given twice");
        }
        if (h.name == "content-length") {
            if (kind == Kind::Trailers)
                return wrong(errc::http_header, h, "does not belong in trailers");
            if (!once(length))
                return wrong(errc::http_header, h, "given twice");
            const std::string_view n = std::string_view(h.value).substr(
                std::min<std::size_t>(h.value.find_first_not_of('0'), h.value.size())); // without leading zeros
            if (h.value.empty() || !digits(h.value) || n.size() > 19 ||
                (n.size() == 19 && n > "9223372036854775807")) // 2^63-1, the largest one C takes
                return wrong(errc::http_header, h, "the value is not a size");
            if (status && ((*status)[0] == '1' || *status == "204"))
                return wrong(errc::http_header, h, "does not belong in a response without a body");
        }
    }

    if (kind == Kind::Response && !status)
        return Error{errc::http_messaging, "the response has no \":status\""};
    if (kind == Kind::Request) {
        if (method == "CONNECT") {
            if (scheme || path || !hasAuthority)
                return Error{errc::http_messaging, "a CONNECT request has only \":method\" and \":authority\""};
        } else {
            if (!method || !scheme || !path || !(hasAuthority || host))
                return Error{errc::http_messaging,
                             "a request needs \":method\", \":scheme\", \":path\" and \":authority\" (or \"host\")"};
            if ((is(*scheme, "http") || is(*scheme, "https")) && (*path)[0] != '/' &&
                !(method == "OPTIONS" && path == "*"))
                return Error{errc::http_messaging, "\":path\" does not start with a slash"};
        }
    }
    if (size > 65536)
        return Error{errc::frame_size_error, "the headers take more than 64 KiB"};
    return std::nullopt;
}

// The same headers for C, which copies them before it returns. It takes pointers to non-const, but only reads.
inline std::vector<nghttp2_nv> forC(const Headers& headers)
{
    std::vector<nghttp2_nv> nva;
    nva.reserve(headers.size());
    const auto u8 = [](const std::string& s) {
        return reinterpret_cast<std::uint8_t*>(const_cast<char*>(s.data()));
    };
    for (const Header& h : headers)
        nva.push_back({u8(h.name), u8(h.value), h.name.size(), h.value.size(),
                       static_cast<std::uint8_t>(h.sensitive ? NGHTTP2_NV_FLAG_NO_INDEX : NGHTTP2_NV_FLAG_NONE)});
    return nva;
}

} // namespace shared
} // namespace nghttp2

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace nghttp2 { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace nghttp2 { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What every function reads: a std::string, std::string_view or literal (without the NUL at its end), a std::vector,
// std::array or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Classes only. Not a char*: in f(p, n) the size n would be taken for the next parameter. Say
    // std::string_view(p, n).
    template <class T, std::enable_if_t<std::is_class_v<T> && !std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view>, int> = 0>
    Input(const T& text)
        : Span(reinterpret_cast<const std::uint8_t*>(std::string_view(text).data()), std::string_view(text).size())
    {
    }

    // A literal or a constant array: all of it, but for one NUL at its end. A NUL inside is data.
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N))
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

    // {pointer, size} and {first, last}, as for a span.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(first, size)
    {
    }
    template <class It, class End,
              std::enable_if_t<!std::is_integral_v<End> && std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first, last)
    {
    }
};

// Received bytes as text, without a copy. Valid as long as the bytes.
inline std::string_view asText(span<const std::uint8_t> bytes) noexcept
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// Writes the next bytes of a body to `out` (1 to 16384 bytes of room) and says how many. Called from send(), only
// when the peer has room for them. Kept until the stream closes. If it throws, the stream is reset with
// reason::internal_error, send() throws the same exception, and the session goes on.
using Source = std::function<Chunk(span<std::uint8_t> out)>;

// The body of a request or response: nothing, bytes from memory (copied or moved in, so they need not outlive the
// call), or a Source.
class Body {
public:
    Body() = default;

    template <class T, std::enable_if_t<std::is_constructible_v<Input, T>, int> = 0>
    Body(T&& bytes)
    {
        using Buffer = std::decay_t<T>;
        const Input all(bytes);
        if (all.empty())
            return;
        if constexpr (std::is_same_v<Buffer, std::string> || std::is_same_v<Buffer, Bytes>)
            source_ = fromMemory(Buffer(std::forward<T>(bytes)));
        else
            source_ = fromMemory(Bytes(all.data(), all.data() + all.size()));
    }

    template <class F, std::enable_if_t<std::is_invocable_r_v<Chunk, F&, span<std::uint8_t>>, int> = 0>
    Body(F source) : source_(std::move(source))
    {
    }

    bool empty() const noexcept { return !source_; }

    // For the sessions.
    Source take() && { return std::move(source_); }

private:
    template <class Buffer>
    static Source fromMemory(Buffer all)
    {
        return [all = std::move(all), at = std::size_t(0)](span<std::uint8_t> out) mutable {
            const std::size_t n = std::min<std::size_t>(out.size(), all.size() - at);
            std::memcpy(out.data(), all.data() + at, n);
            at += n;
            return at == all.size() ? Chunk::end(n) : Chunk::more(n);
        };
    }

    Source source_;
};

// Any of them may stay empty: that event is then ignored. They run inside receive() and send().
// Of the session, a handler may call everything but receive() and send() (errc::invalid_state); it may also move or
// destroy it, which ends the running call with errc::callback_failure.
// A handler that throws ends the session: receive() or send() throws the same exception, and every later call gives
// errc::callback_failure. Close the connection then.
template <class Session>
struct Handlers {
    // All headers of a request (server) or of the final response (client). The body, if any, follows.
    std::function<void(Session&, std::int32_t stream, Headers headers)> headers;
    // Client only: a 1xx response, such as 103 Early Hints. The final one follows.
    std::function<void(Session&, std::int32_t stream, Headers headers)> informational;
    // The next piece of the body; valid only during the call. Nothing limits the size of the whole body: do it here.
    std::function<void(Session&, std::int32_t stream, span<const std::uint8_t> data)> data;
    // Headers after the body.
    std::function<void(Session&, std::int32_t stream, Headers trailers)> trailers;
    // The message is complete. Without it the message was cut off, whatever data came: see closed.
    std::function<void(Session&, std::int32_t stream)> end;
    // The stream is gone, and its number is never used again. `why` is false after a normal end, else a
    // nghttp2::reason that one of the sides gave. It says nothing about the message: a peer can also cut one off with
    // reason::no_error, so only `end` means that all of it came. Also for a stream whose headers never came whole.
    // Not called for streams that are open, or requests that still wait for their turn, when the session is over
    // (wantRead() and wantWrite() are false) or destroyed.
    std::function<void(Session&, std::int32_t stream, std::error_code why)> closed;
    // The peer answered ping().
    std::function<void(Session&, const PingData& data)> pong;
    // The peer is closing the connection. Streams above lastStream were not processed: they are closed with
    // reason::refused_stream. `why` is false if it does so without an error; `text` is for a log, from the peer.
    std::function<void(Session&, std::int32_t lastStream, std::error_code why, std::string_view text)> goaway;
};

class ClientSession;
class ServerSession;
using ClientHandlers = Handlers<ClientSession>;
using ServerHandlers = Handlers<ServerSession>;

namespace detail {

inline unexpected<Error> fail(Error e) { return unexpected<Error>(std::move(e)); }
inline unexpected<Error> fail(errc e, const char* why) { return fail(Error{e, why}); }
inline Error error(int c)
{
    const std::error_code code(c, category());
    return {code, code.message()};
}
inline unexpected<Error> fail(int c) { return fail(error(c)); }

struct Stream {
    Source source;
    bool waiting = false;   // the source said wait()
    bool reset = false;     // by reset()
    bool head = false;      // server: a HEAD request
    bool responded = false; // server: the final response was given
    std::size_t unconsumed = 0;
};

// The object C holds as user data. On the heap, so it stays put when the session object moves.
template <class Session>
struct State {
    std::unique_ptr<nghttp2_session, shared::Delete> c;
    Session* self = nullptr; // where the session object is now
    Handlers<Session> handlers;
    std::map<std::int32_t, Stream> streams; // not a hash table: the peer picks the numbers
    Headers incoming;                       // of the one header block being received

    std::optional<Error> ended;       // the session is over: every call gives this
    bool told = false;                // `ended` was returned to the caller
    std::exception_ptr exception;     // from a handler or a source, to be rethrown when C has returned
    std::optional<Error> sourceError; // the same without an exception
    span<const std::uint8_t> late;    // C gave these bytes together with a source's exception: next from send()

    bool manual = false;
    std::size_t maxQueue = 5000; // frames that wait for send(), the caller's too: over it C sees a flood
    std::int32_t reading = 0;    // the stream whose source is running
    bool running = false;        // C is on the stack
    bool endedByHandler = false; // one threw
    bool abandoned = false;      // the session object was destroyed by a handler: run() deletes this
    bool shutdown = false;       // by shutdown()
    bool noticed = false;        // server: shutdown() waits for the client's answer
    std::optional<std::uint32_t> terminated; // by terminate()

    static State& of(void* self) noexcept { return *static_cast<State*>(self); }

    // No exception may cross the C frames. An error from here is fatal in C, too.
    template <class F>
    int call(F f) noexcept
    {
        if (abandoned || endedByHandler)
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        try {
            f();
        } catch (...) {
            exception = std::current_exception();
            endedByHandler = true;
        }
        return abandoned || endedByHandler ? NGHTTP2_ERR_CALLBACK_FAILURE : 0;
    }

    static int onBeginHeaders(nghttp2_session*, const nghttp2_frame* frame, void* self) noexcept
    {
        State& s = of(self);
        return s.call([&] {
            s.incoming.clear();
            if (frame->hd.type == NGHTTP2_HEADERS && frame->headers.cat == NGHTTP2_HCAT_REQUEST)
                s.streams.try_emplace(frame->hd.stream_id);
        });
    }

    static int onHeader(nghttp2_session*, const nghttp2_frame*, const std::uint8_t* name, std::size_t nameSize,
                        const std::uint8_t* value, std::size_t valueSize, std::uint8_t flags, void* self) noexcept
    {
        State& s = of(self);
        return s.call([&] {
            s.incoming.push_back({std::string(reinterpret_cast<const char*>(name), nameSize),
                                  std::string(reinterpret_cast<const char*>(value), valueSize),
                                  (flags & NGHTTP2_NV_FLAG_NO_INDEX) != 0});
        });
    }

    // Without this callback C drops the header and hands out the rest of the message as if it was never there.
    static int onInvalidHeader(nghttp2_session*, const nghttp2_frame*, const std::uint8_t*, std::size_t,
                               const std::uint8_t*, std::size_t, std::uint8_t, void*) noexcept
    {
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE; // resets the stream with PROTOCOL_ERROR
    }

    static int onFrame(nghttp2_session* c, const nghttp2_frame* frame, void* self) noexcept
    {
        State& s = of(self);
        const std::int32_t id = frame->hd.stream_id;
        const auto handle = [&](const auto& handler, auto&&... args) {
            return handler ? s.call([&] { handler(*s.self, std::forward<decltype(args)>(args)...); }) : 0;
        };
        int rv = 0;
        switch (frame->hd.type) {
        case NGHTTP2_HEADERS: {
            // C has checked them: only a request and a response have pseudo-headers, and those come first.
            const bool first = !s.incoming.empty() && s.incoming[0].name[0] == ':';
            const bool interim = first && s.incoming[0].name == ":status" && s.incoming[0].value[0] == '1';
            if (frame->headers.cat == NGHTTP2_HCAT_REQUEST)
                s.streams[id].head = *find(s.incoming, ":method") == "HEAD";
            rv = handle(!first ? s.handlers.trailers : interim ? s.handlers.informational : s.handlers.headers, id,
                        std::move(s.incoming));
            break;
        }
        case NGHTTP2_DATA:
            break; // its content went to onData
        case NGHTTP2_PING:
            if (frame->hd.flags & NGHTTP2_FLAG_ACK) {
                PingData data;
                std::copy_n(frame->ping.opaque_data, data.size(), data.begin());
                if (!s.noticed || data != graceful)
                    return handle(s.handlers.pong, data);
                s.noticed = false;
                // One round trip after the notice: the requests that were on their way are here. See shutdown().
                return nghttp2_submit_goaway(c, NGHTTP2_FLAG_NONE, nghttp2_session_get_last_proc_stream_id(c),
                                             NGHTTP2_NO_ERROR, nullptr, 0);
            }
            return 0;
        case NGHTTP2_GOAWAY:
            return handle(s.handlers.goaway, frame->goaway.last_stream_id,
                          shared::reasonCode(frame->goaway.error_code),
                          asText({frame->goaway.opaque_data, frame->goaway.opaque_data_len}));
        default:
            return 0;
        }
        if (rv == 0 && (frame->hd.flags & NGHTTP2_FLAG_END_STREAM)) {
            const auto stream = s.streams.find(id);
            if (stream != s.streams.end() && !stream->second.reset)
                rv = handle(s.handlers.end, id);
        }
        return rv;
    }

    static int onData(nghttp2_session* c, std::uint8_t, std::int32_t id, const std::uint8_t* data, std::size_t size,
                      void* self) noexcept
    {
        State& s = of(self);
        if (!s.handlers.data)
            return s.manual ? nghttp2_session_consume(c, id, size) : 0;
        return s.call([&] {
            if (s.manual)
                s.streams[id].unconsumed += size;
            s.handlers.data(*s.self, id, span<const std::uint8_t>(data, size));
        });
    }

    static int onClose(nghttp2_session* c, std::int32_t id, std::uint32_t why, void* self) noexcept
    {
        State& s = of(self);
        const auto stream = s.streams.extract(id); // and with it the source, at the end of this function
        if (!stream.empty() && stream.mapped().unconsumed != 0) {
            // Bytes nobody will consume any more would make the connection's window smaller for good.
            if (const int rv = nghttp2_session_consume_connection(c, stream.mapped().unconsumed); rv != 0)
                return rv;
        }
        return s.handlers.closed ? s.call([&] { s.handlers.closed(*s.self, id, shared::reasonCode(why)); }) : 0;
    }

    // C ends a session because of the peer's mistake without telling anyone but the peer: receive() goes on giving
    // success. The GOAWAY it sends has the reason.
    static int onSent(nghttp2_session*, const nghttp2_frame* frame, void* self) noexcept
    {
        State& s = of(self);
        if (frame->hd.type != NGHTTP2_GOAWAY || frame->goaway.error_code == NGHTTP2_NO_ERROR ||
            s.terminated == frame->goaway.error_code)
            return 0;
        return s.call([&] {
            const std::error_code code = shared::reasonCode(frame->goaway.error_code);
            const std::string_view text = asText({frame->goaway.opaque_data, frame->goaway.opaque_data_len});
            s.ended = Error{code, text.empty() ? code.message() : std::string(text)};
        });
    }

    static nghttp2_ssize onRead(nghttp2_session* c, std::int32_t id, std::uint8_t* out, std::size_t room,
                                std::uint32_t* flags, nghttp2_data_source*, void* self) noexcept
    {
        State& s = of(self);
        if (s.abandoned) // by something that another stream's source held: see onClose()
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        nghttp2_ssize rv = NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE; // resets the stream with INTERNAL_ERROR
        try {
            Stream& stream = s.streams.at(id);
            s.reading = id;
            const Chunk chunk = stream.source(span<std::uint8_t>(out, room));
            if (chunk.kind == Chunk::Wait) {
                stream.waiting = true;
                rv = NGHTTP2_ERR_DEFERRED;
            } else if (chunk.kind != Chunk::Fail) {
                s.sourceError = wrong(chunk, room);
                if (!s.sourceError)
                    rv = static_cast<nghttp2_ssize>(chunk.size);
            }
            if (rv >= 0 && chunk.kind == Chunk::End) {
                *flags |= NGHTTP2_DATA_FLAG_EOF;
                if (!chunk.trailers.empty()) {
                    const std::vector<nghttp2_nv> nva = shared::forC(chunk.trailers);
                    *flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
                    if (nghttp2_submit_trailer(c, id, nva.data(), nva.size()) != 0)
                        rv = NGHTTP2_ERR_CALLBACK_FAILURE; // out of memory
                }
            }
        } catch (...) {
            s.exception = std::current_exception();
            rv = NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
        }
        s.reading = 0;
        return s.abandoned ? nghttp2_ssize(NGHTTP2_ERR_CALLBACK_FAILURE) : rv;
    }

    static std::optional<Error> wrong(const Chunk& chunk, std::size_t room)
    {
        if (chunk.size > room)
            return Error{errc::invalid_argument, "a source wrote more bytes than it had room for"};
        if (chunk.kind == Chunk::More && chunk.size == 0) // C would send empty frames for ever
            return Error{errc::invalid_argument, "a source has more, but wrote nothing: that is Chunk::wait()"};
        return shared::check(chunk.trailers, shared::Kind::Trailers);
    }

    static constexpr PingData graceful = {'g', 'r', 'a', 'c', 'e', 'f', 'u', 'l'};
};

// A session destroyed by its own handler: C is still using it, so run() frees it when C has returned.
struct Close {
    template <class S>
    void operator()(State<S>* s) const noexcept
    {
        if (s->running)
            s->abandoned = true;
        else
            delete s;
    }
};

// What a client and a server have in common. Owns an nghttp2_session; move-only. Not for two threads at once.
// A moved-from object gives errc::invalid_state.
template <class Self>
class Session {
public:
    // Its first bytes are ready for send() at once. Errors: invalid_argument (options out of range), nomem.
    static Result<Self> create(Handlers<Self> handlers, const Options& options = {})
    {
        using S = State<Self>;
        Self session;
        session.state_.reset(new S);
        S& state = *session.state_;
        state.self = &session;
        state.handlers = std::move(handlers);
        state.manual = options.manualConsume;

        nghttp2_session_callbacks* callbacks = nullptr;
        if (const int rv = nghttp2_session_callbacks_new(&callbacks); rv != 0)
            return fail(rv);
        const std::unique_ptr<nghttp2_session_callbacks, shared::Delete> freeCallbacks(callbacks);
        nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks, S::onBeginHeaders);
        nghttp2_session_callbacks_set_on_header_callback(callbacks, S::onHeader);
        nghttp2_session_callbacks_set_on_invalid_header_callback(callbacks, S::onInvalidHeader);
        nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, S::onFrame);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, S::onData);
        nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, S::onClose);
        nghttp2_session_callbacks_set_on_frame_send_callback(callbacks, S::onSent);
        nghttp2_session_callbacks_set_rand_callback(callbacks, shared::random);

        nghttp2_option* option = nullptr;
        if (const int rv = nghttp2_option_new(&option); rv != 0)
            return fail(rv);
        const std::unique_ptr<nghttp2_option, shared::Delete> freeOption(option);
        nghttp2_option_set_no_auto_window_update(option, options.manualConsume);
        // As C, or as many frames as the settings here can ask for: a 1xx and an answer for each stream, and full
        // CONTINUATION frames for the largest headers. Over them C ends the session.
        if (server)
            state.maxQueue = std::max<std::size_t>(
                state.maxQueue, 2 * std::min<std::size_t>(options.settings.maxConcurrentStreams, 100000) + 1000);
        nghttp2_option_set_max_outbound_queue_size(option, state.maxQueue);
        nghttp2_option_set_max_continuations(option,
                                             std::max<std::size_t>(8, options.settings.maxHeaderListSize / 16384));

        nghttp2_session* c = nullptr;
        const auto createC = server ? nghttp2_session_server_new2 : nghttp2_session_client_new2;
        if (const int rv = createC(&c, callbacks, &state, option); rv != 0)
            return fail(rv);
        state.c.reset(c);

        // The first frame of a session must be its settings.
        if (auto r = session.submitSettings(options.settings); !r)
            return fail(r.error());
        if (options.connectionWindow > INT32_MAX)
            return fail(errc::invalid_argument, "connectionWindow is over 2^31-1");
        if (auto r = session.check(nghttp2_session_set_local_window_size(
                c, NGHTTP2_FLAG_NONE, 0, static_cast<std::int32_t>(options.connectionWindow)));
            !r)
            return fail(r.error());
        return session;
    }

    Session(Session&& other) noexcept : state_(std::move(other.state_)) { follow(); }
    Session& operator=(Session&& other) noexcept
    {
        state_ = std::move(other.state_);
        follow();
        return *this;
    }

    // Takes the next bytes from the peer, cut anywhere, and calls the handlers for what is in them.
    // Errors, all of which end the session: bad_client_magic (server: the peer does not speak HTTP/2), flooded,
    // too_many_continuations, nomem, callback_failure (a handler destroyed the session), and as send().
    Result<void> receive(Input bytes)
    {
        if (auto e = unusable(true))
            return fail(std::move(*e));
        const auto n = run([&](nghttp2_session* c) { return nghttp2_session_mem_recv2(c, bytes.data(), bytes.size()); });
        if (!n)
            return fail(n.error());
        return {};
    }

    // The next bytes for the peer; empty when there is nothing to send now. Call it until then, after every
    // receive() and whenever you asked for something. The bytes are valid until the next call of send() or the end
    // of the session, and must all reach the peer, in this order.
    // One call gives one frame, which may be short: collect a few before you write them to a socket.
    // Errors: invalid_argument, http_header (what a source returned makes no sense; its stream is reset and the
    // session goes on), and those that end the session: nomem, callback_failure, or a nghttp2::reason when the peer
    // broke the protocol. That one comes after the last bytes, which tell the peer about it.
    Result<span<const std::uint8_t>> send()
    {
        State<Self>* s = state_.get();
        if (s && !s->running && !s->late.empty())
            return std::exchange(s->late, {});
        if (auto e = unusable(true))
            return fail(std::move(*e));
        const std::uint8_t* data = nullptr;
        const auto n = run([&](nghttp2_session* c) { return nghttp2_session_mem_send2(c, &data); }, &data);
        if (!n)
            return fail(n.error());
        return span<const std::uint8_t>(data, static_cast<std::size_t>(*n));
    }

    // When both are false, the session is over: close the connection.
    bool wantRead() const noexcept
    {
        return state_ && !state_->ended && nghttp2_session_want_read(state_->c.get()) != 0;
    }
    // send() has something for you: bytes, or the error that ended the session.
    bool wantWrite() const noexcept
    {
        return state_ && (!state_->late.empty() ||
                          (state_->ended ? !state_->told : nghttp2_session_want_write(state_->c.get()) != 0));
    }

    // Gives up a stream: only the closed handler is still called for it, and what send() has not written yet, such as
    // the answer from respond(), is dropped. Does nothing if the stream is closed already.
    Result<void> reset(std::int32_t stream, reason why = reason::cancel)
    {
        if (auto e = unusable())
            return fail(std::move(*e));
        const auto it = state_->streams.find(stream);
        if (it == state_->streams.end())
            return {};
        it->second.reset = true;
        return check(nghttp2_submit_rst_stream(state_->c.get(), NGHTTP2_FLAG_NONE, stream,
                                               static_cast<std::uint32_t>(why)));
    }

    // Asks the source of the stream's body again, after it said wait(). Does nothing if it is not waiting.
    // Errors: stream_closed, invalid_state (called from inside that source: return the bytes instead).
    Result<void> resume(std::int32_t stream)
    {
        if (auto e = unusable())
            return fail(std::move(*e));
        const auto it = state_->streams.find(stream);
        if (it == state_->streams.end())
            return fail(NGHTTP2_ERR_STREAM_CLOSED);
        if (state_->reading == stream)
            return fail(errc::invalid_state, "resume() inside the source it should resume");
        if (!it->second.waiting || it->second.reset)
            return {};
        it->second.waiting = false;
        return check(nghttp2_session_resume_data(state_->c.get(), stream));
    }

    // With Options::manualConsume: you are done with `size` bytes of the stream's data, so the peer may send as many
    // more. What is not consumed when the stream closes is given back to the connection by itself; consume() then
    // does nothing. Errors: invalid_argument (more than there was), invalid_state (without manualConsume).
    Result<void> consume(std::int32_t stream, std::size_t size)
    {
        if (auto e = unusable())
            return fail(std::move(*e));
        if (!state_->manual)
            return fail(errc::invalid_state, "consume() needs Options::manualConsume");
        const auto it = state_->streams.find(stream);
        if (it == state_->streams.end())
            return {};
        if (size > it->second.unconsumed)
            return fail(errc::invalid_argument, "consume() of more bytes than the data handler got");
        it->second.unconsumed -= size;
        return check(nghttp2_session_consume(state_->c.get(), stream, size));
    }

    // The peer answers with the same 8 bytes: see Handlers::pong. Pings from the peer are answered by themselves.
    Result<void> ping(const PingData& data = {})
    {
        if (auto e = unusable())
            return fail(std::move(*e));
        return check(nghttp2_submit_ping(state_->c.get(), NGHTTP2_FLAG_NONE, data.data()));
    }

    // Sends new settings. Give the largest maxConcurrentStreams and maxHeaderListSize you will need to create()
    // already: it fits other limits of C to them. Errors: invalid_argument (streamWindow or maxFrameSize out of range).
    Result<void> changeSettings(const Settings& settings)
    {
        if (auto e = unusable())
            return fail(std::move(*e));
        return submitSettings(settings);
    }

    // What the peer allows us. UINT32_MAX: no limit. Until its settings arrive, the defaults of HTTP/2, but for
    // maxConcurrentStreams: C then takes 100, to be careful.
    Settings peerSettings() const noexcept
    {
        Settings s;
        if (!state_)
            return s;
        const auto remote = [c = state_->c.get()](nghttp2_settings_id id) {
            return nghttp2_session_get_remote_settings(c, id);
        };
        s.maxConcurrentStreams = remote(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS);
        s.streamWindow = remote(NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE);
        s.maxFrameSize = remote(NGHTTP2_SETTINGS_MAX_FRAME_SIZE);
        s.maxHeaderListSize = remote(NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE);
        return s;
    }

    // Ends the session gracefully: the streams that are open finish, then wantRead() and wantWrite() are false.
    // A server first tells the client to stop, and refuses new requests one round trip later, so that none of those
    // already on their way is lost. A client only makes no more requests.
    Result<void> shutdown()
    {
        if (auto e = unusable())
            return fail(std::move(*e));
        if (std::exchange(state_->shutdown, true))
            return {};
        nghttp2_session* c = state_->c.get();
        if (!server)
            return check(nghttp2_submit_goaway(c, NGHTTP2_FLAG_NONE, nghttp2_session_get_last_proc_stream_id(c),
                                               NGHTTP2_NO_ERROR, nullptr, 0));
        if (auto r = check(nghttp2_submit_shutdown_notice(c)); !r)
            return r;
        state_->noticed = true;
        return ping(State<Self>::graceful); // onFrame does the rest when the answer comes
    }

    // Ends the session at once: the next bytes of send() tell the peer why, and nothing more is sent or received.
    Result<void> terminate(reason why = reason::no_error)
    {
        if (auto e = unusable())
            return fail(std::move(*e));
        const auto code = static_cast<std::uint32_t>(why);
        if (!state_->terminated) // C sends the first one only
            state_->terminated = code;
        return check(nghttp2_session_terminate_session(state_->c.get(), code));
    }

protected:
    Session() = default;
    ~Session() = default;

    // Why this object cannot be used now.
    std::optional<Error> unusable(bool runs = false)
    {
        if (!state_)
            return Error{errc::invalid_state, "the session was moved from"};
        if (state_->running && runs)
            return Error{errc::invalid_state, "receive() or send() inside a handler of the same session"};
        if (state_->ended && !state_->running)
            state_->told = true;
        return state_->ended;
    }

    // The answer of a C function that calls no handler.
    Result<void> check(int rv)
    {
        if (rv >= 0)
            return {};
        if (nghttp2_is_fatal(rv))
            state_->ended = error(rv);
        return fail(rv);
    }

    // Shared by request() and respond(). C can only fail here for lack of memory, which ends the session.
    template <class F>
    Result<void> submit(std::int32_t id, const Headers& headers, Body body, F call)
    {
        const std::vector<nghttp2_nv> nva = shared::forC(headers);
        nghttp2_data_provider2 provider{};
        provider.read_callback = State<Self>::onRead;
        const bool hasBody = !body.empty();
        state_->streams[id].source = std::move(body).take();
        return check(call(nva.data(), nva.size(), hasBody ? &provider : nullptr));
    }

    // The next receive() would take the caller's own frames for a flood and end the session. With room for C's.
    bool queueFull() const noexcept
    {
        return nghttp2_session_get_outbound_queue_size(state_->c.get()) >= state_->maxQueue - 1000;
    }

    std::unique_ptr<State<Self>, Close> state_;

private:
    static constexpr bool server = std::is_same_v<Self, ServerSession>;

    void follow() noexcept
    {
        if (state_)
            state_->self = static_cast<Self*>(this);
    }

    Result<void> submitSettings(const Settings& s)
    {
        const nghttp2_settings_entry entries[] = {
            // Server push is not wrapped, so a client turns it off.
            server ? nghttp2_settings_entry{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, s.maxConcurrentStreams}
                   : nghttp2_settings_entry{NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
            {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, s.streamWindow},
            {NGHTTP2_SETTINGS_MAX_FRAME_SIZE, s.maxFrameSize},
            {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, s.maxHeaderListSize},
        };
        const int rv = nghttp2_submit_settings(state_->c.get(), NGHTTP2_FLAG_NONE, entries, std::size(entries));
        if (rv == NGHTTP2_ERR_INVALID_ARGUMENT)
            return fail(errc::invalid_argument, "streamWindow is over 2^31-1, or maxFrameSize not in 16384..16777215");
        return check(rv);
    }

    // One call into C that can call handlers. Uses nothing of *this after it: a handler may have moved or destroyed
    // it. `sent`: where C puts the bytes to send, for send().
    template <class F>
    Result<nghttp2_ssize> run(F f, const std::uint8_t** sent = nullptr)
    {
        State<Self>* s = state_.get();
        s->running = true;
        const nghttp2_ssize n = f(s->c.get());
        s->running = false;
        const std::unique_ptr<State<Self>> abandoned(s->abandoned ? s : nullptr);

        if (n < 0 || s->endedByHandler || abandoned) { // C may give bytes also when it was destroyed: they go with it
            s->ended = error(n < 0 ? static_cast<int>(n) : static_cast<int>(NGHTTP2_ERR_CALLBACK_FAILURE));
            s->told = true;
            if (s->exception)
                std::rethrow_exception(std::exchange(s->exception, nullptr));
            if (abandoned)
                return fail(errc::callback_failure, "a handler destroyed the session");
            return fail(*s->ended);
        }
        if (s->exception || s->sourceError) { // from a source: C goes on, and so do the bytes it gave
            if (sent)
                s->late = span<const std::uint8_t>(*sent, static_cast<std::size_t>(n));
            if (s->exception)
                std::rethrow_exception(std::exchange(s->exception, nullptr));
            return fail(*std::exchange(s->sourceError, std::nullopt));
        }
        return n;
    }
};

} // namespace detail

// The client's side of one connection.
class ClientSession : public detail::Session<ClientSession> {
public:
    // Sends a request and gives the number of its stream, which the handlers get. The headers are, in any order,
    // ":method", ":scheme", ":path", ":authority", and then the others. Over the peer's limit of open streams it
    // waits for its turn.
    // Errors: http_header, http_messaging (the message says what is wrong), frame_size_error (over 64 KiB of
    // headers), start_stream_not_allowed (the session is closing, or 4000 requests wait already),
    // stream_id_not_available.
    Result<std::int32_t> request(const Headers& headers, Body body = {})
    {
        if (auto e = unusable())
            return detail::fail(std::move(*e));
        if (auto e = shared::check(headers, shared::Kind::Request))
            return detail::fail(std::move(*e));
        nghttp2_session* c = state_->c.get();
        const std::uint32_t id = nghttp2_session_get_next_stream_id(c);
        if (id > INT32_MAX)
            return detail::fail(NGHTTP2_ERR_STREAM_ID_NOT_AVAILABLE);
        if (state_->shutdown || !nghttp2_session_check_request_allowed(c))
            return detail::fail(NGHTTP2_ERR_START_STREAM_NOT_ALLOWED);
        if (queueFull())
            return detail::fail(errc::start_stream_not_allowed, "too many requests wait to be sent");
        const auto stream = static_cast<std::int32_t>(id);
        const auto call = [c](const nghttp2_nv* nva, std::size_t n, const nghttp2_data_provider2* provider) {
            return nghttp2_submit_request2(c, nullptr, nva, n, provider, nullptr);
        };
        if (auto r = submit(stream, headers, std::move(body), call); !r)
            return detail::fail(r.error());
        return stream;
    }

private:
    friend class detail::Session<ClientSession>;
    ClientSession() = default;
};

// The server's side of one connection.
class ServerSession : public detail::Session<ServerSession> {
public:
    // Answers a request, from its headers handler on, once. The headers are ":status" and then the others.
    // A 1xx status (but 101), without a body, is not the answer yet: call it again for the final one.
    // Errors: http_header, http_messaging, frame_size_error (as for a request), stream_closed (also because the
    // client gave up), stream_closing (after reset()), invalid_stream_state (answered already), invalid_state
    // (too many answers wait for send(): with more streams than create() was told of, or over 100000).
    Result<void> respond(std::int32_t stream, const Headers& headers, Body body = {})
    {
        if (auto e = unusable())
            return detail::fail(std::move(*e));
        if (auto e = shared::check(headers, shared::Kind::Response))
            return detail::fail(std::move(*e));
        const auto it = state_->streams.find(stream);
        if (it == state_->streams.end())
            return detail::fail(NGHTTP2_ERR_STREAM_CLOSED);
        if (it->second.reset)
            return detail::fail(NGHTTP2_ERR_STREAM_CLOSING);
        if (it->second.responded)
            return detail::fail(errc::invalid_stream_state, "the request was answered already");
        const std::string& status = headers[0].value;
        if (!body.empty() && (it->second.head || status[0] == '1' || status == "204" || status == "304"))
            return detail::fail(errc::http_messaging, "a response to HEAD, or a 1xx, 204 or 304 one, has no body");
        if (queueFull())
            return detail::fail(errc::invalid_state, "too many answers wait for send()");
        nghttp2_session* c = state_->c.get();
        if (status[0] == '1') {
            const std::vector<nghttp2_nv> nva = shared::forC(headers);
            return check(nghttp2_submit_headers(c, NGHTTP2_FLAG_NONE, stream, nullptr, nva.data(), nva.size(), nullptr));
        }
        const auto call = [&](const nghttp2_nv* nva, std::size_t n, const nghttp2_data_provider2* provider) {
            return nghttp2_submit_response2(c, stream, nva, n, provider);
        };
        const auto r = submit(stream, headers, std::move(body), call);
        it->second.responded = true; // not before: submit() may throw std::bad_alloc, and then nothing was sent
        return r;
    }

private:
    friend class detail::Session<ServerSession>;
    ServerSession() = default;
};

}} // namespace nghttp2::cxx23 or nghttp2::cxx17
