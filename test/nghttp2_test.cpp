#undef NDEBUG // keep asserts in Release builds
#define nghttp2_session_get_next_stream_id spiedNextStreamId // the wrapper calls this one, defined below
#include <nghttp2.hpp>
#undef nghttp2_session_get_next_stream_id

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#include <cstdlib>
#endif

// The wrapper (struct Cpp) and raw nghttp2 (struct Raw) get the same calls and the same bytes. After every step both
// must have called back with the same things (their logs), given the same code, written the same bytes and want the
// same (step()). Both raw and wrapped servers echo what they get, with its trailers.
// Deliberate differences (fixes), each asserted below:
//  1. Headers that nghttp2 on the other side would refuse or drop are an error at the call; C sends them. Upper case
//     names too: C sends them in lower case.
//  2. A received header that is not valid resets the stream; C drops it without a word, unless a callback says so.
//     Raw sets that callback, but for the test that shows the default.
//  3. create() always sends settings: at most 100 streams and 64 KiB of headers for one message; C has no limits and
//     sends nothing by itself, though it must. Raw sends the same ones.
//  4. When the peer broke the protocol, send() gives the reason as an error after the GOAWAY; C only stops.
//  5. An error that ends the session is given again by every later call; C forbids them.
//  6. receive() and send() inside a handler: an error; in C undefined. Destroying the session there is safe.
//  7. reset() then respond(), a second respond(), respond() to a stream that is gone: errors; C accepts and drops them.
//  8. Data that is not consumed when its stream closes goes back to the connection's window; in C it is lost.
//  9. 4000 waiting requests: an error at request(); in C the 5001st makes the next mem_recv end the session. So do 5001
//     answers of a server; the wrapper's limit grows with maxConcurrentStreams, and so does the one for CONTINUATION
//     with maxHeaderListSize.
// 10. A source that has more, but wrote nothing: an error; C sends empty frames for ever.

using nghttp2::Body;
using nghttp2::Bytes;
using nghttp2::Chunk;
using nghttp2::ClientHandlers;
using nghttp2::ClientSession;
using nghttp2::errc;
using nghttp2::Header;
using nghttp2::Headers;
using nghttp2::Input;
using nghttp2::Options;
using nghttp2::reason;
using nghttp2::ServerHandlers;
using nghttp2::ServerSession;
using nghttp2::span;
using Id = std::int32_t;

extern "C" std::uint32_t nghttp2_session_get_next_stream_id(nghttp2_session*);
static std::uint32_t forcedNextId = 0;
extern "C" std::uint32_t spiedNextStreamId(nghttp2_session* s)
{
    return forcedNextId ? forcedNextId : nghttp2_session_get_next_stream_id(s);
}

static const Headers get = {{":method", "GET"}, {":scheme", "https"}, {":authority", "a.example"}, {":path", "/"}};
static const Headers post = {{":method", "POST"}, {":scheme", "https"}, {":authority", "a.example"}, {":path", "/p"},
                             {"x-secret", "s3cret", true}};
static const Headers ok = {{":status", "200"}};
static const Headers someTrailers = {{"x-sum", "1234"}, {"x-more", ""}};

static std::string line(const char* event, Id id, const Headers& headers)
{
    std::string s = std::string(event) + ' ' + std::to_string(id);
    for (const Header& h : headers)
        s += (h.sensitive ? " !" : " ") + h.name + '=' + h.value;
    return s + '\n';
}
static std::string line(const char* event, Id id, std::uint32_t n = 0)
{
    return std::string(event) + ' ' + std::to_string(id) + ' ' + std::to_string(n) + '\n';
}

static Body bodyWith(std::string text, Headers trailers)
{
    if (trailers.empty())
        return text;
    return [text = std::move(text), trailers = std::move(trailers), at = std::size_t(0)](span<std::uint8_t> out) mutable {
        const std::size_t n = std::min<std::size_t>(out.size(), text.size() - at);
        std::copy_n(text.begin() + static_cast<std::ptrdiff_t>(at), n, out.begin());
        at += n;
        return at == text.size() ? Chunk::end(n, trailers) : Chunk::more(n);
    };
}

// Raw nghttp2 as its documentation says to use it.
struct Raw {
    struct Message {
        std::string body;
        Headers trailers;
        std::size_t at = 0;
    };

    nghttp2_session* session = nullptr;
    bool server;
    bool manual;
    bool strict; // refuse invalid headers (difference 2)
    std::string log;
    int sentGoaway = 0;
    std::string goawayText;
    Headers in;
    std::map<Id, Message> received, sent;

    explicit Raw(bool isServer, const Options& o = {}, bool isStrict = true, bool settings = true)
        : server(isServer), manual(o.manualConsume), strict(isStrict)
    {
        nghttp2_session_callbacks* cb = nullptr;
        nghttp2_option* option = nullptr;
        assert(nghttp2_session_callbacks_new(&cb) == 0 && nghttp2_option_new(&option) == 0);
        nghttp2_session_callbacks_set_on_begin_headers_callback(cb, onBegin);
        nghttp2_session_callbacks_set_on_header_callback(cb, onHeader);
        if (strict)
            nghttp2_session_callbacks_set_on_invalid_header_callback(cb, onInvalid);
        nghttp2_session_callbacks_set_on_frame_recv_callback(cb, onFrame);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cb, onData);
        nghttp2_session_callbacks_set_on_stream_close_callback(cb, onClose);
        nghttp2_session_callbacks_set_on_frame_send_callback(cb, onSent);
        nghttp2_option_set_no_auto_window_update(option, manual);
        assert((server ? nghttp2_session_server_new2 : nghttp2_session_client_new2)(&session, cb, this, option) == 0);
        nghttp2_session_callbacks_del(cb);
        nghttp2_option_del(option);
        if (!settings)
            return;
        const nghttp2_settings_entry iv[] = {
            {server ? NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS : NGHTTP2_SETTINGS_ENABLE_PUSH,
             server ? o.settings.maxConcurrentStreams : 0},
            {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, o.settings.streamWindow},
            {NGHTTP2_SETTINGS_MAX_FRAME_SIZE, o.settings.maxFrameSize},
            {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, o.settings.maxHeaderListSize}};
        assert(nghttp2_submit_settings(session, 0, iv, 4) == 0);
        assert(nghttp2_session_set_local_window_size(session, 0, 0, static_cast<Id>(o.connectionWindow)) == 0);
    }
    Raw(const Raw&) = delete;
    Raw& operator=(const Raw&) = delete;
    ~Raw() { nghttp2_session_del(session); }

    static std::vector<nghttp2_nv> nv(const Headers& headers, bool asIs = false)
    {
        std::vector<nghttp2_nv> v;
        for (const Header& h : headers)
            v.push_back({(uint8_t*)h.name.data(), (uint8_t*)h.value.data(), h.name.size(), h.value.size(),
                         static_cast<uint8_t>((h.sensitive ? NGHTTP2_NV_FLAG_NO_INDEX : 0) |
                                              (asIs ? NGHTTP2_NV_FLAG_NO_COPY_NAME : 0))}); // no change to lower case
        return v;
    }

    Id request(const Headers& headers, std::string body = {}, Headers trailers = {})
    {
        const auto v = nv(headers);
        nghttp2_data_provider2 p{};
        p.read_callback = onRead;
        const bool has = !body.empty() || !trailers.empty();
        const Id id = nghttp2_submit_request2(session, nullptr, v.data(), v.size(), has ? &p : nullptr, nullptr);
        assert(id > 0);
        sent[id] = {std::move(body), std::move(trailers)};
        return id;
    }
    void respond(Id id, const Headers& headers, std::string body = {}, Headers trailers = {})
    {
        const auto v = nv(headers);
        nghttp2_data_provider2 p{};
        p.read_callback = onRead;
        const bool has = !body.empty() || !trailers.empty();
        sent[id] = {std::move(body), std::move(trailers)};
        assert(nghttp2_submit_response2(session, id, v.data(), v.size(), has ? &p : nullptr) == 0);
    }

    int receive(Input bytes)
    {
        const nghttp2_ssize n = nghttp2_session_mem_recv2(session, bytes.data(), bytes.size());
        assert(n < 0 || n == static_cast<nghttp2_ssize>(bytes.size()));
        return n < 0 ? static_cast<int>(n) : 0;
    }
    Bytes send()
    {
        Bytes all;
        const std::uint8_t* p;
        nghttp2_ssize n;
        while ((n = nghttp2_session_mem_send2(session, &p)) > 0)
            all.insert(all.end(), p, p + n);
        assert(n == 0);
        return all;
    }

    static int onBegin(nghttp2_session*, const nghttp2_frame*, void* self)
    {
        static_cast<Raw*>(self)->in.clear();
        return 0;
    }
    static int onHeader(nghttp2_session*, const nghttp2_frame*, const uint8_t* n, size_t ns, const uint8_t* v, size_t vs,
                        uint8_t flags, void* self)
    {
        static_cast<Raw*>(self)->in.push_back({std::string((const char*)n, ns), std::string((const char*)v, vs),
                                               (flags & NGHTTP2_NV_FLAG_NO_INDEX) != 0});
        return 0;
    }
    static int onInvalid(nghttp2_session*, const nghttp2_frame*, const uint8_t*, size_t, const uint8_t*, size_t, uint8_t,
                         void*)
    {
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    static int onFrame(nghttp2_session*, const nghttp2_frame* f, void* self)
    {
        Raw& r = *static_cast<Raw*>(self);
        const Id id = f->hd.stream_id;
        if (f->hd.type == NGHTTP2_HEADERS) {
            const std::string* status = nghttp2::find(r.in, ":status");
            const bool first = f->headers.cat != NGHTTP2_HCAT_HEADERS || status;
            r.log += line(!first ? "trailers" : status && (*status)[0] == '1' ? "informational" : "headers", id, r.in);
            if (!first)
                r.received[id].trailers = r.in;
        }
        if (f->hd.type == NGHTTP2_PING && (f->hd.flags & NGHTTP2_FLAG_ACK))
            r.log += line("pong", f->ping.opaque_data[0], f->ping.opaque_data[7]);
        if (f->hd.type == NGHTTP2_GOAWAY)
            r.log += line("goaway", f->goaway.last_stream_id, f->goaway.error_code) +
                     std::string((const char*)f->goaway.opaque_data, f->goaway.opaque_data_len);
        if ((f->hd.type == NGHTTP2_HEADERS || f->hd.type == NGHTTP2_DATA) && (f->hd.flags & NGHTTP2_FLAG_END_STREAM)) {
            r.log += line("end", id);
            if (r.server)
                r.respond(id, ok, r.received[id].body, r.received[id].trailers);
        }
        return 0;
    }
    static int onData(nghttp2_session*, uint8_t, Id id, const uint8_t* p, size_t n, void* self)
    {
        Raw& r = *static_cast<Raw*>(self);
        r.received[id].body.append((const char*)p, n);
        r.log += "data " + std::to_string(id) + ' ' + std::string((const char*)p, n) + '\n';
        return 0;
    }
    static int onClose(nghttp2_session*, Id id, uint32_t code, void* self)
    {
        Raw& r = *static_cast<Raw*>(self);
        r.log += line("closed", id, code);
        r.received.erase(id);
        r.sent.erase(id);
        return 0;
    }
    static int onSent(nghttp2_session*, const nghttp2_frame* f, void* self)
    {
        if (f->hd.type == NGHTTP2_GOAWAY && f->goaway.error_code) {
            static_cast<Raw*>(self)->sentGoaway = static_cast<int>(f->goaway.error_code);
            static_cast<Raw*>(self)->goawayText.assign((const char*)f->goaway.opaque_data, f->goaway.opaque_data_len);
        }
        return 0;
    }
    static nghttp2_ssize onRead(nghttp2_session* s, Id id, uint8_t* buf, size_t room, uint32_t* flags,
                                nghttp2_data_source*, void* self)
    {
        Message& m = static_cast<Raw*>(self)->sent[id];
        const size_t n = std::min<size_t>(room, m.body.size() - m.at);
        std::memcpy(buf, m.body.data() + m.at, n);
        m.at += n;
        if (m.at == m.body.size()) {
            *flags |= NGHTTP2_DATA_FLAG_EOF;
            if (!m.trailers.empty()) {
                *flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
                const auto v = nv(m.trailers);
                assert(nghttp2_submit_trailer(s, id, v.data(), v.size()) == 0);
            }
        }
        return static_cast<nghttp2_ssize>(n);
    }
};

