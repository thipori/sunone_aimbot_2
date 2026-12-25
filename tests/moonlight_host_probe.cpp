#include <iostream>
#include <string>

#include "capture/moonlight_host_client.h"

namespace
{
void usage()
{
    std::cout << "Usage:\n"
        << "  moonlight_host_probe serverinfo <host>\n"
        << "  moonlight_host_probe pair <host> <pin>\n"
        << "  moonlight_host_probe apps <host>\n";
}
}

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        usage();
        return 1;
    }

    try
    {
        const std::string command = argv[1];
        MoonlightHostClient client(argv[2]);
        if (command == "serverinfo")
        {
            const auto info = client.getServerInfo();
            std::cout << "Host: " << info.hostname << "\n"
                << "App version: " << info.appVersion << "\n"
                << "UUID: " << info.uuid << "\n"
                << "Paired: " << (info.paired ? "yes" : "no") << "\n"
                << "Current game ID: " << info.currentGameId << "\n"
                << "HTTPS port: " << info.httpsPort << "\n"
                << "Codec support: " << info.serverCodecModeSupport << std::endl;
            return 0;
        }
        if (command == "pair" && argc == 4)
        {
            const int status = client.pair(argv[3]);
            std::cout << MoonlightHostClient::pairingStatusText(status);
            if (!client.lastError().empty())
                std::cout << ": " << client.lastError();
            std::cout << std::endl;
            return status == LI_PS_OK ? 0 : 2;
        }
        if (command == "apps")
        {
            const auto info = client.getServerInfo();
            std::cout << "Paired: " << (info.paired ? "yes" : "no") << "\n";
            const auto apps = client.getAppList();
            for (const auto& app : apps)
                std::cout << app.id << "\t" << app.title << (app.hdrSupported ? "\tHDR" : "") << "\n";
            std::cout << std::flush;
            return 0;
        }
        usage();
        return 1;
    }
    catch (const std::exception& e)
    {
        std::cerr << "Host probe failed: " << e.what() << std::endl;
        return 3;
    }
}
