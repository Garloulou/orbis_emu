#pragma once

#include <cstdint>
#include <string>

namespace OrbisNames {

// Table NID -> nom (peuplee automatiquement par SyscallManager + entries connues)
void        register_nid_name(uint64_t nid, const char* name);
const char* nid_name(uint64_t nid);

// Codes de retour SCE_* / errno PS4
const char* sce_error_name(int64_t code);

// Registres GCN / Liverpool (adresse octet: 0x28000+ context, 0x2C00+ SH, 0x30000+ uconfig)
const char* gcn_reg_name(uint32_t reg_byte_addr);

// Opcodes PM4 Type 3
const char* pm4_opcode_name(uint8_t opcode);

// Flags lisibles
std::string decode_prot_flags(uint32_t prot);
std::string decode_open_flags(int flags);
std::string decode_mmap_flags(int flags);

} // namespace OrbisNames