// The wrapper with handlers that do and log the same as Raw.
template <class Session>
struct Cpp {
    static constexpr bool server = std::is_same_v<Session, ServerSession>;
    struct Seen {
        std::string log;
        std::map<Id, Raw::Message> received;
    };
    std::unique_ptr<Seen> seen = std::make_unique<Seen>();
    Session session;
    std::optional<nghttp2::Error> error; // from send()

    explicit Cpp(const Options& o = {}) : session(nghttp2::orThrow(Session::create(handlers(*seen), o))) {}
    explicit Cpp(nghttp2::Handlers<Session> h, const Options& o = {})
        : session(nghttp2::orThrow(Session::create(std::move(h), o)))
    {
    }

    static nghttp2::Handlers<Session> handlers(Seen& s)
    {
        nghttp2::Handlers<Session> h;
        h.headers = [&s](Session&, Id id, Headers in) { s.log += line("headers", id, in); };
        h.informational = [&s](Session&, Id id, Headers in) { s.log += line("informational", id, in); };
        h.trailers = [&s](Session&, Id id, Headers in) {
            s.log += line("trailers", id, in);
            s.received[id].trailers = std::move(in);
        };
        h.data = [&s](Session&, Id id, span<const std::uint8_t> data) {
            s.log += "data " + std::to_string(id) + ' ' + std::string(nghttp2::asText(data)) + '\n';
            s.received[id].body += nghttp2::asText(data);
        };
        h.end = [&s](Session& session, Id id) {
            s.log += line("end", id);
            if constexpr (server)
                nghttp2::orThrow(session.respond(id, ok, bodyWith(s.received[id].body, s.received[id].trailers)));
            else
                (void)session;
        };
        h.closed = [&s](Session&, Id id, std::error_code why) {
            assert(why.category() == nghttp2::reasonCategory());
            s.log += line("closed", id, static_cast<std::uint32_t>(why.value()));
            s.received.erase(id);
        };
        h.pong = [&s](Session&, const nghttp2::PingData& d) { s.log += line("pong", d[0], d[7]); };
        h.goaway = [&s](Session&, Id last, std::error_code why, std::string_view text) {
            s.log += line("goaway", last, static_cast<std::uint32_t>(why.value())) + std::string(text);
        };
        return h;
    }

    int receive(Input bytes)
    {
        const auto r = session.receive(bytes);
        if (r)
            return 0;
        assert(r.error().code.category() == nghttp2::category() && r.error().message == r.error().code.message());
        return r.error().code.value();
    }
    Bytes send()
    {
        Bytes all;
        for (;;) {
            const auto r = session.send();
            if (!r) {
                error = r.error();
                return all;
            }
            if (r->empty())
                return all;
            all.insert(all.end(), r->begin(), r->end());
        }
    }
};
using Client = Cpp<ClientSession>;
using Server = Cpp<ServerSession>;

// Both read `in`, then write what they have to. False when the session is over because of an error.
template <class Session>
static bool step(Raw& raw, Cpp<Session>& cpp, Input in, Bytes* out = nullptr)
{
    const int rv = raw.receive(in);
    const int rv2 = cpp.receive(in);
    if (rv != rv2 || raw.log != cpp.seen->log) {
        std::printf("raw %d:\n%s\nwrapper %d:\n%s\n", rv, raw.log.c_str(), rv2, cpp.seen->log.c_str());
        assert(!"receive() differs from C");
    }
    if (rv != 0) { // difference 5
        assert(!cpp.session.wantRead() && !cpp.session.wantWrite());
        assert(cpp.receive(in) == rv && cpp.send().empty() && cpp.error->code.value() == rv);
        return false;
    }
    assert((nghttp2_session_want_write(raw.session) != 0) == cpp.session.wantWrite());
    const Bytes a = raw.send();
    const Bytes b = cpp.send();
    assert(a == b);
    if (out)
        out->insert(out->end(), a.begin(), a.end());
    assert(raw.log == cpp.seen->log);
    assert((nghttp2_session_want_read(raw.session) != 0) == cpp.session.wantRead());
    assert((nghttp2_session_want_write(raw.session) != 0) == cpp.session.wantWrite());
    assert((raw.sentGoaway != 0) == cpp.error.has_value());
    if (cpp.error) { // difference 4
        assert(cpp.error->code == std::error_code(raw.sentGoaway, nghttp2::reasonCategory()));
        assert(cpp.error->message == (raw.goawayText.empty() ? cpp.error->code.message() : raw.goawayText));
        assert(!raw.receive(in) && !cpp.session.receive(in) && !cpp.session.wantRead());
        assert(cpp.session.ping().error().code == cpp.error->code);
    }
    return !cpp.error;
}

// Four requests from a client, and everything that both sides write until all is quiet.
struct Recording {
    Bytes toServer, toClient;
    std::string clientLog, serverLog;
};
static std::string big(std::size_t n)
{
    std::string s;
    for (std::size_t i = 0; s.size() < n; ++i)
        s += std::to_string(i * i) + ' ';
    s.resize(n);
    return s;
}
template <class C>
static void askFor(C& c, std::size_t size)
{
    c.request(get);
    c.request(post, "hello");
    c.request(post, big(size), someTrailers);
    c.request(get, {}, someTrailers);
}
static void askFor(ClientSession& c, std::size_t size)
{
    assert(*c.request(get) == 1);
    assert(*c.request(post, "hello") == 3);
    assert(*c.request(post, bodyWith(big(size), someTrailers)) == 5);
    assert(*c.request(get, bodyWith({}, someTrailers)) == 7);
}
static Recording exchange(std::size_t size, const Options& options = {})
{
    Raw rawClient(false, options), rawServer(true, options);
    Client client(options);
    Server server(options);
    askFor(rawClient, size);
    askFor(client.session, size);
    Recording r;
    Bytes toServer, toClient;
    assert(step(rawClient, client, "", &toServer));
    assert(step(rawServer, server, "", &toClient));
    while (!toServer.empty() || !toClient.empty()) {
        const Bytes a = std::exchange(toServer, {}), b = std::exchange(toClient, {});
        r.toServer.insert(r.toServer.end(), a.begin(), a.end());
        r.toClient.insert(r.toClient.end(), b.begin(), b.end());
        assert(step(rawServer, server, a, &toClient));
        assert(step(rawClient, client, b, &toServer));
    }
    assert(client.seen->received.empty() && server.seen->received.empty()); // all closed
    r.clientLog = client.seen->log;
    r.serverLog = server.seen->log;
    return r;
}

