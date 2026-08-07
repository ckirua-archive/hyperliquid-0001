#include "hyperliquid_http.hpp"
#include "hyperliquid_ws.hpp"
#include "support/gateway_proof_fixture.hpp"

#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <openssl/ssl.h>

#include <cassert>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>

namespace {

namespace asio = boost::asio;
namespace http = boost::beast::http;
using tcp = asio::ip::tcp;

constexpr std::string_view certificate_pem = R"CERT(-----BEGIN CERTIFICATE-----
MIIDIzCCAgugAwIBAgIUWk0aXNAl75ue5tAjYSeV5Uu22tAwDQYJKoZIhvcNAQEL
BQAwFDESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTI2MDgwNTIzMTU1M1oXDTM2MDgw
MjIzMTU1M1owFDESMBAGA1UEAwwJbG9jYWxob3N0MIIBIjANBgkqhkiG9w0BAQEF
AAOCAQ8AMIIBCgKCAQEAvNmAApb75bfEHbF8+we0qhxWI8lX47KCZcH+Mz+/RtUs
X555jo178sfjxFduoSHk54pBR91g5u3/fd9j7h7j8zkZIfsTTOoed46cZ9eKA9uF
2lg0tR28ZOSMjaFQHQZJM2agjAVsg6gN2hypLiHELN6dlfDx5FlNbix+SyAUgsW/
u/H9maDbTPk6FUpety0mEaLKVnEiEqIuvFhE8ORIN5J26GAB1wdnwvWzQ2LWGgne
mPP4bd8v8I3uL+aRRWpLrteA3gzW6+N2WsXb5zpqqBA/9v6eYJwxVyYnad41hOaK
8nyX0bAl7Z4dkNAzyq2rFJ8cSEI8S7A+h2Im5ypQ8wIDAQABo20wazAUBgNVHREE
DTALgglsb2NhbGhvc3QwDwYDVR0TAQH/BAUwAwEB/zAOBgNVHQ8BAf8EBAMCAqQw
EwYDVR0lBAwwCgYIKwYBBQUHAwEwHQYDVR0OBBYEFCmQUDlu+cLC4ndMJE8NC4rU
YmfoMA0GCSqGSIb3DQEBCwUAA4IBAQArpMum4B50o+oGxFByPr54FPtD7I2YSoHb
2tk3rExtm1qOPDybcKGEq0+Asz6pMPRCpZvLOf3PmRFv1+YLEDdTliIb/H86/YgA
PC+7DtWtC3+wzViViOZnfYgFcRNotpik7O72tBmcHfX1MHzLBJpOxL47PJmAtrVE
mN4ns0T946G7JAWK0FxQ2pfMXvG7CzpvCOMM+cgnmA3bPlUx3IX327Qq/dpyWZNW
d0EB6MM8b1/Ha8I9juJkDmhoaJWvG6RvV+NX/gjYF3fhAaIU7CCvqEPASaOeCriW
RFgXStz5QlB6Wli7NNEFFlVY5gY/hif3RKE6iquOFQdneGU3RVYg
-----END CERTIFICATE-----
)CERT";

