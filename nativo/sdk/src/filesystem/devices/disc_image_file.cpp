/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/filesystem/devices/disc_image_device.h>
#include <rex/filesystem/devices/disc_image_entry.h>
#include <rex/filesystem/devices/disc_image_file.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>

// LOCAL PATCH (NFSMW Android): game texts in another language, without touching the image.
REXCVAR_DEFINE_STRING(disc_parche_textos, "", "Filesystem",
                      "File with same-size replacements for blocks of the disc files (format in "
                      "disc_image_file.cpp). Empty = the original texts");

namespace rex::filesystem {

namespace {

/*
 * Blocks replaced while they are read, each in every place of the disc that has a copy of it (the game's texts
 * are in their own file and again inside a bundle). Format, little endian:
 *   0  "NFSMWTX3"   8 u32 blocks   12 u32 0, and for each block:
 *      u32 length   u32 FNV-1a of the original block   u32 places   u32 0
 *      the places: name of the disc file, 32 bytes, zero padded, and u64 offset in it
 *      the new block
 * A place is only replaced if the image has the original block there, checked once.
 */
struct SitioTextos {
  std::string nombre;
  uint64_t desde = 0;
  uint32_t huella = 0;
  std::shared_ptr<const std::vector<uint8_t>> datos;
  mutable std::once_flag una_vez;
  mutable bool valido = false;
};
struct ParcheTextos {
  std::deque<SitioTextos> sitios;
};

uint32_t Huella(const uint8_t* p, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; ++i) {
    h = (h ^ p[i]) * 16777619u;
  }
  return h;
}

bool LeerParche(std::ifstream& f, ParcheTextos& p) {
  char cabecera[16] = {};
  uint32_t bloques = 0;
  if (!f.read(cabecera, sizeof(cabecera)) || std::memcmp(cabecera, "NFSMWTX3", 8) != 0) {
    return false;
  }
  std::memcpy(&bloques, cabecera + 8, 4);
  if (bloques == 0 || bloques > 256) {
    return false;
  }
  for (uint32_t b = 0; b < bloques; ++b) {
    uint32_t c[4] = {};  // length, hash, places, 0
    if (!f.read(reinterpret_cast<char*>(c), sizeof(c)) || c[0] == 0 || c[0] > 4u * 1024 * 1024 || c[2] == 0 ||
        c[2] > 16) {
      return false;
    }
    auto datos = std::make_shared<std::vector<uint8_t>>(c[0]);
    for (uint32_t i = 0; i < c[2]; ++i) {
      char sitio[40] = {};
      if (!f.read(sitio, sizeof(sitio))) {
        return false;
      }
      SitioTextos& s = p.sitios.emplace_back();
      s.nombre.assign(sitio, strnlen(sitio, 32));
      std::memcpy(&s.desde, sitio + 32, 8);
      s.huella = c[1];
      s.datos = datos;
    }
    if (!f.read(reinterpret_cast<char*>(datos->data()), c[0])) {
      return false;
    }
  }
  return true;
}

void CargarParche(ParcheTextos& p) {
  const std::string ruta = REXCVAR_GET(disc_parche_textos);
  if (ruta.empty()) {
    return;
  }
  std::ifstream f(ruta, std::ios::binary);
  if (!LeerParche(f, p)) {
    p.sitios.clear();
    REXLOG_WARN("[textos] {}: no se puede leer o no es un parche de textos; se usan los originales", ruta);
    return;
  }
  REXLOG_INFO("[textos] {}: {} sitios del disco", ruta, p.sitios.size());
}

const ParcheTextos& Parche() {
  static ParcheTextos p;
  static std::once_flag una_vez;
  std::call_once(una_vez, [] { CargarParche(p); });
  return p;
}

}  // namespace

DiscImageFile::DiscImageFile(uint32_t file_access, DiscImageEntry* entry)
    : File(file_access, entry), entry_(entry) {}

DiscImageFile::~DiscImageFile() = default;

void DiscImageFile::Destroy() {
  delete this;
}

X_STATUS DiscImageFile::ReadSync(std::span<uint8_t> buffer, size_t byte_offset,
                                 size_t* out_bytes_read) {
  if (byte_offset >= entry_->size()) {
    return X_STATUS_END_OF_FILE;
  }
  size_t real_offset = entry_->data_offset() + byte_offset;
  size_t real_length = std::min(buffer.size(), entry_->data_size() - byte_offset);
#if REX_PLATFORM_IOS
  // PARCHE LOCAL - iOS: read from the image file (disc_image_device.cpp).
  if (!static_cast<DiscImageDevice*>(entry_->device())->ReadAt(real_offset, buffer.data(),
                                                                 real_length)) {
    return X_STATUS_UNSUCCESSFUL;
  }
#else
  std::memcpy(buffer.data(), entry_->mmap()->data() + real_offset, real_length);
  const ParcheTextos& parche = Parche();
  for (const SitioTextos& s : parche.sitios) {
    const uint64_t fin = s.desde + s.datos->size();
    if (byte_offset >= fin || s.desde >= byte_offset + real_length || entry_->name() != s.nombre) {
      continue;
    }
    std::call_once(s.una_vez, [&] {
      s.valido = fin <= entry_->data_size() &&
                 Huella(entry_->mmap()->data() + entry_->data_offset() + s.desde, s.datos->size()) ==
                     s.huella;
      if (s.valido) {
        REXLOG_INFO("[textos] aplicado en {} ({})", s.nombre, s.desde);
      } else {
        REXLOG_WARN("[textos] {} ({}): no son los textos esperados; se dejan los originales", s.nombre, s.desde);
      }
    });
    if (s.valido) {
      const uint64_t desde = std::max<uint64_t>(byte_offset, s.desde);
      const uint64_t hasta = std::min<uint64_t>(byte_offset + real_length, fin);
      std::memcpy(buffer.data() + (desde - byte_offset), s.datos->data() + (desde - s.desde),
                  size_t(hasta - desde));
    }
  }
#endif
  *out_bytes_read = real_length;
  return X_STATUS_SUCCESS;
}

}  // namespace rex::filesystem