static void testExchange()
{
    const Recording r = exchange(200000); // needs several windows
    assert(r.serverLog.find("headers 3 :method=POST :scheme=https :authority=a.example :path=/p !x-secret=s3cret\n") !=
           std::string::npos);
    assert(r.serverLog.find("data 3 hello\nend 3 0\n") != std::string::npos);
    assert(r.serverLog.find("trailers 5 x-sum=1234 x-more=\nend 5 0\n") != std::string::npos);
    assert(r.clientLog.find("headers 3 :status=200\n") != std::string::npos);
    assert(r.clientLog.find("data 3 hello\nend 3 0\nclosed 3 0\n") != std::string::npos);
    assert(r.clientLog.find("trailers 7 x-sum=1234 x-more=\nend 7 0\nclosed 7 0\n") != std::string::npos);

    std::string echoed;
    Client client;
    client.session = nghttp2::orThrow(ClientSession::create([&] {
        ClientHandlers h;
        h.data = [&](ClientSession&, Id, span<const std::uint8_t> d) { echoed += nghttp2::asText(d); };
        return h;
    }()));
    Server server;
    assert(client.session.request(post, big(200000)));
    for (Bytes b = client.send(); !b.empty(); b = client.send()) {
        assert(server.receive(b) == 0);
        assert(client.receive(server.send()) == 0);
    }
    assert(echoed == big(200000));
}

// A fresh pair of servers or clients reads a recording in pieces.
template <class Session, class Cut>
static std::string replay(const Bytes& bytes, Cut cut, std::size_t size, const Options& options = {})
{
    Raw raw(Cpp<Session>::server, options);
    Cpp<Session> cpp(options);
    if constexpr (!Cpp<Session>::server) {
        askFor(raw, size);
        askFor(cpp.session, size);
    }
    bool alive = step(raw, cpp, "");
    for (std::size_t at = 0; alive && at < bytes.size();) {
        const std::size_t n = std::min<std::size_t>(cut(at), bytes.size() - at);
        alive = step(raw, cpp, Input(bytes.data() + at, n));
        at += n;
    }
    return cpp.seen->log;
}

static void testCuts()
{
    const Recording r = exchange(300);
    const auto both = [&](auto cut, const char* what) {
        const std::string s = replay<ServerSession>(r.toServer, cut, 300);
        const std::string c = replay<ClientSession>(r.toClient, cut, 300);
        const auto count = [](const std::string& log, const std::string& sub) {
            std::size_t n = 0;
            for (std::size_t at = 0; (at = log.find(sub, at)) != log.npos; ++at)
                ++n;
            return n;
        };
        if (count(s, "end ") != 4 || count(c, "end ") != 4 || count(s, "closed ") != 4 || count(c, "closed ") != 4) {
            std::printf("%s\n%s\n%s\n", what, s.c_str(), c.c_str());
            assert(!"a message was lost");
        }
    };
    both([](std::size_t) { return std::size_t(1); }, "one byte at a time");
    for (std::size_t i = 1; i < std::max<std::size_t>(r.toServer.size(), r.toClient.size()); ++i)
        both([i](std::size_t at) { return at < i ? i - at : std::size_t(1) << 20; }, "two pieces");
}

static void testDamage()
{
    const Recording r = exchange(100);
    const auto whole = [](std::size_t) { return std::size_t(1) << 20; };
    std::size_t ends = 0;
    for (const int mask : {0x01, 0x80, 0xff}) {
        for (std::size_t i = 0; i < r.toServer.size(); ++i) {
            Bytes b = r.toServer;
            b[i] = static_cast<std::uint8_t>(b[i] ^ mask);
            ends += replay<ServerSession>(b, whole, 100) == r.serverLog;
        }
        for (std::size_t i = 0; i < r.toClient.size(); ++i) {
            Bytes b = r.toClient;
            b[i] = static_cast<std::uint8_t>(b[i] ^ mask);
            ends += replay<ClientSession>(b, whole, 100) == r.clientLog;
        }
    }
    assert(ends < r.toServer.size()); // most damage shows

    // Frames made of chance, after a good start: the connection preface and settings.
    std::mt19937 random(1);
    const auto pick = [&](std::uint32_t n) { return static_cast<std::uint32_t>(random() % n); };
    for (int i = 0; i < 1500; ++i) {
        Raw raw(true);
        Server server;
        Bytes in(r.toServer.begin(), r.toServer.begin() + 24 + 9 + 24);
        for (int frames = 0; frames < 12; ++frames) {
            const std::uint32_t length = pick(4) ? pick(3) * 4 + pick(2) * 6 : pick(40);
            const std::uint32_t id = pick(3) ? pick(6) : 0;
            const std::uint8_t head[] = {0, 0, static_cast<std::uint8_t>(length), static_cast<std::uint8_t>(pick(11)),
                                         static_cast<std::uint8_t>(pick(3) ? pick(8) : random()), 0, 0, 0,
                                         static_cast<std::uint8_t>(id)};
            in.insert(in.end(), std::begin(head), std::end(head));
            for (std::uint32_t n = 0; n < length; ++n) // often a header from HPACK's fixed table
                in.push_back(static_cast<std::uint8_t>(pick(2) ? 0x82 + pick(6) : pick(3) ? 0 : random()));
        }
        for (std::size_t at = 0, n; at < in.size(); at += n) {
            n = std::min<std::size_t>(1 + pick(60), in.size() - at);
            if (!step(raw, server, Input(in.data() + at, n)))
                break;
        }
    }
}

static Bytes frame(std::uint8_t type, std::uint8_t flags, Id id, Input payload)
{
    const auto byte = [](std::size_t n, int shift) { return static_cast<std::uint8_t>(n >> shift); };
    const auto u = static_cast<std::uint32_t>(id);
    Bytes b = {byte(payload.size(), 16), byte(payload.size(), 8), byte(payload.size(), 0), type, flags,
               byte(u, 24), byte(u, 16), byte(u, 8), byte(u, 0)};
    b.insert(b.end(), payload.begin(), payload.end());
    return b;
}
static const Bytes hpackGet = {0x82, 0x87, 0x84, 0x41, 0x01, 'a'}; // GET https / and :authority a
static Bytes hello()
{
    Bytes b;
    for (const char c : std::string_view(NGHTTP2_CLIENT_MAGIC, NGHTTP2_CLIENT_MAGIC_LEN))
        b.push_back(static_cast<std::uint8_t>(c));
    const Bytes settings = frame(NGHTTP2_SETTINGS, 0, 0, "");
    b.insert(b.end(), settings.begin(), settings.end());
    return b;
}
static Bytes operator+(Bytes a, const Bytes& b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}
static Bytes times(const Bytes& b, std::size_t n)
{
    Bytes all;
    while (n--)
        all.insert(all.end(), b.begin(), b.end());
    return all;
}