constexpr std::string_view private_key_pem = R"KEY(-----BEGIN PRIVATE KEY-----
MIIEvgIBADANBgkqhkiG9w0BAQEFAASCBKgwggSkAgEAAoIBAQC82YAClvvlt8Qd
sXz7B7SqHFYjyVfjsoJlwf4zP79G1SxfnnmOjXvyx+PEV26hIeTnikFH3WDm7f99
32PuHuPzORkh+xNM6h53jpxn14oD24XaWDS1Hbxk5IyNoVAdBkkzZqCMBWyDqA3a
HKkuIcQs3p2V8PHkWU1uLH5LIBSCxb+78f2ZoNtM+ToVSl63LSYRospWcSISoi68
WETw5Eg3knboYAHXB2fC9bNDYtYaCd6Y8/ht3y/wje4v5pFFakuu14DeDNbr43Za
xdvnOmqoED/2/p5gnDFXJidp3jWE5oryfJfRsCXtnh2Q0DPKrasUnxxIQjxLsD6H
YibnKlDzAgMBAAECggEAAc9jODh37Uw/yiRnim/Do2Eb0Zeo9YBCWrUAzunyAeei
LL/JR3yuBEuL2y0WsjRadtOu64BA4QXFTftkVaXLJot/ZQF8k7Snb8WYqdrO3QRE
z1fKwt+oQh6ksD4sapLNryXxLQESTggVgJKHa+9GlkLYp4AZ5B1CWOd+mxFm0O1j
EPZvtrVa6K1oa86w3/PnqwBmYA1LtcYXmseQFVM0H+ma+FOPp+QKdNVJYspR4VgB
fU4vq/81gWJJ/Y+sNexvG4QSgi7clAy8ZFbntwjoyuhkdbCS9gjH9rVTFAJPF8Kt
GavLnFjUu1XvOBPOIwuT1ZJfWrni++sP7561ypWbyQKBgQD0G/pCuT/p54Ifdu+V
zEDOg5HVyDi9dYXBLdU9w/0ZUcf1zBxxmNxaQbiVfWhR2G24ssxEQNpfuodXUhWX
rbpXm7cWctDTcsUmfXD5rsODQ9A6n7IK1gr35Rw2fEbr39DxMGJpWgdZ2kWB1Uup
blRCp6kRU3jbmFt4epJLSYnhiwKBgQDGDHBbQB8UBgp0qf3cSPMnKg5+DOTgnKXz
5Ewz2KFPuYwzBv3Qcv/qk3qQmVZqChiDpCF21clytjYeTA5VhTirNtk5EixI7RHn
6ZKI/q390AkgIw2M+f9T3yQK39lEUZDebBZDVF0IDRjxT2AL8y+Mf+UpAXU0OQ0+
IXgAlNZrOQKBgQCHB6LbndV48ZLNDOFin2WJ1sWo1+RrCMNAJLY8QFmU0+QkVw+0
1rWtR4VvS7uU6n9nF6BecPFa2rda2hEPog3dwEj6pfBVxrq/m8wOkVmdFrnsc8Hs
tJHEpnuAuCYS++98OyN021QNo+um8fG0e08ov82Jw/6qmhCfCE48TyVyGQKBgCO4
6Kc86J4m/MnQQ67xJZKh3l1UHBB7kN9uBWSwpWAI+sXVdACeTZTVJx1f2xtjWMqd
1z9lDmH3hclvNIKudetECGhn477/q+Ql2D2HmoCWfp7iU7Zi/W/2ZrzjZYASKkxE
OLvKQsGKAz67b3qYUbJI+1+rGKXjyIS1arzIG+jZAoGBAL2bfUN35EDu5wFqqD3k
3EFlABo32N+eZl67kAVmbIGRU6gdKDhLQeBBfrjTDceod2rvcBLUIQ+xauyM7Kw3
2IweJcs1cdCPtLIZEc6KDP1I8Tr6iLeoZeYCVZdxGK1Fq+zgsAE4jmOcgNXhDgGd
8up3zftcw08pXqA/PhP5zXbj
-----END PRIVATE KEY-----
)KEY";

class EnvironmentOverride final {
 public:
  EnvironmentOverride(const char* name, const std::string& value) : name_(name) {
    if (const char* previous = std::getenv(name); previous != nullptr) {
      previous_ = previous;
    }
    assert(::setenv(name, value.c_str(), 1) == 0);
  }

  ~EnvironmentOverride() {
    if (previous_.has_value()) {
      (void)::setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      (void)::unsetenv(name_.c_str());
    }
  }

 private:
  std::string name_;
  std::optional<std::string> previous_;
};

class LocalTlsHttpServer final {
 public:
  LocalTlsHttpServer()
      : context_(asio::ssl::context::tls_server),
        acceptor_(io_, tcp::endpoint(asio::ip::address_v4::loopback(), 0)) {
    context_.use_certificate_chain(
        asio::buffer(certificate_pem.data(), certificate_pem.size()));
    context_.use_private_key(
        asio::buffer(private_key_pem.data(), private_key_pem.size()),
        asio::ssl::context::file_format::pem);
    SSL_CTX_set_tlsext_servername_callback(context_.native_handle(),
                                           &LocalTlsHttpServer::observe_sni);
    SSL_CTX_set_tlsext_servername_arg(context_.native_handle(), this);
    worker_ = std::thread([this] { serve(); });
  }

  ~LocalTlsHttpServer() {
    if (worker_.joinable()) worker_.join();
  }

  [[nodiscard]] unsigned short port() const {
    return acceptor_.local_endpoint().port();
  }

  void join() {
    if (worker_.joinable()) worker_.join();
    if (failure_) std::rethrow_exception(failure_);
  }

  [[nodiscard]] const std::vector<std::string>& observed_sni() const {
    return observed_sni_;
  }

 private:
  static int observe_sni(SSL* ssl, int*, void* argument) {
    auto& self = *static_cast<LocalTlsHttpServer*>(argument);
    const char* name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    self.observed_sni_.emplace_back(name == nullptr ? "" : name);
    return SSL_TLSEXT_ERR_OK;
  }

