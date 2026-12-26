#include "pi/net/http_client.h"

#include <gtest/gtest.h>

#include <chrono>

#include <stdexcept>
#include <thread>
#include <vector>

#include "test_utils/fake_http_server.h"
#include "test_utils/scoped_env_var.h"

namespace pi::net
{
namespace
{
TEST(HttpClientTest, CallbackFailureIsRethrownAndClientCanBeReused)
{
    pi_test::FakeHttpServer server;
    server.set_script({"data: hello\n\n"});
    auto client = make_http_client();
    HttpRequest request;
    request.method = "POST";
    request.url = server.base_url() + "/chat/completions";
    request.on_chunk = [](const char*, size_t) { throw std::runtime_error("consumer failed"); };
    EXPECT_THROW(client->request(request), std::runtime_error);
    request.on_chunk = {};
    const auto response = client->request(request);
    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.body, "data: hello\n\n");
}

TEST(HttpClientTest, PreservesErrorBodyForNonStreamingRequests)
{
    pi_test::FakeHttpServer server;
    server.set_handler([](const std::string&, const std::map<std::string, std::string>&)
                       { return std::string(R"({"error":{"message":"boom"}})"); });
    server.set_status(400);

    auto client = make_http_client();
    HttpRequest request;
    request.method = "GET";
    request.url = server.base_url() + "/models";
    const auto response = client->request(request);
    EXPECT_EQ(response.status_code, 400);
    EXPECT_NE(response.body.find("boom"), std::string::npos);
}

HttpRequest get(std::string url)
{
    HttpRequest request;
    request.method = "GET";
    request.url = std::move(url);
    request.timeout = std::chrono::seconds(2);
    return request;
}

TEST(HttpClientTest, DeliversOnlyDecodedChunksAfterInformationalResponses)
{
    pi_test::FakeHttpServer server(
        [](const auto&)
        {
            return "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nX-Early: yes\r\n\r\n"
                   "HTTP/1.1 200 OK\r\nTrAnSfEr-EnCoDiNg: Chunked\r\nContent-Type: "
                   "text/plain\r\n\r\n"
                   "3;tag=1\r\nabc\r\n2\r\nxy\r\n0\r\nX-Trailer: end\r\n\r\n";
        });
    auto request = get(server.url("/"));
    request.collect_body = false;
    std::string streamed;
    request.on_chunk = [&](const char* p, size_t n) { streamed.append(p, n); };
    const auto response = make_http_client()->request(request);
    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.headers.count("x-early"), 0u);
    EXPECT_EQ(response.headers.at("content-type"), "text/plain");
    EXPECT_TRUE(response.body.empty());
    EXPECT_EQ(streamed, "abcxy");
}

TEST(HttpClientTest, ErrorsGoToBodyInsteadOfStream)
{
    pi_test::FakeHttpServer server([](const auto&)
                                   { return "HTTP/1.0 401 Unauthorized\r\n\r\nbad key"; });
    auto request = get(server.url("/"));
    request.collect_body = false;
    request.on_chunk = [](const char*, size_t) { ADD_FAILURE() << "Unexpected stream callback"; };
    auto client = make_http_client();
    const auto response = client->request(request);
    EXPECT_EQ(response.status_code, 401);
    EXPECT_EQ(response.body, "bad key");
    request.max_body_bytes = 2;
    EXPECT_THROW(client->request(request), std::runtime_error);
}

TEST(HttpClientTest, RejectsBrokenFramingAndTruncatedBodies)
{
    const std::vector<std::string> invalid = {
        "HTTP/1.1 200 OK\n\n",
        "HTTP/1.1 200 OK\r\nBad field: value\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nabc",
        "HTTP/1.1 200 OK\r\nContent-Length: 5x\r\n\r\nabcde",
        "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nab",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nx\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\na\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\naXY0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nFFFFFFFFFFFFFFFFFFFF\r\n",
        "HTTP/1.1 200 OK\r\nX-Large: " + std::string(8192, 'a') + "\r\n\r\n"};
    auto client = make_http_client();
    for (const auto& raw : invalid)
    {
        SCOPED_TRACE(raw.substr(0, 80));
        pi_test::FakeHttpServer server([&](const auto&) { return raw; });
        EXPECT_THROW(client->request(get(server.url("/"))), std::runtime_error);
    }
}

