#pragma once

#include <cstdint>

// Types ELF64 standards
using Elf64_Addr   = uint64_t;
using Elf64_Off    = uint64_t;
using Elf64_Half   = uint16_t;
using Elf64_Word   = uint32_t;
using Elf64_Sword  = int32_t;
using Elf64_Xword  = uint64_t;
using Elf64_Sxword = int64_t;

// Identificateurs d'en-tête ELF
constexpr size_t EI_NIDENT     = 16;
constexpr size_t EI_MAG0       = 0;
constexpr size_t EI_MAG1       = 1;
constexpr size_t EI_MAG2       = 2;
constexpr size_t EI_MAG3       = 3;
constexpr size_t EI_CLASS      = 4;
constexpr size_t EI_DATA       = 5;
constexpr size_t EI_VERSION    = 6;
constexpr size_t EI_OSABI      = 7;
constexpr size_t EI_ABIVERSION = 8;
constexpr size_t EI_PAD        = 9;

// Valeurs magiques ELF
constexpr uint8_t ELFMAG0 = 0x7F;
constexpr uint8_t ELFMAG1 = 'E';
constexpr uint8_t ELFMAG2 = 'L';
constexpr uint8_t ELFMAG3 = 'F';

// Classes d'architecture
constexpr uint8_t ELFCLASSNONE = 0;
constexpr uint8_t ELFCLASS32   = 1;
constexpr uint8_t ELFCLASS64   = 2;

// Encodage des données
constexpr uint8_t ELFDATANONE = 0;
constexpr uint8_t ELFDATA2LSB = 1; // Little Endian
constexpr uint8_t ELFDATA2MSB = 2; // Big Endian

// Versions ELF
constexpr uint8_t EV_NONE    = 0;
constexpr uint8_t EV_CURRENT = 1;

// OS ABI (Orbis OS est basé sur FreeBSD)
constexpr uint8_t ELFOSABI_NONE    = 0;
constexpr uint8_t ELFOSABI_FREEBSD = 9;

// Types de fichiers ELF standards & Sony PS4
constexpr Elf64_Half ET_NONE        = 0;
constexpr Elf64_Half ET_REL         = 1;
constexpr Elf64_Half ET_EXEC        = 2;
constexpr Elf64_Half ET_DYN         = 3;
constexpr Elf64_Half ET_CORE        = 4;
constexpr Elf64_Half ET_SCE_EXEC    = 0xFE10; // Exécutable PS4 standard
constexpr Elf64_Half ET_SCE_RELEXEC = 0xFE18; // Exécutable PS4 relogeable
constexpr Elf64_Half ET_SCE_STUBLIB = 0xFE0C;
constexpr Elf64_Half ET_SCE_DYNEXEC = 0xFE00;
constexpr Elf64_Half ET_SCE_DYNAMIC = 0xFE00;

// Machine cible (PS4 x86-64)
constexpr Elf64_Half EM_NONE   = 0;
constexpr Elf64_Half EM_X86_64 = 62;

// En-tête principal ELF64
#pragma pack(push, 1)
struct Elf64_Ehdr {
    uint8_t    e_ident[EI_NIDENT];
    Elf64_Half e_type;
    Elf64_Half e_machine;
    Elf64_Word e_version;
    Elf64_Addr e_entry;
    Elf64_Off  e_phoff;
    Elf64_Off  e_shoff;
    Elf64_Word e_flags;
    Elf64_Half e_ehsize;
    Elf64_Half e_phentsize;
    Elf64_Half e_phnum;
    Elf64_Half e_shentsize;
    Elf64_Half e_shnum;
    Elf64_Half e_shstrndx;
};
#pragma pack(pop)