// Single mistakes of a peer, each with the code that the wrapper must give for it (step() compares it with C).
static void testBadPeer()
{
    struct Case {
        Bytes in;
        std::error_code code; // of receive() or send(); 0: the session goes on
    };
    const auto text = [](std::string_view s) { return Bytes(s.begin(), s.end()); };
    const Bytes request = frame(NGHTTP2_HEADERS, 5, 1, hpackGet);     // END_STREAM, END_HEADERS
    const Bytes openRequest = frame(NGHTTP2_HEADERS, 4, 1, hpackGet); // a body follows
    const Case cases[] = {
        {text("GET / HTTP/1.1\r\nHost: a\r\n\r\n"), errc::bad_client_magic},
        {text("PRI * HTTP/2.0\r\n\r\nSM\r\n\rX"), errc::bad_client_magic},
        {text("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n") + frame(NGHTTP2_PING, 0, 0, "12345678"), reason::protocol_error},
        {hello(), {}},
        {hello() + request, {}},
        {hello() + request + request, reason::stream_closed}, // the same number again
        {hello() + frame(NGHTTP2_DATA, 0, 1, "x"), reason::protocol_error}, // never opened
        {hello() + openRequest + frame(NGHTTP2_RST_STREAM, 0, 1, Input("\0\0\0\x08")) + frame(NGHTTP2_DATA, 0, 1, "x"), {}},
        {hello() + openRequest + frame(NGHTTP2_DATA, 1, 1, "x") + frame(NGHTTP2_DATA, 0, 1, "y"), reason::stream_closed},
        {hello() + frame(NGHTTP2_RST_STREAM, 0, 1, Input("\0\0\0\x08")), reason::protocol_error},
        {hello() + frame(NGHTTP2_RST_STREAM, 0, 1, "abc"), reason::frame_size_error},
        {hello() + frame(NGHTTP2_HEADERS, 5, 2, hpackGet), reason::protocol_error}, // a number only a server uses
        {hello() + frame(NGHTTP2_HEADERS, 5, 0, hpackGet), reason::protocol_error},
        {hello() + frame(NGHTTP2_HEADERS, 5, 1, Input("\xff\xff\xff\xff\xff\xff")), reason::compression_error},
        {hello() + frame(NGHTTP2_HEADERS, 1, 1, hpackGet) + frame(NGHTTP2_PING, 0, 0, "12345678"), reason::protocol_error},
        {hello() + frame(NGHTTP2_CONTINUATION, 4, 1, hpackGet), reason::protocol_error},
        {hello() + frame(NGHTTP2_WINDOW_UPDATE, 0, 0, Input("\0\0\0\0")), reason::protocol_error},
        {hello() + frame(NGHTTP2_WINDOW_UPDATE, 0, 0, Input("\x7f\xff\xff\xff")), reason::flow_control_error},
        {hello() + frame(NGHTTP2_SETTINGS, 1, 0, ""), {}}, // the answer to ours
        {hello() + times(frame(NGHTTP2_SETTINGS, 1, 0, ""), 2), reason::protocol_error}, // to nothing
        {hello() + frame(NGHTTP2_SETTINGS, 0, 0, Input("\0\x05\0\0\0\x01")), reason::protocol_error},
        {hello() + frame(NGHTTP2_SETTINGS, 0, 0, "abc"), reason::frame_size_error},
        {hello() + frame(NGHTTP2_PING, 0, 1, "12345678"), reason::protocol_error},
        {hello() + frame(NGHTTP2_PING, 1, 0, "12345678"), {}}, // an answer to no ping: C hands it out
        {hello() + frame(NGHTTP2_PUSH_PROMISE, 4, 1, hpackGet), reason::protocol_error},
        {hello() + frame(NGHTTP2_DATA, 0, 0, "x"), reason::protocol_error},
        {hello() + frame(NGHTTP2_DATA, 0, 1, std::string(16385, 'x')), reason::frame_size_error},
        {hello() + frame(NGHTTP2_GOAWAY, 0, 0, Input("\0\0\0\0\0\0\0\x0b" "too fast")), {}},
        {hello() + openRequest + times(frame(NGHTTP2_DATA, 0, 1, std::string(16384, 'x')), 4), {}}, // the window is given back
        // Limits against floods: C's own.
        {hello() + times(frame(NGHTTP2_PING, 0, 0, "12345678"), 1000), errc::flooded}, // with one for the settings
        {hello() + times(frame(NGHTTP2_PING, 0, 0, "12345678"), 900), {}},
        {hello() + times(frame(NGHTTP2_SETTINGS, 0, 0, ""), 1000), errc::flooded},
        {hello() + frame(NGHTTP2_HEADERS, 1, 1, hpackGet) + times(frame(NGHTTP2_CONTINUATION, 0, 1, ""), 9),
         errc::too_many_continuations},
        {hello() + frame(NGHTTP2_HEADERS, 1, 1, hpackGet) + times(frame(NGHTTP2_CONTINUATION, 0, 1, ""), 7) +
             frame(NGHTTP2_CONTINUATION, 4, 1, ""), {}},
        {hello() + openRequest + times(frame(NGHTTP2_DATA, 0, 1, ""), 200000), reason::enhance_your_calm},
    };
    for (const Case& c : cases) {
        Raw raw(true);
        Server server;
        const auto n = &c - cases;
        const bool alive = step(raw, server, c.in);
        const std::error_code code = server.error ? server.error->code : std::error_code();
        if (alive != !c.code || code != c.code) {
            std::printf("case %d: %s\n", static_cast<int>(n), code.message().c_str());
            assert(!"another error");
        }
    }

    // Requests opened and given up at once. The limit fills up again with time, so there are many more.
    Raw raw(true);
    Server server;
    bool alive = step(raw, server, hello());
    for (Id id = 1; alive && id < 100000; id += 2)
        alive = step(raw, server, frame(NGHTTP2_HEADERS, 4, id, hpackGet) + frame(NGHTTP2_RST_STREAM, 0, id, "\0\0\0\x08"));
    assert(!alive && server.error->code == reason::internal_error);

    // A server's mistakes.
    for (const Bytes& in : {text("HTTP/1.1 400 Bad Request\r\n\r\n"), frame(NGHTTP2_SETTINGS, 1, 0, ""),
                            frame(NGHTTP2_SETTINGS, 0, 0, "") + frame(NGHTTP2_HEADERS, 5, 2, Input("\x88")),
                            frame(NGHTTP2_SETTINGS, 0, 0, "") + frame(NGHTTP2_HEADERS, 5, 9, Input("\x88"))}) {
        Raw rawClient(false);
        Client client;
        rawClient.request(get);
        assert(client.session.request(get));
        assert(step(rawClient, client, "") && !step(rawClient, client, in));
        assert(client.error->code == reason::protocol_error);
    }
    // A push, though the client's settings forbid it: before they are confirmed only that stream is refused.
    Raw rawClient(false);
    Client client;
    rawClient.request(get);
    assert(client.session.request(get) && step(rawClient, client, ""));
    const Bytes push = frame(NGHTTP2_PUSH_PROMISE, 4, 1, Bytes{0, 0, 0, 2} + hpackGet);
    assert(step(rawClient, client, frame(NGHTTP2_SETTINGS, 0, 0, "") + push + frame(NGHTTP2_HEADERS, 5, 2, Input("\x88"))));
    assert(client.seen->log.empty());
    assert(!step(rawClient, client, frame(NGHTTP2_SETTINGS, 1, 0, "") + push));
}

// What raw nghttp2 on the other side makes of a header list sent without any check: true if it hands out all of it.
static bool accepted(const Headers& headers, char kind) // 'q' request, 's' response, 't' trailers of a request
{
    static std::unique_ptr<Raw> client, server;
    static int uses = 0;
    if (uses++ % 500 == 0) { // each bad list takes a token of C's flood limit
        client = std::make_unique<Raw>(false, Options(), false);
        server = std::make_unique<Raw>(true, Options(), false);
        assert(server->receive(client->send()) == 0 && client->receive(server->send()) == 0);
    }
    const auto submit = [](Raw& r, Id id, const Headers& h, std::uint8_t flags) {
        const auto v = Raw::nv(h, true);
        const Id rv = nghttp2_submit_headers(r.session, flags, id, nullptr, v.data(), v.size(), nullptr);
        assert(rv >= 0);
        return rv;
    };
    server->log.clear();
    const Id id = submit(*client, -1, kind == 'q' ? headers : get, 0);
    assert(server->receive(client->send()) == 0);
    Raw& to = kind == 's' ? *client : *server;
    Raw& from = kind == 's' ? *server : *client;
    if (kind == 's')
        assert(client->receive(server->send()) == 0);
    if (kind != 'q') {
        to.log.clear();
        submit(from, id, headers, kind == 't' ? NGHTTP2_FLAG_END_STREAM : 0);
    }
    assert(to.receive(from.send()) == 0);
    const char* event = kind == 't' ? "trailers" : kind == 's' && !headers.empty() && headers[0].value[0] == '1'
                                                       ? "informational" : "headers";
    std::string first = to.log.substr(0, to.log.find('\n') + 1);
    first.erase(std::remove(first.begin(), first.end(), '!'), first.end()); // C marks short cookies as sensitive
    const bool all = first == line(event, id, headers);
    nghttp2_submit_rst_stream(client->session, 0, id, NGHTTP2_CANCEL); // ends the stream if it is still there
    assert(server->receive(client->send()) == 0 && client->receive(server->send()) == 0);
    return all;
}