TEST(HttpClientTest, EmptyResponsesAndHeadIgnoreDeclaredLength)
{
    pi_test::FakeHttpServer server(
        [](const auto& path)
        { return "HTTP/1.1 " + path.substr(1) + " Test\r\nContent-Length: 42\r\n\r\n"; });
    auto client = make_http_client();
    EXPECT_TRUE(client->request(get(server.url("/204"))).body.empty());
    EXPECT_TRUE(client->request(get(server.url("/304"))).body.empty());
    auto request = get(server.url("/200"));
    request.method = "HEAD";
    EXPECT_TRUE(client->request(request).body.empty());
}

TEST(HttpClientTest, RejectsUnsafeUrlsAndHeadersBeforeSending)
{
    pi_test::FakeHttpServer server;
    auto client = make_http_client();
    for (const auto* suffix : {"/a b", "/\r\nX-Test: 1", "/\\path"})
        EXPECT_THROW(client->request(get(server.url(suffix))), std::runtime_error);
    for (const auto* url : {"ftp://localhost/", "http://localhost:65536", "http://[::1",
                            "http://user@localhost/", "http://:80/"})
        EXPECT_THROW(client->request(get(url)), std::runtime_error);
    auto request = get(server.url("/"));
    request.headers["X-Test"] = "value\r\nX-Fake: true";
    EXPECT_THROW(client->request(request), std::runtime_error);
    request.headers = {{"CoNtEnT-LeNgTh", "42"}};
    EXPECT_THROW(client->request(request), std::runtime_error);
    EXPECT_TRUE(server.requests().empty());
}

TEST(HttpClientTest, FollowsRelativeRedirectWithoutStreamingTheIntermediateBody)
{
    pi_test::FakeHttpServer server(
        [](const auto& path) -> std::string
        {
            if (path == "/a/b/start")
                return "HTTP/1.1 303 See Other\r\nLocation: ../end?q=1#frag\r\n\r\nunused";
            if (path == "/a/end?q=1") return "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
            return "HTTP/1.1 301 Loop\r\nLocation: /loop\r\n\r\n";
        });
    auto request = get(server.url("/a/b/start"));
    request.method = "POST";
    request.body = "message";
    request.headers = {{"Content-Type", "text/plain"}, {"Authorization", "Bearer test"}};
    request.max_redirects = 2;
    std::string streamed;
    request.on_chunk = [&](const char* p, size_t n) { streamed.append(p, n); };
    auto client = make_http_client();
    const auto response = client->request(request);
    EXPECT_EQ(streamed, "ok");
    const auto requests = server.requests();
    ASSERT_EQ(requests.size(), 2u);
    EXPECT_EQ(requests[1].method, "GET");
    EXPECT_TRUE(requests[1].body.empty());
    EXPECT_EQ(requests[1].headers.at("Authorization"), "Bearer test");
    EXPECT_EQ(requests[1].headers.count("Content-Type"), 0u);
    request.url = server.url("/loop");
    EXPECT_THROW(client->request(request), std::runtime_error);
}