// Types de Program Headers (Segments)
constexpr Elf64_Word PT_NULL         = 0;
constexpr Elf64_Word PT_LOAD         = 1;
constexpr Elf64_Word PT_DYNAMIC      = 2;
constexpr Elf64_Word PT_INTERP       = 3;
constexpr Elf64_Word PT_NOTE         = 4;
constexpr Elf64_Word PT_SHLIB        = 5;
constexpr Elf64_Word PT_PHDR         = 6;
constexpr Elf64_Word PT_TLS          = 7;
constexpr Elf64_Word PT_GNU_EH_FRAME = 0x6474E550;
constexpr Elf64_Word PT_GNU_STACK    = 0x6474E551;
constexpr Elf64_Word PT_GNU_RELRO    = 0x6474E552;

// Program Headers spécifiques PS4 (Orbis OS / Sony SCE)
constexpr Elf64_Word PT_SCE_RELA         = 0x60000000;
constexpr Elf64_Word PT_SCE_DYNLIBDATA   = 0x61000000;
constexpr Elf64_Word PT_SCE_PROCPARAM    = 0x61000001;
constexpr Elf64_Word PT_SCE_MODULE_PARAM = 0x61000002;
constexpr Elf64_Word PT_SCE_RELRO        = 0x61000010;
constexpr Elf64_Word PT_SCE_COMMENT      = 0x6FFFFF00;
constexpr Elf64_Word PT_SCE_VERSION      = 0x6FFFFFF0;

// Droits d'accès des segments (p_flags)
constexpr Elf64_Word PF_X = 0x1; // Exécution
constexpr Elf64_Word PF_W = 0x2; // Écriture
constexpr Elf64_Word PF_R = 0x4; // Lecture

// Structure Program Header ELF64
#pragma pack(push, 1)
struct Elf64_Phdr {
    Elf64_Word  p_type;
    Elf64_Word  p_flags;
    Elf64_Off   p_offset;
    Elf64_Addr  p_vaddr;
    Elf64_Addr  p_paddr;
    Elf64_Xword p_filesz;
    Elf64_Xword p_memsz;
    Elf64_Xword p_align;
};
#pragma pack(pop)

// Types d'entrées dynamiques
constexpr Elf64_Sxword DT_NULL         = 0;
constexpr Elf64_Sxword DT_NEEDED       = 1;
constexpr Elf64_Sxword DT_PLTRELSZ     = 2;
constexpr Elf64_Sxword DT_PLTGOT       = 3;
constexpr Elf64_Sxword DT_HASH         = 4;
constexpr Elf64_Sxword DT_STRTAB       = 5;
constexpr Elf64_Sxword DT_SYMTAB       = 6;
constexpr Elf64_Sxword DT_RELA         = 7;
constexpr Elf64_Sxword DT_RELASZ       = 8;
constexpr Elf64_Sxword DT_RELAENT      = 9;
constexpr Elf64_Sxword DT_STRSZ        = 10;
constexpr Elf64_Sxword DT_SYMENT       = 11;
constexpr Elf64_Sxword DT_INIT         = 12;
constexpr Elf64_Sxword DT_FINI         = 13;
constexpr Elf64_Sxword DT_SONAME       = 14;
constexpr Elf64_Sxword DT_RPATH        = 15;
constexpr Elf64_Sxword DT_SYMBOLIC     = 16;
constexpr Elf64_Sxword DT_REL          = 17;
constexpr Elf64_Sxword DT_RELSZ        = 18;
constexpr Elf64_Sxword DT_RELENT       = 19;
constexpr Elf64_Sxword DT_PLTREL       = 20;
constexpr Elf64_Sxword DT_DEBUG        = 21;
constexpr Elf64_Sxword DT_TEXTREL      = 22;
constexpr Elf64_Sxword DT_JMPREL       = 23;
constexpr Elf64_Sxword DT_INIT_ARRAY   = 25;
constexpr Elf64_Sxword DT_FINI_ARRAY   = 26;
constexpr Elf64_Sxword DT_INIT_ARRAYSZ    = 27;
constexpr Elf64_Sxword DT_FINI_ARRAYSZ    = 28;
constexpr Elf64_Sxword DT_PREINIT_ARRAY   = 32;
constexpr Elf64_Sxword DT_PREINIT_ARRAYSZ = 33;

