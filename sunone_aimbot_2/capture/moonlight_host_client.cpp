#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "moonlight_host_client.h"

#pragma comment(lib, "ws2_32.lib")

namespace
{
constexpr const char* kIdentityCert = "moonlight_identity.crt";
constexpr const char* kIdentityKey = "moonlight_identity.key";
constexpr const char* kIdentityUid = "moonlight_identity.uid";

struct HttpResponse
{
    int status = 0;
    std::string body;
    std::string peerCertificate;
};

std::string readTextFile(const std::string& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return {};
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

bool writeTextFile(const std::string& path, const std::string& data)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file)
        return false;
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(file);
}

std::string randomHex(std::size_t bytes)
{
    std::vector<unsigned char> data(bytes);
    if (RAND_bytes(data.data(), static_cast<int>(data.size())) != 1)
        throw std::runtime_error("RAND_bytes failed");
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(bytes * 2);
    for (unsigned char value : data)
    {
        result.push_back(digits[value >> 4]);
        result.push_back(digits[value & 15]);
    }
    return result;
}

std::string ensureIdentity()
{
    const std::string cert = readTextFile(kIdentityCert);
    const std::string key = readTextFile(kIdentityKey);
    const std::string uid = readTextFile(kIdentityUid);
    if (!cert.empty() && !key.empty() && !uid.empty())
        return uid;

    CLIENT_KEYPAIR_CONFIG config{};
    config.algorithm = "RSA";
    config.parameter = "2048";
    PCLIENT_KEYPAIR pair = LiGenerateClientKeyPair(&config);
    if (!pair)
        throw std::runtime_error("LiGenerateClientKeyPair failed");

    const std::string newUid = randomHex(8);
    const bool ok = writeTextFile(kIdentityCert, pair->clientCertPem) &&
        writeTextFile(kIdentityKey, pair->clientKeyPem) &&
        writeTextFile(kIdentityUid, newUid);
    const std::string certError = pair->clientCertPem;
    LiFreeClientKeyPair(pair);
    if (!ok)
        throw std::runtime_error("Failed to persist Moonlight client identity");
    return newUid;
}

std::string normalizePem(std::string value)
{
    value.erase(std::remove_if(value.begin(), value.end(), [](unsigned char c) {
        return std::isspace(c) != 0;
    }), value.end());
    return value;
}

std::string certificateToPem(X509* certificate)
{
    if (!certificate)
        return {};
    BIO* bio = BIO_new(BIO_s_mem());
    if (!bio)
        return {};
    char* data = nullptr;
    const long length = PEM_write_bio_X509(bio, certificate) ? BIO_get_mem_data(bio, &data) : 0;
    std::string result = length > 0 ? std::string(data, static_cast<std::size_t>(length)) : std::string();
    BIO_free(bio);
    return result;
}

std::string openSslError()
{
    const unsigned long error = ERR_get_error();
    char text[256]{};
    ERR_error_string_n(error, text, sizeof(text));
    return text;
}

void sendAll(SOCKET socketHandle, SSL* ssl, const char* data, std::size_t size)
{
    std::size_t offset = 0;
    while (offset < size)
    {
        const int chunk = static_cast<int>(std::min<std::size_t>(size - offset, 16384));
        const int written = ssl ? SSL_write(ssl, data + offset, chunk)
                                : send(socketHandle, data + offset, chunk, 0);
        if (written <= 0)
            throw std::runtime_error(ssl ? "TLS write failed" : "Socket write failed");
        offset += static_cast<std::size_t>(written);
    }
}

std::string decodeChunked(const std::string& input)
{
    std::string output;
    std::size_t offset = 0;
    while (offset < input.size())
    {
        const std::size_t lineEnd = input.find("\r\n", offset);
        if (lineEnd == std::string::npos)
            break;
        const std::string sizeText = input.substr(offset, lineEnd - offset);
        const std::size_t chunkSize = std::stoul(sizeText, nullptr, 16);
        offset = lineEnd + 2;
        if (chunkSize == 0)
            break;
        if (offset + chunkSize > input.size())
            throw std::runtime_error("Truncated chunked HTTP response");
        output.append(input, offset, chunkSize);
        offset += chunkSize + 2;
    }
    return output;
}