TEST(HttpClientTest, NeverForwardsSecretsOrPostBodiesToAnotherOrigin)
{
    pi_test::FakeHttpServer target;
    target.set_script({"ok"});
    pi_test::FakeHttpServer source(
        [&](const auto&)
        { return "HTTP/1.1 307 Redirect\r\nLocation: " + target.url("/other") + "\r\n\r\n"; });
    auto request = get(source.url("/"));
    request.max_redirects = 1;
    request.headers = {
        {"Authorization", "Bearer test"}, {"x-api-key", "test-key"}, {"Cookie", "secret"}};
    auto client = make_http_client();
    EXPECT_THROW(client->request(request), std::runtime_error);
    request.allow_cross_origin_redirects = true;
    EXPECT_EQ(client->request(request).body, "ok");
    request.method = "POST";
    request.body = "user message";
    EXPECT_THROW(client->request(request), std::runtime_error);
    const auto requests = target.requests();
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests[0].headers.count("Authorization"), 0u);
    EXPECT_EQ(requests[0].headers.count("x-api-key"), 0u);
    EXPECT_EQ(requests[0].headers.count("Cookie"), 0u);
}

TEST(HttpClientTest, AbortsWhileWaitingForHeaders)
{
    auto abort = std::make_shared<std::atomic<bool>>(false);
    pi_test::FakeHttpServer server(
        [&](const auto&)
        {
            abort->store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            return "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
        });
    try
    {
        make_http_client(abort)->request(get(server.url("/")));
        FAIL() << "Request was not aborted";
    }
    catch (const std::runtime_error& e)
    {
        EXPECT_STREQ(e.what(), "Request was aborted");
    }
}

TEST(HttpClientTest, ProxyUsesAbsoluteTargetsAndKeepsConnectFreeOfApiKeys)
{
    pi_test::FakeHttpServer proxy(
        [](const auto&)
        { return "HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 0\r\n\r\n"; });
    pi_test::ScopedEnvVar http("http_proxy", proxy.url("").c_str());
    pi_test::ScopedEnvVar https("https_proxy", proxy.url("").c_str());
    pi_test::ScopedEnvVar bypass("no_proxy", "unrelated.invalid");
    auto client = make_http_client();
    auto request = get("https://server.invalid/v1/models");
    request.headers["Authorization"] = "Bearer test";
    EXPECT_THROW(client->request(request), std::runtime_error);
    EXPECT_EQ(client->request(get("http://server.invalid?q=1#ignored")).status_code, 407);
    const auto requests = proxy.requests();
    ASSERT_EQ(requests.size(), 2u);
    EXPECT_EQ(requests[0].method, "CONNECT");
    EXPECT_EQ(requests[0].path, "server.invalid:443");
    EXPECT_EQ(requests[0].headers.count("Authorization"), 0u);
    EXPECT_EQ(requests[1].path, "http://server.invalid/?q=1");
    EXPECT_EQ(requests[1].headers.at("Host"), "server.invalid");
}

#ifdef PI_HAVE_ZLIB
TEST(HttpClientTest, BoundsDecompressedBytesAndDetectsTruncatedGzip)
{
    // gzip 压缩的 10000 个 'a'，线上字节数远小于解压后的正文。
    const unsigned char gzip[] = {
        0x1f, 0x8b, 0x08, 0,    0,    0,    0,    0,    0x02, 0xff, 0xed, 0xc1, 0x01, 0x0d, 0, 0,
        0,    0xc2, 0xa0, 0xac, 0xef, 0x5f, 0xc2, 0x1c, 0x6e, 0x40, 1,    0,    0,    0,    0, 0,
        0,    0,    0,    0xc0, 0xbf, 1,    0x97, 0xd4, 0x7e, 0x46, 0x10, 0x27, 0,    0};
    pi_test::FakeHttpServer server(
        [&](const auto& path)
        {
            return "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\n\r\n" +
                   std::string(reinterpret_cast<const char*>(gzip),
                               sizeof(gzip) - (path == "/short"));
        });
    auto request = get(server.url("/"));
    request.accept_compression = true;
    auto client = make_http_client();
    request.max_body_bytes = 10000;
    EXPECT_EQ(client->request(request).body, std::string(10000, 'a'));
    request.url = server.url("/short");
    EXPECT_THROW(client->request(request), std::runtime_error);
    request.url = server.url("/");
    request.max_body_bytes = 9999;
    EXPECT_THROW(client->request(request), std::runtime_error);
}
#endif

}  // namespace
}  // namespace pi::net