  void serve_one() {
    tcp::socket socket(io_);
    acceptor_.accept(socket);
    asio::ssl::stream<tcp::socket> stream(std::move(socket), context_);
    boost::system::error_code error;
    stream.handshake(asio::ssl::stream_base::server, error);
    if (error) return;

    boost::beast::flat_buffer buffer;
    http::request<http::string_body> request;
    http::read(stream, buffer, request, error);
    if (error) return;

    http::response<http::string_body> response{http::status::ok, 11};
    response.set(http::field::content_type, "application/json");
    response.body() = R"({"fixture":"local"})";
    response.prepare_payload();
    http::write(stream, response, error);
  }

  void serve() noexcept {
    try {
      serve_one();
      serve_one();
    } catch (...) {
      failure_ = std::current_exception();
    }
  }

  asio::io_context io_;
  asio::ssl::context context_;
  tcp::acceptor acceptor_;
  std::thread worker_;
  std::vector<std::string> observed_sni_;
  std::exception_ptr failure_;
};

class LocalTlsWebSocketServer final {
 public:
  LocalTlsWebSocketServer(std::size_t connections, bool binary_response = false)
      : context_(asio::ssl::context::tls_server),
        acceptor_(io_, tcp::endpoint(asio::ip::address_v4::loopback(), 0)),
        connections_(connections),
        binary_response_(binary_response) {
    context_.use_certificate_chain(
        asio::buffer(certificate_pem.data(), certificate_pem.size()));
    context_.use_private_key(
        asio::buffer(private_key_pem.data(), private_key_pem.size()),
        asio::ssl::context::file_format::pem);
    SSL_CTX_set_tlsext_servername_callback(context_.native_handle(),
                                           &LocalTlsWebSocketServer::observe_sni);
    SSL_CTX_set_tlsext_servername_arg(context_.native_handle(), this);
    worker_ = std::thread([this] { serve(); });
  }

  ~LocalTlsWebSocketServer() {
    if (worker_.joinable()) worker_.join();
  }

  [[nodiscard]] unsigned short port() const {
    return acceptor_.local_endpoint().port();
  }

  void join() {
    if (worker_.joinable()) worker_.join();
    if (failure_) std::rethrow_exception(failure_);
  }

  [[nodiscard]] const std::vector<std::string>& observed_sni() const {
    return observed_sni_;
  }
  [[nodiscard]] std::size_t upgrades() const noexcept { return upgrades_; }
  [[nodiscard]] std::size_t writes() const noexcept { return writes_; }

 private:
  using TlsStream = asio::ssl::stream<tcp::socket>;
  using WebSocketStream = boost::beast::websocket::stream<TlsStream>;

  static int observe_sni(SSL* ssl, int*, void* argument) {
    auto& self = *static_cast<LocalTlsWebSocketServer*>(argument);
    const char* name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    self.observed_sni_.emplace_back(name == nullptr ? "" : name);
    return SSL_TLSEXT_ERR_OK;
  }

  void serve_one() {
    tcp::socket socket(io_);
    acceptor_.accept(socket);
    TlsStream tls(std::move(socket), context_);
    boost::system::error_code error;
    tls.handshake(asio::ssl::stream_base::server, error);
    if (error) return;
    WebSocketStream websocket(std::move(tls));
    websocket.accept(error);
    if (error) return;
    ++upgrades_;

    boost::beast::flat_buffer buffer;
    websocket.read(buffer, error);
    if (error) return;
    ++writes_;
    websocket.binary(binary_response_);
    constexpr std::string_view response = R"({"id":1,"status":"ok"})";
    websocket.write(asio::buffer(response.data(), response.size()), error);
  }

  void serve() noexcept {
    try {
      for (std::size_t count = 0U; count < connections_; ++count) serve_one();
    } catch (...) {
      failure_ = std::current_exception();
    }
  }

  asio::io_context io_;
  asio::ssl::context context_;
  tcp::acceptor acceptor_;
  std::size_t connections_;
  bool binary_response_;
  std::thread worker_;
  std::vector<std::string> observed_sni_;
  std::size_t upgrades_{};
  std::size_t writes_{};
  std::exception_ptr failure_;
};

asio::ssl::context trusted_websocket_context() {
  asio::ssl::context context(asio::ssl::context::tls_client);
  context.set_verify_mode(asio::ssl::verify_peer);
  context.add_certificate_authority(
      asio::buffer(certificate_pem.data(), certificate_pem.size()));
  return context;
}

