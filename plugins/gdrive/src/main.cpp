// mpvx's Google Drive plugin as a program of its own.
#include "gdrive/plugin.hpp"
#include "sdk/transport.hpp"

int main() { return mpvx::gdrive::run(*mpvx::sdk::pipe_transport()); }