// The wrapper refuses a header list at the call exactly when the other side would not take all of it.
static void testHeaderRules()
{
    const char* names[] = {":method", ":scheme", ":path", ":authority", ":status", ":protocol", ":x", ":", "", "host",
                           "content-length", "te", "connection", "keep-alive", "proxy-connection", "transfer-encoding",
                           "upgrade", "accept", "Accept", "x y", "x\x80", "x:", "cookie", "priority", "x-1"};
    const std::string values[] = {"", "GET", "CONNECT", "OPTIONS", "G T", "http", "HTTPS", "1ttp", "ftp", "h+2", "+h", "/",
                                  "*", "/a b", "/a#b", "localhost", "a@b", "a b", "[::1]:80", "200", "204", "101", "100",
                                  "099", "99", "1000", "20x", "trailers", "TRAILERS", "gzip", "0", "007",
                                  "9223372036854775807", "9223372036854775808", "10000000000000000000", "-1", " x", "x ",
                                  "\tx", "a\tb", "a\nb", "a\rb", std::string("a\0b", 3), "\x7f", "\x80", "u=1, i"};
    std::mt19937 random(2);
    const auto pick = [&](std::size_t n) { return random() % n; };
    int good[3] = {}, bad[3] = {};
    for (int i = 0; i < 12000; ++i) {
        const int which = i % 3;
        Headers h = which == 0 ? get : which == 1 ? ok : Headers{};
        if (which != 2 && pick(2))
            h.push_back({"content-length", "5"});
        for (std::size_t changes = pick(4); changes; --changes) {
            const Header any = {names[pick(std::size(names))], values[pick(std::size(values))]};
            if (h.empty() || pick(3) == 0)
                h.insert(h.begin() + static_cast<std::ptrdiff_t>(pick(h.size() + 1)), any);
            else if (pick(4) == 0)
                h.erase(h.begin() + static_cast<std::ptrdiff_t>(pick(h.size())));
            else if (pick(4) == 0)
                std::swap(h[0], h[pick(h.size())]);
            else
                h[pick(h.size())].value = any.value;
        }
        if (which == 2 && h.empty())
            continue; // no trailers at all
        const auto e = nghttp2::shared::check(h, which == 0   ? nghttp2::shared::Kind::Request
                                                 : which == 1 ? nghttp2::shared::Kind::Response
                                                              : nghttp2::shared::Kind::Trailers);
        assert(!e || e->code == errc::http_header || e->code == errc::http_messaging);
        const bool raw = accepted(h, "qst"[which]);
        // Stricter on purpose: RFC 9110 has no content-length in trailers; C takes it if the headers had none.
        if (!raw != e.has_value() && !(which == 2 && nghttp2::find(h, "content-length"))) {
            std::printf("%s%s\n", line("list", which, h).c_str(), e ? e->message.c_str() : "accepted");
            assert(!"another verdict than the other side's");
        }
        ++(e ? bad : good)[which];
    }
    for (const int w : {0, 1, 2}) {
        std::printf("header lists: %d accepted, %d refused\n", good[w], bad[w]);
        assert(good[w] > 200 && bad[w] > 200);
    }

    // The same through the calls: nothing is sent, and the session goes on.
    Client c;
    assert(!c.send().empty());
    auto r = c.session.request({{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {":authority", "a"}, {"Accept", "x"}});
    assert(r.error().code == errc::http_header && r.error().message.find("header \"Accept\": ") == 0);
    r = c.session.request({{"accept", "x"}, {":method", "GET"}});
    assert(r.error().code == errc::http_header && r.error().message.find("header \":method\": ") == 0);
    assert(c.session.request({}).error().code == errc::http_messaging);
    assert(!c.session.wantWrite() && *c.session.request(get) == 1);

    // The size of what is sent: C drops a request that is too big later, and leaves a response unsent for ever.
    for (const std::size_t over : {0, 1}) {
        Headers h = get;
        h.push_back({"x", ""});
        std::size_t size = 17;
        for (const Header& one : h)
            size += 12 + one.name.size() + one.value.size();
        h.back().value.assign(65536 - size + over, 'x');
        Raw raw(false);
        Client client;
        raw.request(h);
        const auto stream = client.session.request(h);
        assert(stream.has_value() == !over);
        const Bytes sent = raw.send();
        assert((sent.size() > 1000) == !over);
        if (over)
            assert(stream.error().code == errc::frame_size_error && raw.log == "closed 1 7\n"); // REFUSED_STREAM
        else
            assert(sent == client.send());
    }

    // Difference 2: what C does by itself with a header that is not valid.
    const Bytes in = hello() + frame(NGHTTP2_HEADERS, 5, 1, hpackGet + Bytes{0x00, 0x01, 'x', 0x02, ' ', '1'});
    Raw lax(true, Options(), false), strict(true);
    Server server;
    assert(lax.receive(in) == 0 && lax.log.find("headers 1 :method=GET :scheme=https :path=/ :authority=a\n") == 0);
    assert(step(strict, server, in) && server.seen->log == "closed 1 1\n"); // PROTOCOL_ERROR
}

// The limit for the headers of one message, on by itself (difference 3).
static void testHeaderLimit()
{
    const auto request = [](std::size_t count, std::size_t size) {
        Bytes block = hpackGet;
        for (std::size_t i = 0; i < count; ++i) { // "x: xxx" without the table and Huffman; the size in 7 bits
            block.insert(block.end(), {0x00, 0x01, 'x', static_cast<std::uint8_t>(size)});
            block.insert(block.end(), size, 'x');
        }
        Bytes all = hello();
        for (std::size_t at = 0; at < block.size(); at += 16384) {
            const std::size_t n = std::min<std::size_t>(16384, block.size() - at);
            all = all + frame(static_cast<std::uint8_t>(at ? NGHTTP2_CONTINUATION : NGHTTP2_HEADERS),
                              static_cast<std::uint8_t>((at ? 0 : 1) | (at + n == block.size() ? 4 : 0)), 1,
                              Input(block.data() + at, n));
        }
        return all;
    };
    // The four of hpackGet count 7+3 + 7+5 + 5+1 + 10+1 + 4*32 = 167 bytes, one "x: xxx" 1 + size + 32.
    Options o;
    o.settings.maxHeaderListSize = 167 + 100 * (33 + 50);
    for (const std::size_t count : {100, 101}) {
        Raw raw(true, o);
        Server server(o);
        assert(step(raw, server, request(count, 50)));
        assert((server.seen->log == "closed 1 1\n") == (count == 101));
        assert((server.seen->log.find("end 1 ") != std::string::npos) == (count == 100));
    }
    Raw raw(true), unlimited(true, Options(), true, false);
    Server server;
    const Bytes in = request(1500, 40); // 62 kB on the wire, 109 kB with C's overhead
    assert(step(raw, server, in) && server.seen->log == "closed 1 1\n");
    assert(unlimited.receive(in) == 0 && unlimited.log.find("end 1 ") != std::string::npos);

    // 1 MiB allowed: headers in 13 frames arrive, though C stops after 9.
    o.settings.maxHeaderListSize = 1 << 20;
    Raw nine(true, o);
    Server large(o);
    const Bytes manyFrames = request(2000, 100);
    assert(nine.receive(manyFrames) == NGHTTP2_ERR_TOO_MANY_CONTINUATIONS);
    assert(large.receive(manyFrames) == 0 && large.seen->log.find("end 1 ") != std::string::npos);
    // One value of 66000 bytes: C's own limit, and the end of the connection.
    Bytes block = hpackGet + Bytes{0x00, 0x01, 'x', 0x7f, 0xd1, 0x82, 0x04};
    block.insert(block.end(), 16000 - block.size(), 'x');
    Raw rawHuge(true, o);
    Server huge(o);
    assert(!step(rawHuge, huge, hello() + frame(NGHTTP2_HEADERS, 1, 1, block)));
    assert(huge.error->code == reason::compression_error);
}

static void testWindows()
{
    // A client that may not send any body until it is told.
    Options zero;
    zero.settings.streamWindow = 0;
    Raw rawClient(false), rawServer(true, zero);
    Client client;
    Server server(zero);
    Bytes toServer, toClient;
    assert(step(rawServer, server, "", &toClient) && step(rawClient, client, toClient, &toServer));
    rawClient.request(post, "body");
    assert(client.session.request(post, "body"));
    assert(client.session.peerSettings().streamWindow == 0 && client.session.peerSettings().maxConcurrentStreams == 100 &&
           client.session.peerSettings().maxHeaderListSize == 65536 && client.session.peerSettings().maxFrameSize == 16384);
    toClient.clear();
    assert(step(rawClient, client, "", &toServer) && !client.session.wantWrite());
    assert(step(rawServer, server, toServer, &toClient) && server.seen->log.find("data") == std::string::npos);
    nghttp2::Settings open;
    const nghttp2_settings_entry iv[] = {{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 100},
                                         {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, 65535},
                                         {NGHTTP2_SETTINGS_MAX_FRAME_SIZE, 16384},
                                         {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, 65536}};
    assert(nghttp2_submit_settings(rawServer.session, 0, iv, 4) == 0 && server.session.changeSettings(open));
    assert(step(rawServer, server, "", &toClient));
    toServer.clear();
    assert(step(rawClient, client, toClient, &toServer) && step(rawServer, server, toServer));
    assert(server.seen->log.find("data 1 body\nend 1 0\n") != std::string::npos);

    // The reader holds back: the peer sends one window and waits for consume().
    Options slow;
    slow.manualConsume = true;
    slow.settings.streamWindow = 30000;
    slow.connectionWindow = 100000;
    Raw rawSlow(true, slow);
    Server slowServer(slow);
    const auto& log = slowServer.seen->log;
    const auto got = [&] { return static_cast<std::size_t>(std::count(log.begin(), log.end(), 'z')); };
    Client sender;
    assert(sender.session.request(post, std::string(100000, 'z')));
    const auto pump = [&] {
        Bytes answer;
        assert(step(rawSlow, slowServer, sender.send(), &answer) && sender.receive(answer) == 0);
    };
    const auto consume = [&](std::size_t n) {
        assert(nghttp2_session_consume(rawSlow.session, 1, n) == 0 && slowServer.session.consume(1, n));
        pump();
        pump();
    };
    // The settings come after the first bytes, so the first window is the one that HTTP/2 starts with.
    pump();
    pump();
    pump();
    const std::size_t first = got();
    assert(first >= 30000 && first <= 65535 && !sender.session.wantWrite());
    assert(slowServer.session.consume(1, first + 1).error().code == errc::invalid_argument);
    assert(slowServer.session.consume(99, 1) && slowServer.session.consume(1, 0)); // no such stream; nothing
    {
        Server once(slow); // not the same bytes twice, and from inside the handler too
        assert(once.receive(hello() + frame(NGHTTP2_HEADERS, 4, 1, hpackGet) + frame(NGHTTP2_DATA, 0, 1, "abc")) == 0);
        assert(once.session.consume(1, 2) && once.session.consume(1, 2).error().code == errc::invalid_argument);
        ServerHandlers inside;
        int consumed = 0;
        inside.data = [&](ServerSession& s, Id id, span<const std::uint8_t> data) {
            assert(s.consume(id, data.size()));
            ++consumed;
        };
        Server eager(std::move(inside), slow);
        assert(eager.receive(hello() + frame(NGHTTP2_HEADERS, 4, 1, hpackGet) + frame(NGHTTP2_DATA, 0, 1, "abc")) == 0);
        assert(consumed == 1);
    }
    pump();
    assert(got() == first);
    consume(first);
    assert(got() == first + 30000);
    consume(30000);
    consume(100000 - first - 30000);
    assert(got() == 100000 && log.find("end 1 ") != std::string::npos);
    assert(server.session.consume(1, 1).error().code == errc::invalid_state); // without manualConsume

    // Difference 8. Streams given up with their data not consumed: the connection's window must not run out.
    Raw leaky(true, slow);
    Server tight(slow);
    const Bytes body = frame(NGHTTP2_DATA, 0, 1, std::string(16000, 'x'));
    std::size_t rawTotal = 0, total = 0;
    assert(leaky.receive(hello()) == 0 && tight.receive(hello()) == 0);
    for (Id id = 1; id < 41; id += 2) {
        Bytes data = body;
        data[8] = static_cast<std::uint8_t>(id);
        const Bytes in = frame(NGHTTP2_HEADERS, 4, id, hpackGet) + data + frame(NGHTTP2_RST_STREAM, 0, id, "\0\0\0\x08");
        rawTotal += leaky.sentGoaway == 0 && leaky.receive(in) == 0 && (leaky.send(), leaky.sentGoaway == 0);
        total += tight.receive(in) == 0 && (tight.send(), !tight.error);
    }
    assert(total == 20 && rawTotal == 6); // 6 * 16000 < 100000
    // A data handler that is not there has consumed all.
    Cpp<ServerSession> deaf{ServerHandlers{}, slow};
    assert(deaf.receive(hello() + frame(NGHTTP2_HEADERS, 4, 1, hpackGet)) == 0);
    for (int i = 0; i < 20; ++i)
        assert(deaf.receive(body) == 0 && (deaf.send(), !deaf.error));

    Options bad;
    bad.connectionWindow = 0x80000000u;
    assert(ClientSession::create({}, bad).error().code == errc::invalid_argument);
    bad = {};
    bad.settings.streamWindow = 0x80000000u;
    assert(ServerSession::create({}, bad).error().code == errc::invalid_argument);
    bad = {};
    bad.settings.maxFrameSize = 16383;
    assert(ServerSession::create({}, bad).error().code == errc::invalid_argument);
    assert(server.session.changeSettings(bad.settings).error().code == errc::invalid_argument);
    assert(server.session.ping()); // still good
    (void)exchange(70000, Options{{100, 1000, 20000, 1000}, 200000, false}); // other windows, the same as C
}

// Bodies from a source: wait and resume, and all the ways to fail.
static void testSources()
{
    std::string ready;
    bool last = false;
    int calls = 0;
    const auto owner = std::make_shared<int>(0);
    const auto source = [&, owner](span<std::uint8_t> out) {
        ++calls;
        const std::size_t n = std::min<std::size_t>(ready.size(), out.size());
        std::copy_n(ready.begin(), n, out.begin());
        ready.erase(0, n);
        return last && ready.empty() ? Chunk::end(n) : n ? Chunk::more(n) : Chunk::wait();
    };
    Client client;
    Server server;
    const auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            assert(server.receive(client.send()) == 0);
            assert(client.receive(server.send()) == 0);
        }
    };
    const Id id = *client.session.request(post, source);
    assert(client.session.resume(id) && calls == 0); // it was not asked yet
    pump();
    assert(calls == 1 && !client.session.wantWrite());
    ready = "one ";
    pump();
    assert(calls == 1); // nobody said resume
    assert(client.session.resume(id) && client.session.resume(id) && client.session.wantWrite());
    pump();
    assert(calls == 3 && server.seen->log.find("data 1 one \n") != std::string::npos);
    ready = "two";
    last = true;
    assert(client.session.resume(id));
    pump();
    assert(calls == 4 && client.seen->log.find("data 1 one two\nend 1 0\nclosed 1 0\n") != std::string::npos);
    assert(owner.use_count() == 2); // the session let go of its copy
    assert(client.session.resume(id).error().code == errc::stream_closed);

    // Failures: the stream is reset with INTERNAL_ERROR, the other one and the session go on, and no byte is lost.
    struct Failure {
        const char* what;
        nghttp2::Source source;
        std::error_code code; // from send(); none: only the stream tells
    };
    const auto after = [](Chunk c) {
        return [c, n = 0](span<std::uint8_t> out) mutable {
            out[0] = 'h';
            return n++ ? c : Chunk::more(1);
        };
    };
    const Failure failures[] = {
        {"fail", after(Chunk::fail()), {}},
        {"too much", after(Chunk::more(16385)), errc::invalid_argument},
        {"too much at the end", after(Chunk::end(std::size_t(-1))), errc::invalid_argument},
        {"nothing", after(Chunk::more(0)), errc::invalid_argument},
        {"trailers", after(Chunk::end(0, {{"X", "1"}})), errc::http_header},
        {"pseudo trailers", after(Chunk::end(1, {{":status", "1"}})), errc::http_header},
        {"throws", [n = 0](span<std::uint8_t> out) mutable -> Chunk {
             out[0] = 'h';
             if (n++)
                 throw std::runtime_error("disk");
             return Chunk::more(1);
         }, {}},
    };
    for (const Failure& f : failures) {
        const bool throws = f.what == std::string_view("throws");
        Client c;
        Server s;
        assert(c.session.request(post, f.source) && c.session.request(post, f.source) && c.session.request(post, "good"));
        int errors = 0;
        while (c.session.wantWrite()) {
            try {
                const auto r = c.session.send();
                if (!r) {
                    assert(r.error().code == f.code);
                    ++errors;
                } else {
                    assert(s.receive(*r) == 0);
                }
            } catch (const std::runtime_error& e) {
                assert(throws && e.what() == std::string_view("disk"));
                ++errors;
            }
        }
        assert(errors == (throws || f.code ? 2 : 0));
        assert(c.receive(s.send()) == 0);
        for (const char* cut : {"data 1 h\nclosed 1 2\n", "data 3 h\nclosed 3 2\n"}) {
            const std::string_view all(cut);
            assert(s.seen->log.find(all.substr(0, 9)) != std::string::npos &&
                   s.seen->log.find(all.substr(9)) != std::string::npos);
            assert(c.seen->log.find(all.substr(9)) != std::string::npos);
        }
        assert(c.seen->log.find("data 5 good\nend 5 0\nclosed 5 0\n") != std::string::npos);
    }

    // Kinds of bodies.
    std::string text = "text";
    const Bytes bytes = {'t', 'e', 'x', 't'};
    const std::string_view view = text;
    char buffer[] = "text";
    (void)buffer;
    for (Body b : {Body(text), Body("text"), Body(bytes), Body(view), Body(std::string("text")), Body(Bytes(bytes)),
                   Body(Input(bytes))}) {
        Client c;
        assert(!b.empty() && c.session.request(post, std::move(b)));
        Server s;
        assert(s.receive(c.send()) == 0 && s.seen->log.find("data 1 text\nend 1") != std::string::npos);
    }
    assert(text == "text" && Body("").empty() && Body().empty() && Body(Bytes()).empty() && Body(nghttp2::Source()).empty());
    static_assert(!std::is_constructible_v<Body, char*> && !std::is_constructible_v<Body, char (&)[8]> &&
                  !std::is_constructible_v<Body, int> && !std::is_constructible_v<Body, std::nullptr_t>);
    static_assert(!std::is_constructible_v<Input, const char*> && !std::is_constructible_v<Input, std::nullptr_t>);
    assert(Input("a\0b").size() == 3 && Input("").empty());
}

