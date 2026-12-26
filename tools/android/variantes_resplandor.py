#!/usr/bin/env python3
"""Genera las dos variantes del resplandor del cielo (nfsmw_resplandor_cielo: natural y suave).

El filtro de brillos del juego resta el umbral a cada canal por separado: con un cielo claro solo pasa el
azul y deja bordes azules en tejados y arboles. Las variantes salen del shader del propio juego, asi que NO
se publican: este guion las hace en local desde la biblioteca de shaders de cada uno (la que prepara
preparar_nativo.py) y las deja donde nfsmw_nativo_dibujos.cpp las busca, en ficheros que git ignora. Sin
ellas el ajuste no hace nada.

  natural  la misma energia de resplandor, con el tono del color de origen
  suave    el umbral se aplica al brillo total: mucho menos halo

Uso: variantes_resplandor.py <nfsmw_shaders.nfsp> <huella en hexadecimal> <carpeta src de la app>
La huella es kHuellaBrightPass en el nfsmw_nativo_dibujos.cpp de esa misma carpeta.
Necesita spirv-dis, spirv-as y spirv-val (paquete spirv-tools).
"""
import re
import struct
import subprocess
import sys
from pathlib import Path


def sacar(biblioteca, huella):
    d = Path(biblioteca).read_bytes()
    if d[:8] != b'NFSSPV\0\0':
        sys.exit('No es una biblioteca de shaders del motor nativo')
    p = 24
    for _ in range(struct.unpack_from('<I', d, 12)[0]):
        original, palabras, h = struct.unpack_from('<IIQ', d, p)
        p += 16 + original
        if h == huella:
            return d[p:p + 4 * palabras]
        p += 4 * palabras
    sys.exit(f'La biblioteca no tiene el shader {huella:016X}')


def tool(orden, datos):
    r = subprocess.run(orden, input=datos, capture_output=True)
    if r.returncode:
        sys.exit(f'{orden[0]}: {r.stderr.decode()}')
    return r.stdout


def uno(patron, texto):
    m = re.findall(patron, texto, re.M)
    if len(m) != 1:
        sys.exit(f'El shader no tiene la forma esperada ({len(m)} veces): {patron}')
    return m[0]


def variante(asm, suave):
    # umbral: color - umbral; brillo = max(eso, 0); salida = {brillo, alfa}
    neg, umbral = uno(r'^\s*(%\d+) = OpFNegate %v3float (%\d+)$', asm)
    resta, color = uno(rf'^\s*(%\d+) = OpFAdd %v3float (%\d+) {neg}$', asm)
    copia = uno(rf'^\s*(%\d+) = OpVectorShuffle %v3float {resta} %\d+ 0 1 2$', asm)
    linea, brillo = uno(rf'^(\s*(%\d+) = OpExtInst %v3float %1 NMax {copia} %\d+)$', asm)
    uso = uno(rf'^(\s*%\d+ = OpVectorShuffle %v4float %\d+ {brillo} 4 5 6 3)$', asm)
    s = [linea, '%rs_total = OpDot %float ' + color + ' %rs_unos',
         '%rs_divisor = OpExtInst %float %1 NMax %rs_total %rs_minimo']
    if suave:
        s += ['%rs_umbral = OpDot %float ' + umbral + ' %rs_unos',
              '%rs_resto = OpFSub %float %rs_total %rs_umbral',
              '%rs_energia = OpExtInst %float %1 NMax %rs_resto %float_0']
    else:
        s += ['%rs_energia = OpDot %float ' + brillo + ' %rs_unos']
    s += ['%rs_factor = OpFDiv %float %rs_energia %rs_divisor',
          '%rs_salida = OpVectorTimesScalar %v3float ' + color + ' %rs_factor']
    asm = asm.replace(linea, '\n'.join(s)).replace(uso, uso.replace(f' {brillo} ', ' %rs_salida '))
    fn = uno(r'^(\s*%main = OpFunction .*)$', asm)
    return asm.replace(fn, '%rs_unos = OpConstantComposite %v3float %float_1 %float_1 %float_1\n'
                           '%rs_minimo = OpConstant %float 0.0001\n' + fn)


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    spv = sacar(sys.argv[1], int(sys.argv[2], 16))
    asm = tool(['spirv-dis', '-'], spv).decode()
    version = uno(r'^; Version: (\d\.\d)$', asm)
    for suave, nombre, tabla in ((False, 'energia', 'kSpirvResplandorEnergia'), (True, 'suave', 'kSpirvResplandorSuave')):
        nuevo = tool(['spirv-as', '--target-env', 'spv' + version, '-', '-o', '-'], variante(asm, suave).encode())
        tool(['spirv-val', '--target-env', 'vulkan1.2', '-'], nuevo)
        w = struct.unpack(f'<{len(nuevo) // 4}I', nuevo)
        filas = '\n'.join('  ' + ' '.join(f'0x{x:08X},' for x in w[i:i + 8]) for i in range(0, len(w), 8))
        f = Path(sys.argv[3]) / f'nfsmw_nativo_resplandor_{nombre}_spirv.h'
        f.write_text('// Generado por tools/android/variantes_resplandor.py. Derivado del juego: no publicar.\n'
                     f'#pragma once\n#include <cstdint>\nstatic const uint32_t {tabla}[] = {{\n{filas}\n}};\n')
        print(f, len(w), 'palabras')


if __name__ == '__main__':
    main()
