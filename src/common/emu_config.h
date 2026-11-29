#pragma once
// =========================================================================
// Configuration de l'emulateur : orbis_emu.ini (a cote de orbis_emu.exe, ou dans le
// dossier courant). Une variable d'environnement ORBIS_<CLE EN MAJUSCULES> remplace
// toujours la valeur du fichier (ex: sysmodules=1  <->  ORBIS_SYSMODULES=1).
// Format : "cle = valeur", commentaires avec # ou ;
// =========================================================================
#include <string>
#include <vector>

namespace Kernel {

class EmuConfig {
public:
    static EmuConfig& instance();

    std::string get(const std::string& key, const std::string& def = "") const;
    bool        get_bool(const std::string& key, bool def) const;
    std::vector<std::string> get_list(const std::string& key) const; // separe par , ou ;

    // Charge un fichier .ini specifique au jeu (ecrase les valeurs de orbis_emu.ini)
    void load_game_config(const std::string& title_id);

    // Dossier de l'executable (sans slash final)
    const std::string& exe_dir() const { return m_exe_dir; }
    const std::string& loaded_path() const { return m_path; }
    const std::string& game_config_path() const { return m_game_path; }

private:
    EmuConfig();
    void load_file(const std::string& path);
    std::string m_exe_dir;
    std::string m_path;
    std::string m_game_path;
    std::vector<std::pair<std::string, std::string>> m_values;
};

} // namespace Kernel