// Tags dynamiques spécifiques PS4 (SCE)
constexpr Elf64_Sxword DT_SCE_FINGERPRINT       = 0x61000007;
constexpr Elf64_Sxword DT_SCE_ORIGINAL_FILENAME = 0x61000009;
constexpr Elf64_Sxword DT_SCE_MODULE_INFO       = 0x6100000D;
constexpr Elf64_Sxword DT_SCE_NEEDED_MODULE     = 0x6100000F;
constexpr Elf64_Sxword DT_SCE_MODULE_ATTR       = 0x61000011;
constexpr Elf64_Sxword DT_SCE_EXPORT_LIB        = 0x61000013;
constexpr Elf64_Sxword DT_SCE_IMPORT_LIB        = 0x61000015;
constexpr Elf64_Sxword DT_SCE_EXPORT_LIB_ATTR   = 0x61000017;
constexpr Elf64_Sxword DT_SCE_IMPORT_LIB_ATTR   = 0x61000019;
constexpr Elf64_Sxword DT_SCE_HASH              = 0x61000025;
constexpr Elf64_Sxword DT_SCE_PLTGOT            = 0x61000027;
constexpr Elf64_Sxword DT_SCE_JMPREL            = 0x61000029;
constexpr Elf64_Sxword DT_SCE_PLTREL            = 0x6100002B;
constexpr Elf64_Sxword DT_SCE_PLTRELSZ          = 0x6100002D;
constexpr Elf64_Sxword DT_SCE_RELA              = 0x6100002F;
constexpr Elf64_Sxword DT_SCE_RELASZ            = 0x61000031;
constexpr Elf64_Sxword DT_SCE_RELAENT           = 0x61000033;
constexpr Elf64_Sxword DT_SCE_STRTAB            = 0x61000035;
constexpr Elf64_Sxword DT_SCE_STRSZ             = 0x61000037;
constexpr Elf64_Sxword DT_SCE_SYMTAB            = 0x61000039;
constexpr Elf64_Sxword DT_SCE_SYMENT            = 0x6100003B;
constexpr Elf64_Sxword DT_SCE_HASHSZ            = 0x6100003D;
constexpr Elf64_Sxword DT_SCE_SYMTABSZ          = 0x6100003F;

// Structure de la table dynamique ELF64
#pragma pack(push, 1)
struct Elf64_Dyn {
    Elf64_Sxword d_tag;
    union {
        Elf64_Xword d_val;
        Elf64_Addr  d_ptr;
    } d_un;
};
#pragma pack(pop)

// Symboles ELF64
#pragma pack(push, 1)
struct Elf64_Sym {
    Elf64_Word    st_name;
    uint8_t       st_info;
    uint8_t       st_other;
    Elf64_Half    st_shndx;
    Elf64_Addr    st_value;
    Elf64_Xword   st_size;
};
#pragma pack(pop)

#define ELF64_ST_BIND(val)       (((unsigned char)(val)) >> 4)
#define ELF64_ST_TYPE(val)       ((val) & 0xF)
#define ELF64_ST_INFO(bind, type) (((bind) << 4) + ((type) & 0xF))

constexpr uint8_t STB_LOCAL  = 0;
constexpr uint8_t STB_GLOBAL = 1;
constexpr uint8_t STB_WEAK   = 2;

constexpr uint8_t STT_NOTYPE  = 0;
constexpr uint8_t STT_OBJECT  = 1;
constexpr uint8_t STT_FUNC    = 2;
constexpr uint8_t STT_SECTION = 3;
constexpr uint8_t STT_FILE    = 4;

// Relocations ELF64 avec addend
#pragma pack(push, 1)
struct Elf64_Rela {
    Elf64_Addr   r_offset;
    Elf64_Xword  r_info;
    Elf64_Sxword r_addend;
};

struct Elf64_Rel {
    Elf64_Addr  r_offset;
    Elf64_Xword r_info;
};
#pragma pack(pop)