struct Oops {
    int n;
};

// Every handler throws, in receive() or in send().
static void testThrowingHandlers()
{
    const auto check = [](auto& throwing, auto& peer, const char* what) {
        int caught = 0;
        for (int i = 0; i < 6 && !caught; ++i) {
            try {
                assert(peer.receive(throwing.send()) == 0);
                assert(throwing.receive(peer.send()) == 0);
            } catch (const Oops& o) {
                caught = o.n;
            }
        }
        if (caught != 42)
            std::printf("%s: not thrown\n", what);
        assert(caught == 42);
        auto& s = throwing.session; // defined: over, and it says so
        assert(!s.wantRead() && !s.wantWrite());
        assert(s.receive("x").error().code == errc::callback_failure && s.send().error().code == errc::callback_failure);
        assert(s.ping().error().code == errc::callback_failure && s.reset(1).error().code == errc::callback_failure);
        assert(s.peerSettings().maxFrameSize == 16384);
    };
    for (int which = 0; which < 8; ++which) {
        ClientHandlers h;
        if (which == 0) h.headers = [](auto&&...) { throw Oops{42}; };
        if (which == 1) h.informational = [](auto&&...) { throw Oops{42}; };
        if (which == 2) h.data = [](auto&&...) { throw Oops{42}; };
        if (which == 3) h.trailers = [](auto&&...) { throw Oops{42}; };
        if (which == 4) h.end = [](auto&&...) { throw Oops{42}; };
        if (which == 5) h.closed = [](auto&&...) { throw Oops{42}; };
        if (which == 6) h.pong = [](auto&&...) { throw Oops{42}; };
        if (which == 7) h.goaway = [](auto&&...) { throw Oops{42}; };
        Client c(std::move(h));
        ServerHandlers answer;
        answer.headers = [](ServerSession& s, Id id, Headers) {
            const Headers early = {{":status", "103"}, {"link", "x"}};
            assert(s.respond(id, early));
            assert(s.respond(id, ok, bodyWith("body", someTrailers)));
            assert(s.shutdown());
        };
        Server s(std::move(answer));
        assert(c.session.request(get) && c.session.ping());
        check(c, s, std::to_string(which).c_str());
    }
    // In send(): the stream closes when its last bytes are written.
    ServerHandlers h;
    h.headers = [](ServerSession& s, Id id, Headers) { assert(s.respond(id, ok, "x")); };
    h.closed = [](ServerSession&, Id, std::error_code) { throw Oops{42}; };
    Server s(std::move(h));
    Client c;
    assert(c.session.request(get));
    check(s, c, "closed in send()");
}

