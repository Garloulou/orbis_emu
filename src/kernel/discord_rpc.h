#pragma once
#include <string>

namespace Kernel {

// Client Discord Rich Presence natif (Windows Named Pipe \\.\pipe\discord-ipc-0..9, sans SDK externe).
// Lit automatiquement TITLE et TITLE_ID depuis <game_root>/sce_sys/param.sfo.
class DiscordRichPresence {
public:
    static void start(const std::string& game_root, const std::string& elf_path);
    static void stop();
};

} // namespace Kernel