#define ELF64_R_SYM(i)     ((Elf64_Word)((i) >> 32))
#define ELF64_R_TYPE(i)    ((Elf64_Word)((i) & 0xFFFFFFFFL))
#define ELF64_R_INFO(s, t) ((((Elf64_Xword)(s)) << 32) + ((Elf64_Xword)(t) & 0xFFFFFFFFL))

// Types de relocation x86-64
constexpr Elf64_Word R_X86_64_NONE      = 0;
constexpr Elf64_Word R_X86_64_64        = 1;
constexpr Elf64_Word R_X86_64_PC32      = 2;
constexpr Elf64_Word R_X86_64_GOT32     = 3;
constexpr Elf64_Word R_X86_64_PLT32     = 4;
constexpr Elf64_Word R_X86_64_COPY      = 5;
constexpr Elf64_Word R_X86_64_GLOB_DAT  = 6;
constexpr Elf64_Word R_X86_64_JUMP_SLOT = 7;
constexpr Elf64_Word R_X86_64_RELATIVE  = 8;
constexpr Elf64_Word R_X86_64_GOTPCREL  = 9;
constexpr Elf64_Word R_X86_64_32        = 10;
constexpr Elf64_Word R_X86_64_32S       = 11;
constexpr Elf64_Word R_X86_64_DTPMOD64  = 16;
constexpr Elf64_Word R_X86_64_DTPOFF64  = 17;
constexpr Elf64_Word R_X86_64_TPOFF64   = 18;

// Structure spécifique de paramètre de processus PS4 / OpenOrbis
#pragma pack(push, 1)
struct SceProcessParam {
    uint64_t size;
    uint32_t magic; // "ORBI" (0x4942524F) ou "PROS" (0x534F5250)
    uint32_t entry_point_offset;
    uint64_t sdk_version;
};

// --- En-tête PS4 SELF (Signed ELF / eboot.bin) ---
constexpr uint32_t SELF_MAGIC = 0x1D3D154F; // Little endian: 0x4F, 0x15, 0x3D, 0x1D

struct SelfHeader {
    uint32_t magic;         // 0x1D3D154F
    uint8_t  version;       // 0x00
    uint8_t  mode;          // 0x01
    uint8_t  endian;        // 0x01
    uint8_t  attr;          // 0x12
    uint32_t key_type;      // Type de clé
    uint16_t header_size;   // Taille en-tête (0x3D0)
    uint16_t meta_size;     // Taille metadata (0x3D0)
    uint64_t file_size;     // Taille totale fichier
    uint16_t num_entries;   // Nombre d'entrées
    uint16_t flags;         // Flags
    uint32_t pad;           // Padding (0)
};

struct SelfEntry {
    uint64_t props;         // (elf_index << 20) | flags
    uint64_t offset;        // Décalage dans le fichier SELF
    uint64_t file_size;     // Taille dans le fichier SELF
    uint64_t memory_size;   // Taille mémoire
};
#pragma pack(pop)

// --- Manette DualShock 4 (libScePad) ---
constexpr uint32_t ORBIS_PAD_BUTTON_L3        = 0x0002;
constexpr uint32_t ORBIS_PAD_BUTTON_R3        = 0x0004;
constexpr uint32_t ORBIS_PAD_BUTTON_OPTIONS   = 0x0008;
constexpr uint32_t ORBIS_PAD_BUTTON_UP        = 0x0010;
constexpr uint32_t ORBIS_PAD_BUTTON_RIGHT     = 0x0020;
constexpr uint32_t ORBIS_PAD_BUTTON_DOWN      = 0x0040;
constexpr uint32_t ORBIS_PAD_BUTTON_LEFT      = 0x0080;
constexpr uint32_t ORBIS_PAD_BUTTON_L2        = 0x0100;
constexpr uint32_t ORBIS_PAD_BUTTON_R2        = 0x0200;
constexpr uint32_t ORBIS_PAD_BUTTON_L1        = 0x0400;
constexpr uint32_t ORBIS_PAD_BUTTON_R1        = 0x0800;
constexpr uint32_t ORBIS_PAD_BUTTON_TRIANGLE  = 0x1000;
constexpr uint32_t ORBIS_PAD_BUTTON_CIRCLE    = 0x2000;
constexpr uint32_t ORBIS_PAD_BUTTON_CROSS     = 0x4000;
constexpr uint32_t ORBIS_PAD_BUTTON_SQUARE    = 0x8000;
constexpr uint32_t ORBIS_PAD_BUTTON_TOUCH_PAD = 0x00100000;