HttpResponse requestRaw(
    const std::string& host,
    bool https,
    std::uint16_t port,
    const std::string& path,
    const std::string& query,
    const std::string& postBody,
    const std::string& contentType,
    const std::string& pinnedCertificate,
    std::uint32_t timeoutMs)
{
    static std::once_flag winsockOnce;
    std::call_once(winsockOnce, [] {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
            throw std::runtime_error("WSAStartup failed");
    });

    const std::string portText = std::to_string(port);
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* addresses = nullptr;
    if (getaddrinfo(host.c_str(), portText.c_str(), &hints, &addresses) != 0)
        throw std::runtime_error("Unable to resolve host: " + host);

    SOCKET socketHandle = INVALID_SOCKET;
    for (addrinfo* address = addresses; address; address = address->ai_next)
    {
        socketHandle = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (socketHandle == INVALID_SOCKET)
            continue;
        const DWORD timeout = timeoutMs == 0 ? 120000 : timeoutMs;
        setsockopt(socketHandle, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        setsockopt(socketHandle, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        if (connect(socketHandle, address->ai_addr, static_cast<int>(address->ai_addrlen)) == 0)
            break;
        closesocket(socketHandle);
        socketHandle = INVALID_SOCKET;
    }
    freeaddrinfo(addresses);
    if (socketHandle == INVALID_SOCKET)
        throw std::runtime_error("Unable to connect to " + host + ":" + portText);

    SSL_CTX* sslContext = nullptr;
    SSL* ssl = nullptr;
    std::string peerCertificate;
    try
    {
        if (https)
        {
            sslContext = SSL_CTX_new(TLS_client_method());
            if (!sslContext)
                throw std::runtime_error("SSL_CTX_new failed");
            SSL_CTX_set_verify(sslContext, SSL_VERIFY_NONE, nullptr);
            if (SSL_CTX_use_certificate_file(sslContext, kIdentityCert, SSL_FILETYPE_PEM) != 1 ||
                SSL_CTX_use_PrivateKey_file(sslContext, kIdentityKey, SSL_FILETYPE_PEM) != 1 ||
                SSL_CTX_check_private_key(sslContext) != 1)
                throw std::runtime_error("Unable to load Moonlight client certificate/key");

            ssl = SSL_new(sslContext);
            if (!ssl)
                throw std::runtime_error("SSL_new failed");
            SSL_set_tlsext_host_name(ssl, host.c_str());
            SSL_set_fd(ssl, static_cast<int>(socketHandle));
            if (SSL_connect(ssl) != 1)
                throw std::runtime_error("TLS handshake failed: " + openSslError());

            X509* certificate = SSL_get1_peer_certificate(ssl);
            if (certificate)
            {
                peerCertificate = certificateToPem(certificate);
                X509_free(certificate);
            }
            if (!pinnedCertificate.empty() &&
                normalizePem(peerCertificate) != normalizePem(pinnedCertificate))
                throw std::runtime_error("Server certificate does not match the paired certificate");
        }

        std::ostringstream request;
        request << (postBody.empty() ? "GET " : "POST ") << path;
        if (!query.empty())
            request << '?' << query;
        request << " HTTP/1.1\r\n";
        const bool ipv6Literal = host.find(':') != std::string::npos;
        request << "Host: " << (ipv6Literal ? "[" + host + "]" : host) << "\r\n";
        request << "Connection: close\r\n";
        request << "User-Agent: SunoneMoonlight/1.0\r\n";
        if (!postBody.empty())
        {
            request << "Content-Type: " << (contentType.empty() ? "application/x-www-form-urlencoded" : contentType) << "\r\n";
            request << "Content-Length: " << postBody.size() << "\r\n";
        }
        request << "\r\n";
        const std::string header = request.str();
        sendAll(socketHandle, ssl, header.data(), header.size());
        if (!postBody.empty())
            sendAll(socketHandle, ssl, postBody.data(), postBody.size());

        std::string received;
        char buffer[16384];
        for (;;)
        {
            const int count = ssl ? SSL_read(ssl, buffer, sizeof(buffer))
                                  : recv(socketHandle, buffer, sizeof(buffer), 0);
            if (count > 0)
                received.append(buffer, static_cast<std::size_t>(count));
            else
                break;
        }

        const std::size_t headerEnd = received.find("\r\n\r\n");
        if (headerEnd == std::string::npos)
            throw std::runtime_error("Malformed HTTP response");
        const std::string responseHeaders = received.substr(0, headerEnd);
        std::string body = received.substr(headerEnd + 4);
        if (responseHeaders.find("HTTP/") != 0)
            throw std::runtime_error("Malformed HTTP status line");
        const std::size_t statusStart = responseHeaders.find(' ');
        HttpResponse response;
        response.status = statusStart == std::string::npos ? 0 : std::atoi(responseHeaders.c_str() + statusStart + 1);
        std::string lowerHeaders = responseHeaders;
        std::transform(lowerHeaders.begin(), lowerHeaders.end(), lowerHeaders.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (lowerHeaders.find("transfer-encoding: chunked") != std::string::npos)
            body = decodeChunked(body);
        response.body = std::move(body);
        response.peerCertificate = std::move(peerCertificate);

        if (ssl)
            SSL_shutdown(ssl);
        if (ssl)
            SSL_free(ssl);
        if (sslContext)
            SSL_CTX_free(sslContext);
        closesocket(socketHandle);
        return response;
    }
    catch (...)
    {
        if (ssl)
            SSL_free(ssl);
        if (sslContext)
            SSL_CTX_free(sslContext);
        if (socketHandle != INVALID_SOCKET)
            closesocket(socketHandle);
        throw;
    }
}

std::string xmlDecode(std::string value)
{
    const std::pair<const char*, const char*> entities[] = {
        { "&lt;", "<" }, { "&gt;", ">" }, { "&quot;", "\"" },
        { "&apos;", "'" }, { "&amp;", "&" }
    };
    for (const auto& entity : entities)
    {
        std::size_t position = 0;
        while ((position = value.find(entity.first, position)) != std::string::npos)
            value.replace(position, std::strlen(entity.first), entity.second);
    }
    return value;
}

std::string xmlTag(const std::string& xml, const std::string& tag)
{
    const std::string open = "<" + tag;
    const std::size_t start = xml.find(open);
    if (start == std::string::npos)
        return {};
    const std::size_t contentStart = xml.find('>', start + open.size());
    if (contentStart == std::string::npos)
        return {};
    const std::string close = "</" + tag + ">";
    const std::size_t contentEnd = xml.find(close, contentStart + 1);
    if (contentEnd == std::string::npos)
        return {};
    return xmlDecode(xml.substr(contentStart + 1, contentEnd - contentStart - 1));
}

void verifyResponse(const std::string& xml)
{
    const std::size_t root = xml.find("<root");
    if (root == std::string::npos)
        throw std::runtime_error("Malformed host XML response (missing root)");
    const std::size_t rootEnd = xml.find('>', root);
    const std::string attributes = xml.substr(root, rootEnd - root);
    if (attributes.find("status_code=\"200\"") != std::string::npos ||
        attributes.find("status_code='200'") != std::string::npos)
        return;

    std::string message = "Host request failed";
    const std::size_t status = attributes.find("status_message=\"");
    if (status != std::string::npos)
    {
        const std::size_t end = attributes.find('"', status + 15);
        if (end != std::string::npos)
            message += ": " + attributes.substr(status + 15, end - status - 15);
    }
    const std::size_t code = attributes.find("status_code=\"");
    if (code != std::string::npos)
    {
        const std::size_t end = attributes.find('"', code + 13);
        if (end != std::string::npos)
            message += " (" + attributes.substr(code + 13, end - code - 13) + ")";
    }
    throw std::runtime_error(message);
}

std::string commandRequest(
    const std::string& host,
    bool https,
    std::uint16_t port,
    const std::string& command,
    const std::string& arguments,
    const std::string& pinnedCertificate,
    std::uint32_t timeoutMs)
{
    std::string query = "uniqueid=" + ensureIdentity() + "&uuid=" + randomHex(16);
    if (!arguments.empty())
        query += "&" + arguments;
    const HttpResponse response = requestRaw(
        host, https, port, "/" + command, query, {}, {}, pinnedCertificate, timeoutMs);
    verifyResponse(response.body);
    return response.body;
}
}

MoonlightHostClient::MoonlightHostClient(std::string address)
{
    if (address.empty())
        throw std::invalid_argument("Moonlight host address is empty");

    // Accept host, host:port, and [IPv6]:port forms.
    if (address.front() == '[')
    {
        const std::size_t bracket = address.find(']');
        if (bracket != std::string::npos)
        {
            address_ = address.substr(1, bracket - 1);
            if (bracket + 1 < address.size() && address[bracket + 1] == ':')
                httpPort_ = static_cast<std::uint16_t>(std::stoul(address.substr(bracket + 2)));
        }
    }
    else
    {
        const std::size_t colon = address.rfind(':');
        if (colon != std::string::npos && address.find(':') == colon)
        {
            address_ = address.substr(0, colon);
            httpPort_ = static_cast<std::uint16_t>(std::stoul(address.substr(colon + 1)));
        }
    }
    if (address_.empty())
        address_ = address;

    certificatePath_ = "moonlight_host_";
    for (char c : address)
        certificatePath_.push_back(std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
    certificatePath_ += ".crt";
    ensureIdentity();
}

std::string MoonlightHostClient::serverCertificate() const
{
    return readTextFile(certificatePath_);
}

MoonlightServerInfo MoonlightHostClient::getServerInfo()
{
    lastError_.clear();
    std::string xml;
    const std::string pinned = serverCertificate();
    try
    {
        if (!pinned.empty())
        {
            try
            {
                xml = commandRequest(address_, true, httpsPort_, "serverinfo", {}, pinned, 5000);
            }
            catch (const std::exception& e)
            {
                // HTTP remains useful for reporting unpaired state or cert changes.
                std::cerr << "[MoonlightHost] HTTPS serverinfo failed, trying HTTP: " << e.what() << std::endl;
                xml = commandRequest(address_, false, httpPort_, "serverinfo", {}, {}, 5000);
            }
        }
        else
        {
            xml = commandRequest(address_, false, httpPort_, "serverinfo", {}, {}, 5000);
        }

        const std::string httpsPortText = xmlTag(xml, "HttpsPort");
        if (!httpsPortText.empty())
            httpsPort_ = static_cast<std::uint16_t>(std::stoul(httpsPortText));

        MoonlightServerInfo info;
        info.hostname = xmlTag(xml, "hostname");
        info.appVersion = xmlTag(xml, "appversion");
        info.gfeVersion = xmlTag(xml, "GfeVersion");
        info.uuid = xmlTag(xml, "uuid");
        info.httpsPort = httpsPort_;
        info.serverCertificate = pinned;
        info.serverCodecModeSupport = std::atoi(xmlTag(xml, "ServerCodecModeSupport").c_str());
        info.paired = std::atoi(xmlTag(xml, "PairStatus").c_str()) == 1;
        const std::string state = xmlTag(xml, "state");
        if (state.size() >= 12 && state.compare(state.size() - 12, 12, "_SERVER_BUSY") == 0)
            info.currentGameId = std::atoi(xmlTag(xml, "currentgame").c_str());
        return info;
    }
    catch (const std::exception& e)
    {
        lastError_ = e.what();
        throw;
    }
}

std::vector<MoonlightApp> MoonlightHostClient::getAppList()
{
    const std::string xml = commandRequest(
        address_, true, httpsPort_, "applist", {}, serverCertificate(), 5000);
    std::vector<MoonlightApp> apps;
    std::size_t offset = 0;
    while ((offset = xml.find("<App>", offset)) != std::string::npos)
    {
        const std::size_t end = xml.find("</App>", offset);
        if (end == std::string::npos)
            break;
        const std::string block = xml.substr(offset, end + 6 - offset);
        MoonlightApp app;
        app.id = std::atoi(xmlTag(block, "ID").c_str());
        app.title = xmlTag(block, "AppTitle");
        app.hdrSupported = xmlTag(block, "IsHdrSupported") == "1";
        apps.push_back(std::move(app));
        offset = end + 6;
    }
    return apps;
}

int MoonlightHostClient::pair(const std::string& pin)
{
    lastError_.clear();
    const std::string clientCert = readTextFile(kIdentityCert);
    const std::string clientKey = readTextFile(kIdentityKey);
    const std::string uniqueId = ensureIdentity();

    PAIRING_CONFIG config{};
    config.pin = pin.c_str();
    config.clientCertPem = clientCert.c_str();
    config.clientKeyPem = clientKey.c_str();
    config.uniqueId = uniqueId.c_str();

    using ContextPtr = std::unique_ptr<PAIRING_CONTEXT, decltype(&LiFreePairingContext)>;
    ContextPtr context(LiAllocatePairingContext(&config), &LiFreePairingContext);
    if (!context)
    {
        lastError_ = "LiAllocatePairingContext failed";
        return LI_PS_FAILED;
    }

    std::string previousBody;
    std::string pairedCertificate;
    int status = LI_PS_SEND_REQ;
    try
    {
        for (;;)
        {
            PHTTP_REQUEST_DATA rawRequest = nullptr;
            const uint8_t* bodyPointer = previousBody.empty() ? nullptr
                : reinterpret_cast<const uint8_t*>(previousBody.data());
            status = LiNextPairingStep(context.get(), &rawRequest, bodyPointer, previousBody.size());
            if (status != LI_PS_SEND_REQ || !rawRequest)
                break;
            std::unique_ptr<HTTP_REQUEST_DATA, decltype(&LiFreeHttpRequestData)> request(
                rawRequest, &LiFreeHttpRequestData);

            if (request->useHttps && request->unverifiedCertPem)
                pairedCertificate = request->unverifiedCertPem;
            const std::string path = request->path ? request->path : "/";
            const std::string query = request->query ? request->query : "";
            const std::string body = request->postBody
                ? std::string(reinterpret_cast<const char*>(request->postBody), request->postBodyLength)
                : std::string();
            const std::string contentType = request->contentType ? request->contentType : "";
            const std::string expected = request->unverifiedCertPem ? request->unverifiedCertPem : "";

            try
            {
                const HttpResponse response = requestRaw(
                    address_, request->useHttps,
                    request->useHttps ? httpsPort_ : httpPort_,
                    path, query, body, contentType, expected, request->timeoutMs);
                previousBody = response.body;
                if (!request->useHttps && path == "/serverinfo")
                {
                    const std::string port = xmlTag(previousBody, "HttpsPort");
                    if (!port.empty())
                        httpsPort_ = static_cast<std::uint16_t>(std::stoul(port));
                }
            }
            catch (...)
            {
                PHTTP_REQUEST_DATA cleanupRaw = nullptr;
                const int cleanupStatus = LiNextPairingStep(context.get(), &cleanupRaw, nullptr, 0);
                if (cleanupStatus == LI_PS_SEND_REQ && cleanupRaw)
                {
                    std::unique_ptr<HTTP_REQUEST_DATA, decltype(&LiFreeHttpRequestData)> cleanup(
                        cleanupRaw, &LiFreeHttpRequestData);
                    try
                    {
                        requestRaw(address_, cleanup->useHttps,
                            cleanup->useHttps ? httpsPort_ : httpPort_,
                            cleanup->path ? cleanup->path : "/",
                            cleanup->query ? cleanup->query : "", {}, {},
                            cleanup->unverifiedCertPem ? cleanup->unverifiedCertPem : "",
                            cleanup->timeoutMs);
                    }
                    catch (...) {}
                }
                throw;
            }
        }
    }
    catch (const std::exception& e)
    {
        lastError_ = e.what();
        return LI_PS_FAILED;
    }

    if (status == LI_PS_OK)
    {
        if (pairedCertificate.empty() || !writeTextFile(certificatePath_, pairedCertificate))
        {
            lastError_ = "Pairing succeeded but the server certificate could not be saved";
            return LI_PS_FAILED;
        }
    }
    else if (lastError_.empty())
    {
        lastError_ = pairingStatusText(status);
    }
    return status;
}

std::string MoonlightHostClient::startApp(
    int appId, int currentGameId, PSTREAM_CONFIGURATION streamConfig)
{
    if (!streamConfig)
        throw std::invalid_argument("streamConfig is null");

    std::uint32_t riKeyId = 0;
    std::memcpy(&riKeyId, streamConfig->remoteInputAesIv, sizeof(riKeyId));
    riKeyId = ntohl(riKeyId);

    std::ostringstream arguments;
    arguments << "appid=" << appId
        << "&mode=" << streamConfig->width << 'x' << streamConfig->height << 'x' << streamConfig->fps
        << "&additionalStates=1&sops=0"
        << "&rikey=";
    for (unsigned char c : streamConfig->remoteInputAesKey)
        arguments << std::hex << std::uppercase << std::setw(2) << std::setfill('0') << static_cast<unsigned>(c);
    arguments << std::dec
        << "&rikeyid=" << riKeyId
        << "&localAudioPlayMode=0"
        << "&surroundAudioInfo=" << SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(streamConfig->audioConfiguration)
        << "&remoteControllersBitmap=0&gcmap=0&gcpersist=0"
        << LiGetLaunchUrlQueryParameters();

    const std::string response = commandRequest(
        address_, true, httpsPort_, currentGameId != 0 ? "resume" : "launch",
        arguments.str(), serverCertificate(), 120000);
    return xmlTag(response, "sessionUrl0");
}

std::string MoonlightHostClient::pairingStatusText(int status)
{
    switch (status)
    {
    case LI_PS_OK: return "Paired";
    case LI_PS_INCORRECT_PIN: return "Incorrect PIN";
    case LI_PS_ALREADY_IN_PROGRESS: return "Pairing already in progress";
    case LI_PS_MISSING_RESP: return "Host did not respond";
    case LI_PS_SERVER_ID_MISMATCH: return "Server identity mismatch";
    case LI_PS_INVALID_RESP: return "Invalid host response";
    case LI_PS_CRYPTO_ERROR: return "Pairing cryptographic error";
    default: return "Pairing failed";
    }
}
