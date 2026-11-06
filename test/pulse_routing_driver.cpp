// Drive the Pulse sink-migration helpers against a fake pactl, never a server.
#include "pulse_backend.hpp"
#include <iostream>
#include <string>

int main() {
    crossfeed::PulseBackend backend;
    std::string command;
    while (std::getline(std::cin, command)) {
        if (command == "QUIT") break;
        if (command.compare(0, 6, "PRIME ") == 0) {
            const size_t split = command.find(' ', 6);
            if (split == std::string::npos) {
                std::cout << "error\tPRIME <original-default> <active>" << std::endl;
                continue;
            }
            crossfeed::PulseRoutingTestAccess::prime(backend, command.substr(6, split - 6),
                                                     command.substr(split + 1));
            std::cout << "ok" << std::endl;
        } else if (command == "LOAD") {
            std::cout << (crossfeed::PulseRoutingTestAccess::load(backend) ? "loaded" : "error")
                      << std::endl;
        } else if (command == "UNLOAD") {
            crossfeed::PulseRoutingTestAccess::unload(backend);
            std::cout << "unloaded" << std::endl;
        } else {
            std::cout << "error\tunknown " << command << std::endl;
        }
    }
    return 0;
}
