#ifndef MOONLIGHT_HOST_CLIENT_H
#define MOONLIGHT_HOST_CLIENT_H

#include <cstdint>
#include <string>
#include <vector>

#include "Limelight.h"

struct MoonlightServerInfo
{
    std::string hostname;
    std::string appVersion;
    std::string gfeVersion;
    std::string uuid;
    std::string serverCertificate;
    std::uint16_t httpsPort = 47984;
    int serverCodecModeSupport = 0;
    int currentGameId = 0;
    bool paired = false;
};

struct MoonlightApp
{
    int id = 0;
    std::string title;
    bool hdrSupported = false;
};

// Small synchronous Qt-free Sunshine host API used by the capture worker and
// the initial command-line probe. The same class will back the ImGui controls.
class MoonlightHostClient
{
public:
    explicit MoonlightHostClient(std::string address);

    const std::string& address() const { return address_; }
    std::uint16_t httpPort() const { return httpPort_; }

    MoonlightServerInfo getServerInfo();
    std::vector<MoonlightApp> getAppList();
    int pair(const std::string& pin);
    std::string startApp(int appId, int currentGameId, PSTREAM_CONFIGURATION streamConfig);

    std::string serverCertificate() const;
    std::string lastError() const { return lastError_; }
    static std::string pairingStatusText(int status);

private:
    std::string address_;
    std::uint16_t httpPort_ = 47989;
    std::uint16_t httpsPort_ = 47984;
    std::string certificatePath_;
    std::string lastError_;
};

#endif // MOONLIGHT_HOST_CLIENT_H