#pragma pack(push, 1)
struct ScePadData {
    uint32_t buttons;
    uint8_t  lx;
    uint8_t  ly;
    uint8_t  rx;
    uint8_t  ry;
    uint8_t  l2;
    uint8_t  r2;
    uint8_t  padding[10];
    uint8_t  connected;
    uint8_t  pad_extra[111];
};

struct SceVideoOutFlipStatus {
    uint64_t count;            // offset 0:  nombre total de flips effectues
    uint64_t processTime;      // offset 8:  duree de traitement (ns)
    uint64_t tsc;              // offset 16: timestamp counter
    int64_t  flipArg;          // offset 24: argument du dernier flip
    uint64_t submitTsc;        // offset 32: timestamp du dernier submit
    uint32_t gcQueueNum;       // offset 40: GNM submits en attente
    uint32_t flipPendingNum;   // offset 44: flips en attente
    uint32_t currentBuffer;    // offset 48: index buffer courant
}; // 52 bytes, padded to 56 by compiler
#pragma pack(pop)

// Types de vecteurs auxiliaires ELF (System V AMD64 auxv)
constexpr uint64_t AT_NULL          = 0;
constexpr uint64_t AT_IGNORE        = 1;
constexpr uint64_t AT_EXECFD        = 2;
constexpr uint64_t AT_PHDR          = 3;
constexpr uint64_t AT_PHENT         = 4;
constexpr uint64_t AT_PHNUM         = 5;
constexpr uint64_t AT_PAGESZ        = 6;
constexpr uint64_t AT_BASE          = 7;
constexpr uint64_t AT_FLAGS         = 8;
constexpr uint64_t AT_ENTRY         = 9;
constexpr uint64_t AT_NOTELF        = 10;
constexpr uint64_t AT_UID           = 11;
constexpr uint64_t AT_EUID          = 12;
constexpr uint64_t AT_GID           = 13;
constexpr uint64_t AT_EGID          = 14;
constexpr uint64_t AT_HWCAP         = 16;
constexpr uint64_t AT_CLKTCK        = 17;
constexpr uint64_t AT_SECURE        = 23;
constexpr uint64_t AT_RANDOM        = 25;
constexpr uint64_t AT_EXECFN        = 31;
constexpr uint64_t AT_SYSINFO_EHDR  = 32;

struct Elf64_auxv_t {
    uint64_t a_type;
    union {
        uint64_t a_val;
    } a_un;
};

#pragma pack(push, 1)
struct SceKernelVirtualQueryInfo {
    uint64_t start;
    uint64_t end;
    int64_t  offset;
    int32_t  protection;
    int32_t  memoryType;
    uint32_t bitfields; // bit 0: isFlexibleMemory, bit 1: isDirectMemory, bit 2: isStack, bit 3: isPooledMemory, bit 4: isCommitted
    char     name[32];
    uint32_t padding;
};

struct SceKernelDirectMemoryQueryInfo {
    int64_t  start;
    int64_t  end;
    int32_t  memoryType;
    uint32_t padding;
};

struct SceKernelEvent {
    uint64_t ident;
    int16_t  filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t  data;
    void*    udata;
};

struct SceVideoOutResolutionStatus {
    uint32_t fullWidth;
    uint32_t fullHeight;
    uint32_t paneWidth;
    uint32_t paneHeight;
};
#pragma pack(pop)
