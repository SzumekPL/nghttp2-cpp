<p align="center">
  <img width="592" src="docs/logo.svg" alt="nghttp2-cpp: http/2 for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-34d399?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/nghttp2-1.72.0-60a5fa?style=flat-square" alt="nghttp2 1.72.0">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 29 lines in C, 8 with nghttp2-cpp">

**The nghttp2 you know, without the pain of C.**

A small C++17/C++23 wrapper for [nghttp2](https://github.com/nghttp2/nghttp2) 1.72.0, the C library with the HTTP/2 protocol, without network sockets. `ClientSession` and `ServerSession` change requests and responses to bytes and back, and you carry these bytes over your connection.

- **Easy:** handlers are normal lambdas, headers are `std::string`.
- **Safe:** C objects free themselves, and limits against floods are on from the start.
- **Clear:** errors are values (`std::expected`), or exceptions with `nghttp2::orThrow`.
- **Small:** one header, C++17 or C++23.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(nghttp2-cpp)
target_link_libraries(my_app PRIVATE nghttp2_cpp::nghttp2_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(nghttp2_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE nghttp2_cpp::nghttp2_cpp)
```

The install puts `nghttp2/nghttp2.h`, the library and the two C++17 headers in `nghttp2_cpp` subfolders, so it does not overwrite the files of a system nghttp2.

</details>

### Step 2. Use it

```cpp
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
```

The same program is in `test/consumer/main.cpp`.

## 🔌 With a real connection

Browsers and most servers speak HTTP/2 only over TLS. The TLS library agrees on the protocol with the ALPN extension: both sides put `h2` on the list, and only when it is chosen you create a session. Then in a loop:

1. when `wantWrite()`, call `send()` and send what it gives, until it gives an empty part;
2. when `wantRead()`, read from the connection and give the bytes to `receive()`, in any parts;
3. when both are `false`, close the connection.

`send()` gives one frame, sometimes only a dozen bytes: collect a few before you write them to the socket.

## 📖 API

Everything is in the namespace `nghttp2`. `Result<T>` is `std::expected<T, nghttp2::Error>`, `Headers` is a `std::vector` of `Header{name, value}`, `Bytes` is `std::vector<std::uint8_t>`. The number of a stream is a `std::int32_t`.

| Function | What it does |
|---|---|
| `ClientSession::create(handlers, options)`, `ServerSession::create(...)` | one side of one connection |
| `receive(bytes)` | bytes from the other side; the handlers are called from here |
| `send()` | the next bytes to send, valid until the next `send()`; empty: nothing for now |
| `wantRead()`, `wantWrite()` | does the session wait for bytes, and does it have something for you |
| `request(headers, body = {})` | client: sends a request, returns the number of the stream |
| `respond(stream, headers, body = {})` | server: answers; with a 1xx status this is not the real response yet |
| `reset(stream, why = reason::cancel)` | gives up a stream (RST_STREAM) |
| `resume(stream)` | asks once more a source of the body that said `Chunk::wait()` |
| `consume(stream, n)` | with `manualConsume`: `n` bytes are done, the other side can send the same number of new ones |
| `ping(data)` | the answer comes to the handler `pong` |
| `changeSettings(settings)`, `peerSettings()` | new settings of this side, and those that the other one gave |
| `shutdown()` | ends gently: open streams finish, there are no new ones |
| `terminate(why)` | ends at once (GOAWAY with a reason) |
| `find(headers, name)`, `asText(bytes)` | the value of a header or `nullptr`; bytes as text |

Handlers (`ClientHandlers`, `ServerHandlers`); each one can stay empty:

| Handler | When |
|---|---|
| `headers(session, stream, headers)` | all headers of a request or a response |
| `informational(session, stream, headers)` | client: a 1xx response, the real one comes later |
| `data(session, stream, data)` | a part of the body, valid only during the call |
| `trailers(session, stream, headers)` | headers after the body |
| `end(session, stream)` | the message is complete; without this it is cut, even when `closed` has no reason |
| `closed(session, stream, why)` | the end of a stream; `why` is empty or has a reason (`nghttp2::reason`) |
| `pong(session, data)`, `goaway(session, lastStream, why, text)` | the answer to `ping()`; the other side ends |

The headers in handlers are yours: they are normal `std::string`, and you can keep them. You recognize streams by number, for example as a key in a `std::map`.

## 📦 The body

A `Body` is nothing, bytes from memory (`std::string`, a literal, `std::vector<std::uint8_t>`, `span`; copied or moved, so they do not have to outlive anybody) or a source: a function that adds the next bytes when there is space for them.

```cpp
nghttp2::Body fileBody(const std::string& path)
{
    auto file = std::make_shared<std::ifstream>(path, std::ios::binary);
    if (!*file)
        throw std::runtime_error("cannot open " + path);
    return [file](nghttp2::span<std::uint8_t> out) {
        file->read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
        const auto n = static_cast<std::size_t>(file->gcount());
        if (file->bad())
            return nghttp2::Chunk::fail(); // the peer sees a broken answer, not a short one
        return file->eof() ? nghttp2::Chunk::end(n) : nghttp2::Chunk::more(n);
    };
}
```

A source returns `Chunk::more(n)`, `Chunk::end(n, trailers)`, `Chunk::wait()` (nothing for now; then `resume(stream)`) or `Chunk::fail()`. When it throws an exception, the same exception comes out of `send()`, the stream gets `internal_error`, and the session goes on.

## 🐢 A slow receiver

By default everything that the handler `data` got makes space at once, and the other side sends on. With `Options::manualConsume = true` the other side stops when the window is full (`streamWindow` for a stream, `connectionWindow` for the whole connection, 65535 bytes each) and starts again when you call `consume()`.

## 🚨 Errors

`Error` has a `code` (`std::error_code`) and a `message`. In C all codes are plain `int`, here there are two separate kinds:

| Code | What it means |
|---|---|
| `nghttp2::errc::...` | an error on this side: `http_header`, `http_messaging`, `stream_closed`, `invalid_state`... |
| `nghttp2::reason::...` | a reason from the HTTP/2 protocol with which one side closes a stream or a connection: `cancel`, `refused_stream`, `protocol_error`... |

The texts come from `nghttp2_strerror` and `nghttp2_http2_strerror`. `wantRead()` and `wantWrite()` say if an error ends the session: after such an error both are `false`, and every call gives the same error.

- A wrong header is an error at once in `request()` and `respond()`, and `message` says which one and why.
- When the other side breaks the protocol, `send()` first gives the bytes that tell it so, and then an error with the reason.
- An exception from a handler comes out of `receive()` or `send()` and ends the session (`callback_failure`): close the connection. Catch an error about one stream in the handler and use `reset()`.
- In a handler you can call everything except `receive()` and `send()` of the same session (`invalid_state`). You can also destroy or move it.

## 🛡️ Strangers on the other side

The default protections of nghttp2 against floods stay: SETTINGS and PING (1000 answers in the queue), 1000 streams broken at once and then 33 per second, 8 CONTINUATION frames (more when you raise `maxHeaderListSize` over 144 KiB), other suspicious frames (10000 and 330 per second). The wrapper adds two limits that C does not set itself: 64 KiB of headers of one message (`Settings::maxHeaderListSize`; with bigger ones the stream gets `protocol_error`) and 100 streams at the same time (`Settings::maxConcurrentStreams`). One name or value over 64 KiB ends the whole connection (`compression_error`), whatever the settings: C does it like this.

You must limit yourself:

- **the size of the body**: count the bytes in `data` and call `reset()`; HTTP/2 has no limit for this, and `content-length` is only a promise (nghttp2 checks if it is true);
- **the time**: a session knows no clock. You need limits for the start of a connection, for doing nothing, for a request sent byte by byte, for a response that nobody takes, and for the end after `shutdown()`;
- **the number of connections**, because all limits above are for one.

Names and values of headers are checked (no control characters, pseudo-headers at the start and only once), but the content of `:path` or `:authority` is still data from a stranger.

## 🔍 Differences from the C API

These differences from C are there on purpose:

<details>
<summary><b>Show all 11 differences</b></summary>
<br>

1. Headers that the other side would reject or skip are an error at the call: a wrong name or value, a pseudo-header after a normal one, no `:path`, `connection`, over 64 KiB. C sends them, and it never sends a response over 64 KiB and says nothing. Capital letters in a name are also an error; C changes them to small ones.
2. A wrong header that is received breaks the stream (`protocol_error`), as RFC 9113 says. C silently skips it.
3. `create()` sends the settings at once, with the limits from the section above. In C you must remember this.
4. You see a protocol error of the other side in `send()`. C only stops wanting to read and write.
5. An error that ends the session comes back at every later call. After such an error C only allows deleting the session.
6. `receive()` and `send()` in a handler are an error, and destroying the session in a handler is safe. In C both can break memory.
7. A second response, a response to a stream that does not exist or is broken, and a body in a response to HEAD or with the status 1xx, 204, 304 are errors. C accepts them and loses them, or sends something that the client rejects.
8. With `manualConsume`, bytes of a closed stream that were not done go back to the window of the connection. In C the window gets smaller forever, until the connection stops.
9. At most 4000 requests wait in the queue, the next one is an error. In C more than 5000 of your own frames end the session at the next receive. On a server the limit grows together with `maxConcurrentStreams`, so the responses fit.
10. A source that says `more(0)` is an error. C would send empty frames without end.
11. The client turns off server push, because the wrapper does not support it.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer, a C++17 compiler (MSVC 2022, GCC, Clang) and Git. CMake downloads nghttp2 (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`) and builds only the library from the folder `lib/`, statically. Without OpenSSL and the other things that the nghttp2 programs need. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer nghttp2 release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow).

</details>

## 🚧 Limits

- Not supported: HTTP/3, sockets and TLS, server push, priorities, extension frames (ALTSVC, ORIGIN), the change from HTTP/1.1, and HPACK alone.
- Do not use one session from two threads at the same time.
- The handler `closed` is not called for streams that are open, and requests that wait for their turn, when the session ends or is destroyed.
- nghttp2 marks a short `cookie` and `authorization` as `sensitive`, also when the sender did not do it.
- When there is no memory for headers or a body, the functions throw `std::bad_alloc`, like every container.

## 📄 License

nghttp2 uses the MIT license and is linked statically here. The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