// Calls from inside a handler.
static void testInside()
{
    // Not allowed, and harmless.
    int asked = 0;
    ServerHandlers h;
    h.headers = [&](ServerSession& s, Id id, Headers) {
        assert(s.receive("x").error().code == errc::invalid_state && s.send().error().code == errc::invalid_state);
        assert(s.respond(id, ok, [&, id](span<std::uint8_t> out) {
            ++asked;
            assert(s.receive("x").error().code == errc::invalid_state && s.send().error().code == errc::invalid_state);
            assert(s.resume(id).error().code == errc::invalid_state);
            assert(s.ping() && s.resume(id).error().code == errc::invalid_state);
            out[0] = 'x';
            return Chunk::end(1);
        }));
        assert(s.respond(id, ok).error().code == errc::invalid_stream_state); // difference 7
        assert(s.respond(id + 2, ok).error().code == errc::stream_closed);
        assert(s.respond(id, {}).error().code == errc::http_messaging);
    };
    Server s(std::move(h));
    Client c;
    assert(c.session.request(get) && s.receive(c.send()) == 0 && c.receive(s.send()) == 0);
    assert(asked == 1 && c.seen->log == "headers 1 :status=200\ndata 1 x\nend 1 0\nclosed 1 0\n");

    // A body where there can be none: the other side would refuse the whole answer.
    const Headers head = {{":method", "HEAD"}, {":scheme", "https"}, {":authority", "a"}, {":path", "/"}};
    for (const char* status : {"200", "103", "204", "304"}) {
        const Headers& request = status == std::string_view("200") ? head : get;
        ServerHandlers no;
        no.headers = [&](ServerSession& session, Id id, Headers) {
            const Headers answer = {{":status", status}, {"x", "y"}};
            assert(session.respond(id, answer, "body").error().code == errc::http_messaging);
            assert(session.respond(id, answer)); // the call before changed nothing
        };
        Server strict(std::move(no));
        Client asks;
        assert(asks.session.request(request) && strict.receive(asks.send()) == 0 && asks.receive(strict.send()) == 0);
        const std::string end = status == std::string_view("103") ? "" : "end 1 0\nclosed 1 0\n";
        assert(asks.seen->log == (end.empty() ? "informational 1 :status=" : "headers 1 :status=") + std::string(status) +
                                     " x=y\n" + end);
        // C sends the body, and the client gives up the stream.
        Raw sends(true, Options(), true), takes(false);
        takes.request(request);
        sends.server = false; // do not echo
        assert(sends.receive(takes.send()) == 0);
        sends.respond(1, {{":status", status}}, "body");
        assert(takes.receive(sends.send()) == 0);
        takes.send();
        assert(takes.log.find("closed 1 1\n") != std::string::npos);
    }

    // Reset in the headers handler: nothing but closed comes after it, and no answer goes out.
    std::string log;
    ServerHandlers r;
    r.headers = [&](ServerSession& session, Id id, Headers) {
        log += "headers ";
        assert(session.reset(id, reason::enhance_your_calm) && session.reset(id));
        assert(session.respond(id, ok).error().code == errc::stream_closing);
    };
    r.data = [&](auto&&...) { log += "data "; };
    r.end = [&](auto&&...) { log += "end "; };
    r.closed = [&](ServerSession& session, Id id, std::error_code why) {
        log += "closed " + why.message();
        assert(session.reset(id) && session.respond(id, ok).error().code == errc::stream_closed);
    };
    for (const std::string body : {"", "x"}) {
        log.clear();
        Server rs(r);
        Client rc;
        assert(rc.session.request(get, body) && rs.receive(rc.send()) == 0 && rc.receive(rs.send()) == 0);
        assert(log == "headers closed ENHANCE_YOUR_CALM" && rc.seen->log == "closed 1 11\n");
    }

    // The session is destroyed or moved by its own handler, in receive() and in send(), and by a source.
    for (const bool move : {false, true}) {
        for (const int where : {0, 1, 2}) {
            std::optional<ServerSession> session, other;
            int after = 0;
            const auto act = [&] {
                if (move)
                    other = std::move(*session);
                else
                    session.reset();
            };
            ServerHandlers d;
            d.headers = [&, where](ServerSession& me, Id id, Headers) {
                if (where == 0) {
                    act();
                    if (move)
                        assert(other->respond(id, ok, "x") && me.respond(id, ok).error().code == errc::invalid_state);
                } else {
                    assert(me.respond(id, ok, [&, where](span<std::uint8_t> out) {
                        if (where == 1)
                            act();
                        out[0] = 'x';
                        return Chunk::end(1);
                    }));
                }
            };
            d.end = [&](ServerSession& me, Id) {
                ++after;
                assert(where != 0 || &me == &*other);
            };
            d.closed = [&, where](auto&&...) {
                if (where == 2)
                    act();
            };
            session = nghttp2::orThrow(ServerSession::create(std::move(d)));
            Client client;
            assert(client.session.request(get));
            std::error_code code;
            const auto received = session->receive(client.send());
            if (!received)
                code = received.error().code;
            while (!code && (move && other ? *other : *session).wantWrite()) {
                const auto sent = (move && other ? *other : *session).send();
                if (sent)
                    assert(client.receive(*sent) == 0);
                else
                    code = sent.error().code;
            }
            assert((code == errc::callback_failure) == !move && other.has_value() == move && session.has_value() == move);
            assert(after == (where == 0 && !move ? 0 : 1));
            if (move) {
                assert(client.seen->log == "headers 1 :status=200\ndata 1 x\nend 1 0\nclosed 1 0\n");
                assert(session->send().error().code == errc::invalid_state && !session->wantRead() && !session->wantWrite());
                *session = std::move(*other); // and back
                ServerSession& same = *session;
                *session = std::move(same);
                assert(session->ping());
                ServerSession* seen = nullptr; // handlers get the object that was assigned to
                ServerHandlers who;
                who.headers = [&](ServerSession& me, Id, Headers) { seen = &me; };
                *session = nghttp2::orThrow(ServerSession::create(std::move(who)));
                assert(session->receive(hello() + frame(NGHTTP2_HEADERS, 5, 1, hpackGet)) && seen == &*session);
            }
        }
    }
}

// The session goes away with something its own body held, while send() closes that stream.
static void testDestroyedByBody()
{
    std::optional<ClientSession> session = nghttp2::orThrow(ClientSession::create({}));
    int destroyed = 0;
    {
        const std::shared_ptr<int> last(new int(0), [&](int* p) {
            delete p;
            session.reset();
            ++destroyed;
        });
        assert(session->request(post, [last](span<std::uint8_t>) { return Chunk::wait(); }));
    }
    while (session->wantWrite())
        assert(session->send());
    assert(session->reset(1) && destroyed == 0);
    const auto r = session->send(); // writes RST_STREAM, which closes the stream
    assert(destroyed == 1 && !session && r.error().code == errc::callback_failure);

    // The same with another stream that has bytes to send: its source must not run any more.
    session = nghttp2::orThrow(ClientSession::create({}));
    assert(session->receive(frame(NGHTTP2_SETTINGS, 0, 0, Input("\0\x03\0\0\0\x01")))); // one stream at once
    assert(session->request(post, [&](span<std::uint8_t> out) {
        assert(session);
        return Chunk::more(out.size());
    }));
    {
        const std::shared_ptr<int> last(new int(0), [&](int* p) {
            delete p;
            session.reset();
        });
        assert(session->request(post, [last](span<std::uint8_t>) { return Chunk::wait(); }));
    }
    for (int i = 0; i < 5; ++i)
        assert(session->send());
    assert(session->reset(3) && session->send().error().code == errc::callback_failure && !session);
}