hyperliquid::NormalizedOrderOutcome websocket_round_trip(
    LocalTlsWebSocketServer& server, std::string host,
    asio::ssl::context& context) {
  asio::io_context io;
  test_support::GatewayProofFixture proof_fixture;
  hyperliquid::WebSocketConfig config;
  config.endpoint = {std::move(host), std::to_string(server.port()), "/ws"};
  config.connection_phase_timeout = std::chrono::seconds{2};
  config.request_timeout = std::chrono::seconds{2};
  std::optional<hyperliquid::NormalizedOrderOutcome> result;
  hyperliquid::HyperliquidWebSocketGateway gateway(
      io, context, proof_fixture.lifecycle_gate(),
      proof_fixture.submission_fence(), std::move(config));
  auto submission_context = test_support::context();
  auto proofs = proof_fixture.issue(submission_context);
  gateway.submit(
      "{}", "signature", std::move(submission_context),
      std::move(proofs.lifecycle), std::move(proofs.fenced),
      std::move(proofs.token),
      [&result](hyperliquid::NormalizedOrderOutcome completed) {
        result = std::move(completed);
      });
  io.run();
  assert(result.has_value());
  return std::move(*result);
}

void test_http_requires_chain_hostname_and_sni_together() {
  const auto certificate_path =
      std::filesystem::temp_directory_path() /
      ("hyperliquid-http-ca-" + std::to_string(::getpid()) + ".pem");
  {
    std::ofstream output(certificate_path, std::ios::binary | std::ios::trunc);
    assert(output.good());
    output.write(certificate_pem.data(),
                 static_cast<std::streamsize>(certificate_pem.size()));
    assert(output.good());
  }
  EnvironmentOverride trust_file("SSL_CERT_FILE", certificate_path.string());
  LocalTlsHttpServer server;

  hyperliquid::HttpConfig valid;
  valid.base_url = "https://localhost:" + std::to_string(server.port());
  const auto accepted = hyperliquid::HttpTransport(valid).info(R"({"type":"meta"})");
  assert(accepted.ok());
  assert(accepted.status == 200);
  assert(accepted.body == R"({"fixture":"local"})");

  // The same certificate is explicitly trusted, so only endpoint identity can
  // distinguish this request. Chain verification without hostname verification
  // would incorrectly let it reach the HTTP request handler and return 200.
  hyperliquid::HttpConfig wrong_host;
  wrong_host.base_url = "https://127.0.0.1:" + std::to_string(server.port());
  const auto rejected =
      hyperliquid::HttpTransport(wrong_host).info(R"({"type":"meta"})");
  assert(!rejected.ok());
  assert(rejected.error_code == hyperliquid::HttpErrorCode::tls_handshake);

  server.join();
  assert(server.observed_sni().size() == 2U);
  assert(server.observed_sni().front() == "localhost");
  assert(server.observed_sni().back() == "127.0.0.1");
  std::error_code ignored;
  std::filesystem::remove(certificate_path, ignored);
}

void test_websocket_tls_handshake_enforces_sni_hostname_and_chain() {
  LocalTlsWebSocketServer server(3U);
  auto trusted = trusted_websocket_context();
  const auto accepted = websocket_round_trip(server, "localhost", trusted);
  assert(accepted.outcome == hyperliquid::CanonicalOrderOutcome::accepted);

  auto trusted_wrong_host = trusted_websocket_context();
  const auto wrong_hostname =
      websocket_round_trip(server, "127.0.0.1", trusted_wrong_host);
  assert(wrong_hostname.outcome ==
         hyperliquid::CanonicalOrderOutcome::rejected);
  assert(wrong_hostname.failure_category ==
         hyperliquid::OutcomeFailureCategory::tls);

  asio::ssl::context untrusted(asio::ssl::context::tls_client);
  untrusted.set_verify_mode(asio::ssl::verify_peer);
  const auto untrusted_chain =
      websocket_round_trip(server, "localhost", untrusted);
  assert(untrusted_chain.outcome ==
         hyperliquid::CanonicalOrderOutcome::rejected);
  assert(untrusted_chain.failure_category ==
         hyperliquid::OutcomeFailureCategory::tls);

  server.join();
  assert(server.observed_sni() ==
         (std::vector<std::string>{"localhost", "127.0.0.1", "localhost"}));
  assert(server.upgrades() == 1U);
  assert(server.writes() == 1U);
}

void test_websocket_binary_response_is_rejected() {
  LocalTlsWebSocketServer server(1U, true);
  auto trusted = trusted_websocket_context();
  const auto rejected = websocket_round_trip(server, "localhost", trusted);
  assert(rejected.outcome ==
         hyperliquid::CanonicalOrderOutcome::indeterminate);
  assert(rejected.failure_category ==
         hyperliquid::OutcomeFailureCategory::websocket);
  server.join();
  assert(server.upgrades() == 1U);
  assert(server.writes() == 1U);
}

}  // namespace

int main() {
  test_http_requires_chain_hostname_and_sni_together();
  test_websocket_tls_handshake_enforces_sni_hostname_and_chain();
  test_websocket_binary_response_is_rejected();
}