// A message that the peer cuts off "without an error": closed has no reason, but end does not come.
static void testCutOff()
{
    Raw raw(false);
    Client client;
    raw.request(get);
    assert(client.session.request(get) && step(raw, client, ""));
    assert(step(raw, client, frame(NGHTTP2_SETTINGS, 0, 0, "") + frame(NGHTTP2_HEADERS, 4, 1, Input("\x88")) +
                                 frame(NGHTTP2_DATA, 0, 1, "abc") + frame(NGHTTP2_RST_STREAM, 0, 1, Input("\0\0\0\0"))));
    assert(client.seen->log == "headers 1 :status=200\ndata 1 abc\nclosed 1 0\n");
}

static void testEndings()
{
    // Graceful: the request that was on its way when the server decided to stop is served, a later one refused.
    Client c;
    Server s;
    assert(s.receive(c.send()) == 0 && c.receive(s.send()) == 0);
    assert(c.session.request(post, "late"));
    const Bytes onItsWay = c.send();
    assert(s.session.shutdown() && s.session.shutdown());
    const Bytes notice = s.send();
    assert(s.receive(onItsWay) == 0 && s.session.wantRead());
    assert(c.receive(notice) == 0 && c.seen->log.find("goaway 2147483647 0\n") != std::string::npos);
    assert(c.session.request(get).error().code == errc::start_stream_not_allowed);
    assert(c.receive(s.send()) == 0 && c.seen->log.find("data 1 late\nend 1 0\nclosed 1 0\n") != std::string::npos);
    assert(s.receive(c.send()) == 0);
    assert(c.receive(s.send()) == 0);
    assert(!s.session.wantRead() && !s.session.wantWrite() && !c.session.wantRead() && !c.session.wantWrite() && !s.error);
    assert(s.seen->log.find("pong") == std::string::npos); // the ping inside shutdown() is not the caller's

    // An answer longer than the window is still being written when the last GOAWAY goes out: it arrives whole.
    ServerHandlers h;
    h.headers = [](ServerSession& session, Id id, Headers) {
        assert(session.respond(id, ok, std::string(200000, 'z')) && session.shutdown());
    };
    Server writing(std::move(h));
    Client reading;
    assert(reading.session.request(get));
    for (int i = 0; i < 20; ++i)
        assert(writing.receive(reading.send()) == 0 && reading.receive(writing.send()) == 0);
    const std::string& all = reading.seen->log;
    assert(std::count(all.begin(), all.end(), 'z') == 200000 && all.find("goaway 1 0\n") != std::string::npos);
    assert(all.find("end 1 0\nclosed 1 0\n") != std::string::npos && !writing.session.wantRead());

    // The client's side of it: what is open finishes.
    Client c2;
    Server s2;
    assert(c2.session.request(post, "x") && c2.session.shutdown());
    assert(c2.session.request(get).error().code == errc::start_stream_not_allowed);
    assert(s2.receive(c2.send()) == 0 && c2.receive(s2.send()) == 0);
    assert(c2.seen->log.find("end 1 0\nclosed 1 0\n") != std::string::npos && !c2.session.wantRead());

    // At once, with a reason. It is the caller's own, so send() reports no error.
    Client c3;
    Server s3;
    assert(c3.session.request(post, [](span<std::uint8_t>) { return Chunk::wait(); }) && s3.receive(c3.send()) == 0);
    assert(s3.session.terminate(reason::enhance_your_calm) && c3.receive(s3.send()) == 0);
    assert(!s3.error && !s3.session.wantRead() && !s3.session.wantWrite());
    assert(c3.seen->log.find("goaway 1 11\n") != std::string::npos);
    Server twice; // C sends the first reason, and it is still the caller's own
    assert(twice.session.terminate(reason::enhance_your_calm) && twice.session.terminate());
    assert(!twice.send().empty() && !twice.error && !twice.session.wantWrite());

    // A request above the last one the server takes comes back as refused, so it can be sent again.
    Raw rawClient(false);
    Client c4;
    rawClient.request(get);
    assert(c4.session.request(get) && step(rawClient, c4, ""));
    assert(step(rawClient, c4, frame(NGHTTP2_SETTINGS, 0, 0, "") + frame(NGHTTP2_GOAWAY, 0, 0, Input("\0\0\0\0\0\0\0\0"))));
    assert(c4.seen->log == "goaway 0 0\nclosed 1 7\n");

    // Difference 9: too many requests wait for their turn.
    Raw rawMany(false);
    Client many;
    int n = 0;
    while (many.session.request(get))
        ++n;
    assert(n == 4000 - 1 && many.session.request(get).error().code == errc::start_stream_not_allowed); // and our settings
    const Bytes hundred = frame(NGHTTP2_SETTINGS, 0, 0, Input("\0\x03\0\0\0\x64")); // streams at once
    assert(many.receive(hundred) == 0); // still good
    for (int i = 0; i < 5001; ++i)
        rawMany.request(get);
    assert(rawMany.receive(hundred) == NGHTTP2_ERR_FLOODED);
    // One that still waits is given up.
    assert(!many.send().empty() && !many.session.wantWrite());
    assert(many.session.reset(7001) && many.send().empty());
    assert(many.seen->log == line("closed", 7001, NGHTTP2_CANCEL));

    // A server that answers 5001 streams before it sends anything: C takes that for a flood.
    Options wide;
    wide.settings.maxConcurrentStreams = 6000;
    Bytes requests = hello();
    for (Id id = 1; id < 2 * 5001; id += 2) {
        const Bytes one = frame(NGHTTP2_HEADERS, 5, id, hpackGet);
        requests.insert(requests.end(), one.begin(), one.end());
    }
    Raw rawWide(true, wide);
    Server wideServer(wide);
    const Bytes check = frame(NGHTTP2_PING, 0, 0, "12345678");
    assert(rawWide.receive(requests) == NGHTTP2_ERR_FLOODED);
    assert(wideServer.receive(requests) == 0 && wideServer.receive(check) == 0);
    assert(wideServer.send().size() > 5001 * 9 && !wideServer.error && wideServer.seen->received.empty());
    // More streams than create() was told of: an error for the answer, not the end of the session.
    int answered = 0, refused = 0;
    ServerHandlers late;
    late.headers = [&](ServerSession& session, Id id, Headers) {
        const auto r = session.respond(id, ok);
        ++(r ? answered : refused);
        assert(r || r.error().code == errc::invalid_state);
    };
    Server raised(std::move(late));
    assert(raised.session.changeSettings(wide.settings) && raised.receive(requests) == 0 && raised.receive(check) == 0);
    assert(refused > 0 && answered + refused == 5001 && answered > 3900 && !raised.send().empty() && !raised.error);

    // No numbers left for streams.
    forcedNextId = 0x80000001u;
    Client worn;
    assert(worn.session.request(get).error().code == errc::stream_id_not_available);
    forcedNextId = 0;

    // Destroyed with streams open, in both directions, and data waiting.
    const auto owner = std::make_shared<int>(0);
    {
        Client a;
        Server b;
        for (int i = 0; i < 150; ++i) // over the server's limit of 100
            assert(a.session.request(post, [owner](span<std::uint8_t> out) { return Chunk::more(out.size()); }));
        const auto some = a.session.send();
        assert(some && b.receive(*some) == 0);
        for (int i = 0; i < 20; ++i)
            assert(b.receive(*a.session.send()) == 0);
        assert(owner.use_count() == 151);
    }
    assert(owner.use_count() == 1);
}

static void testErrors()
{
    for (const errc e : {errc::invalid_argument, errc::stream_id_not_available, errc::stream_closed, errc::stream_closing,
                         errc::invalid_stream_state, errc::start_stream_not_allowed, errc::invalid_state,
                         errc::frame_size_error, errc::http_header, errc::http_messaging, errc::nomem,
                         errc::callback_failure, errc::bad_client_magic, errc::flooded, errc::too_many_continuations}) {
        const std::error_code c = e;
        assert(c.message() == nghttp2_strerror(static_cast<int>(e)) && c.message() != nghttp2_strerror(-1));
        assert(c.category().name() == std::string_view("nghttp2"));
    }
    for (std::uint32_t r = 0; r < 14; ++r) {
        const std::error_code c = static_cast<reason>(r);
        assert(c.message() == nghttp2_http2_strerror(r) && c.message() != "unknown" && !c == (r == 0));
    }
    const std::error_code unknown = static_cast<reason>(0xffffffffu);
    assert(unknown && unknown.message() == "unknown" && unknown != std::error_code(errc::invalid_argument));

    try {
        Client c;
        nghttp2::orThrow(c.session.request({{":Method", "GET"}}));
        assert(!"no exception");
    } catch (const std::system_error& e) {
        assert(e.code() == errc::http_header && std::string(e.what()).find(":Method") != std::string::npos);
    }
    static_assert(!std::is_copy_constructible_v<ClientSession> && std::is_nothrow_move_constructible_v<ClientSession> &&
                  !std::is_default_constructible_v<ServerSession>);
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0); // what was printed before a failed assert
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    testErrors();
    testExchange();
    testCuts();
    testDamage();
    testBadPeer();
    testHeaderRules();
    testHeaderLimit();
    testWindows();
    testSources();
    testThrowingHandlers();
    testInside();
    testDestroyedByBody();
    testCutOff();
    testEndings();
    std::puts("ok");
}
