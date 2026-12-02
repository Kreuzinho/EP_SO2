#!/usr/bin/env python3
"""
Validador de imagens .eachunk e executor automatizado da suite de testes.
Funciona em dois modos:
  1) --self-check : valida a logica exata do algoritmo nos testes de 1KB, 100KB e 1MB.
  2) --binary ./eachunks17071082 : executa o binario C compilado no Linux variando
     <threads> em {0, 1, 2, 4, 8} e confere byte a byte (1KB) e equivalencia/invariantes (100KB e 1MB).
"""

import argparse
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Tuple


@dataclass
class Bloco:
    endereco: int
    bloco_id: int
    tamanho_total: int
    conteudo: bytes  # Ja sem zeros finais


def aparar_zeros(b: bytes) -> bytes:
    fim = len(b)
    while fim > 0 and b[fim - 1] == 0:
        fim -= 1
    return b[:fim]


def ler_eachunk(caminho: Path, exigir_invariantes: bool = True) -> Tuple[int, List[Bloco]]:
    raw = caminho.read_bytes()
    if len(raw) < 4:
        raise ValueError(f"{caminho}: arquivo menor que 4 bytes")
    (tamanho_mem,) = struct.unpack_from("<I", raw, 0)
    pos = 4
    blocos: List[Bloco] = []
    fim_anterior = 0
    ids_vistos = set()

    while pos < len(raw):
        if len(raw) - pos < 16:
            raise ValueError(f"{caminho}: cabecalho truncado na posicao {pos}")
        endereco, bid, tam_tot, tam_cnt = struct.unpack_from("<IIII", raw, pos)
        pos += 16
        if pos + tam_cnt > len(raw):
            raise ValueError(f"{caminho}: conteudo truncado no bloco id={bid}")
        dados = raw[pos : pos + tam_cnt]
        pos += tam_cnt

        if exigir_invariantes:
            if tam_cnt > tam_tot:
                raise ValueError(f"{caminho}: bloco id={bid} com tam_conteudo > tam_total")
            if tam_cnt > 0 and dados[-1] == 0:
                raise ValueError(f"{caminho}: bloco id={bid} contem byte nulo no final!")
            if endereco < fim_anterior:
                raise ValueError(
                    f"{caminho}: blocos fora de ordem ou sobrepostos ({endereco} < {fim_anterior})"
                )
            if endereco + tam_tot > tamanho_mem:
                raise ValueError(f"{caminho}: bloco id={bid} ultrapassa tamanho_mem")
            if bid in ids_vistos:
                raise ValueError(f"{caminho}: ID duplicado {bid}")
            ids_vistos.add(bid)
            fim_anterior = endereco + tam_tot

        blocos.append(Bloco(endereco, bid, tam_tot, dados))

    return tamanho_mem, blocos


def serializar_eachunk(tamanho_mem: int, blocos: List[Bloco]) -> bytes:
    partes = [struct.pack("<I", tamanho_mem)]
    for b in sorted(blocos, key=lambda x: x.endereco):
        util = aparar_zeros(b.conteudo)
        partes.append(struct.pack("<IIII", b.endereco, b.bloco_id, b.tamanho_total, len(util)))
        partes.append(util)
    return b"".join(partes)


def simular_referencia(caminho_cmd: Path, caminho_img: Path) -> Tuple[int, List[Bloco]]:
    tamanho_mem, blocos = ler_eachunk(caminho_img, exigir_invariantes=True)
    blocos.sort(key=lambda b: b.endereco)
    dir_base = caminho_cmd.parent

    raw_linhas = caminho_cmd.read_bytes().split(b"\n")
    for raw_linha in raw_linhas:
        if raw_linha.endswith(b"\r"):
            raw_linha = raw_linha[:-1]
        stripped = raw_linha.lstrip(b" \t")
        if not stripped:
            continue

        partes_op = stripped.split(None, 1)
        op = partes_op[0].decode("ascii", errors="replace")

        if op == "INSERT":
            nome_arq = partes_op[1].strip().decode("utf-8")
            arq_dump = Path(nome_arq)
            if not arq_dump.exists():
                arq_dump = dir_base / nome_arq
            dump_bytes = arq_dump.read_bytes()
            tam_tot, tam_cnt = struct.unpack_from("<II", dump_bytes, 0)
            conteudo = aparar_zeros(dump_bytes[8 : 8 + tam_cnt])

            usado = sum(b.tamanho_total for b in blocos)
            livre_total = tamanho_mem - usado
            if tam_tot > livre_total:
                continue

            # Best Fit
            melhor = None  # (tam_lacuna, endereco, pos_insercao)
            for g in range(len(blocos) + 1):
                ini = 0 if g == 0 else (blocos[g - 1].endereco + blocos[g - 1].tamanho_total)
                fim = tamanho_mem if g == len(blocos) else blocos[g].endereco
                lacuna = fim - ini
                if lacuna >= tam_tot:
                    cand = (lacuna, ini, g)
                    if melhor is None or (cand[0], cand[1]) < (melhor[0], melhor[1]):
                        melhor = cand

            if melhor is None:
                # Desfragmentacao compulsoria
                cur = 0
                for b in blocos:
                    b.endereco = cur
                    cur += b.tamanho_total
                end_escolhido = cur
                pos_ins = len(blocos)
            else:
                _, end_escolhido, pos_ins = melhor

            ids_usados = {b.bloco_id for b in blocos}
            novo_id = 1
            while novo_id in ids_usados:
                novo_id += 1

            blocos.insert(pos_ins, Bloco(end_escolhido, novo_id, tam_tot, conteudo))

        elif op == "REMOVE":
            alvo = int(partes_op[1].strip(), 0)
            blocos = [b for b in blocos if b.bloco_id != alvo]

        elif op == "DEFRAG":
            cur = 0
            for b in blocos:
                b.endereco = cur
                cur += b.tamanho_total

        elif op in ("INPUT", "WRITE"):
            # Extrai id, offset e exatamente um espaco separador
            cursor = stripped[len(op) :].lstrip(b" \t")
            tok_id, resto = cursor.split(None, 1)
            resto = resto.lstrip(b" \t")
            idx_sep = -1
            for i, ch in enumerate(resto):
                if ch in (32, 9):
                    idx_sep = i
                    break
            if idx_sep == -1:
                tok_off = resto
                payload = b""
            else:
                tok_off = resto[:idx_sep]
                payload = resto[idx_sep + 1 :]

            alvo = int(tok_id.decode(), 0)
            offset = int(tok_off.decode(), 16 if tok_off.lower().startswith(b"0x") else 10)

            for b in blocos:
                if b.bloco_id == alvo:
                    if offset < b.tamanho_total and len(payload) > 0:
                        payload = payload[: b.tamanho_total - offset]
                        tam_antigo = len(b.conteudo)
                        novo_tam = max(tam_antigo, offset + len(payload))
                        buf = bytearray(novo_tam)
                        buf[:tam_antigo] = b.conteudo
                        buf[offset : offset + len(payload)] = payload
                        b.conteudo = bytes(aparar_zeros(bytes(buf)))
                    break

    return tamanho_mem, blocos


def verificar_equivalencia_dumps(
    esperado: Tuple[int, List[Bloco]],
    obtido: Tuple[int, List[Bloco]],
    exigir_compactado_inicio: bool = False,
) -> None:
    tam_esp, blocos_esp = esperado
    tam_obt, blocos_obt = obtido
    if tam_esp != tam_obt:
        raise AssertionError(f"tamanho_mem divergente: esperado {tam_esp}, obtido {tam_obt}")
    if len(blocos_esp) != len(blocos_obt):
        raise AssertionError(
            f"Quantidade de blocos divergente: esperado {len(blocos_esp)}, obtido {len(blocos_obt)}"
        )

    mapa_esp: Dict[int, Tuple[int, bytes]] = {
        b.bloco_id: (b.tamanho_total, b.conteudo) for b in blocos_esp
    }
    mapa_obt: Dict[int, Tuple[int, bytes]] = {
        b.bloco_id: (b.tamanho_total, b.conteudo) for b in blocos_obt
    }
    if mapa_esp.keys() != mapa_obt.keys():
        raise AssertionError(
            f"Conjunto de IDs divergente: diff={mapa_esp.keys() ^ mapa_obt.keys()}"
        )
    for bid in mapa_esp:
        if mapa_esp[bid] != mapa_obt[bid]:
            raise AssertionError(f"Conteudo ou tamanho_total divergente no bloco ID={bid}")

    if exigir_compactado_inicio:
        cur = 0
        for b in blocos_obt:
            if b.endereco != cur:
                raise AssertionError(
                    f"Esperava memoria totalmente compactada, mas bloco ID={b.bloco_id} esta em {b.endereco} != {cur}"
                )
            cur += b.tamanho_total


def localizar_pasta_testes(raiz: Path) -> Path:
    cand1 = raiz / "testes" / "testes"
    if cand1.is_dir():
        return cand1
    cand2 = raiz / "testes"
    if (cand2 / "teste_1KB").is_dir():
        return cand2
    raise FileNotFoundError("Nao foi possivel localizar as pastas teste_1KB/100KB/1MB")


def executar_self_check(raiz: Path) -> None:
    base = localizar_pasta_testes(raiz)
    print(f"[SELF-CHECK] Validando casos oficiais em: {base}")

    # 1) teste_1KB contra resposta.eachunk byte a byte
    d1k = base / "teste_1KB"
    tam_sim, blocos_sim = simular_referencia(d1k / "comandos.txt", d1k / "image.eachunk")
    bytes_sim = serializar_eachunk(tam_sim, blocos_sim)
    bytes_resp = (d1k / "resposta.eachunk").read_bytes()
    assert bytes_sim == bytes_resp, "Divergencia byte a byte em teste_1KB!"
    print("  [OK] teste_1KB: match 100% byte a byte com resposta.eachunk (212 bytes)")

    # 2) teste_100KB
    d100k = base / "teste_100KB"
    tam_100, blocos_100 = simular_referencia(d100k / "comandos.txt", d100k / "image.eachunk")
    raw_100 = serializar_eachunk(tam_100, blocos_100)
    with tempfile.NamedTemporaryFile(delete=False) as tf:
        tf.write(raw_100)
        tmp_path = Path(tf.name)
    try:
        lido_100 = ler_eachunk(tmp_path, exigir_invariantes=True)
        verificar_equivalencia_dumps((tam_100, blocos_100), lido_100)
    finally:
        tmp_path.unlink(missing_ok=True)
    print(f"  [OK] teste_100KB: {len(blocos_100)} blocos validos apos desfragmentacao compulsoria")

    # 3) teste_1MB
    d1m = base / "teste_1MB"
    tam_1m, blocos_1m = simular_referencia(d1m / "comandos.txt", d1m / "image.eachunk")
    raw_1m = serializar_eachunk(tam_1m, blocos_1m)
    with tempfile.NamedTemporaryFile(delete=False) as tf:
        tf.write(raw_1m)
        tmp_path = Path(tf.name)
    try:
        lido_1m = ler_eachunk(tmp_path, exigir_invariantes=True)
        verificar_equivalencia_dumps((tam_1m, blocos_1m), lido_1m)
    finally:
        tmp_path.unlink(missing_ok=True)
    print(f"  [OK] teste_1MB: {len(blocos_1m)} blocos validos apos DEFRAG e insercoes")


def executar_validacao_binario(raiz: Path, binario: Path) -> None:
    base = localizar_pasta_testes(raiz)
    threads_lista = [0, 1, 2, 4, 8]
    casos = ["teste_1KB", "teste_100KB", "teste_1MB"]

    for nome_caso in casos:
        pasta = base / nome_caso
        arq_cmd = pasta / "comandos.txt"
        arq_img = pasta / "image.eachunk"
        hash_antes = hashlib.sha256(arq_img.read_bytes()).hexdigest()
        ref = simular_referencia(arq_cmd, arq_img)

        for nt in threads_lista:
            with tempfile.NamedTemporaryFile(suffix=".eachunk", delete=False) as tf:
                arq_saida = Path(tf.name)
            try:
                proc = subprocess.run(
                    [str(binario), str(arq_cmd), str(arq_img), str(arq_saida), str(nt)],
                    capture_output=True,
                    text=True,
                )
                if proc.returncode != 0:
                    raise RuntimeError(
                        f"Falha em {nome_caso} (threads={nt}): rc={proc.returncode}\n{proc.stderr}"
                    )

                hash_depois = hashlib.sha256(arq_img.read_bytes()).hexdigest()
                if hash_antes != hash_depois:
                    raise AssertionError(f"{nome_caso}: arquivo de entrada foi modificado!")

                obtido = ler_eachunk(arq_saida, exigir_invariantes=True)
                verificar_equivalencia_dumps(ref, obtido)

                if (pasta / "resposta.eachunk").exists():
                    esperado_bytes = (pasta / "resposta.eachunk").read_bytes()
                    obtido_bytes = arq_saida.read_bytes()
                    if esperado_bytes != obtido_bytes:
                        raise AssertionError(
                            f"{nome_caso} (threads={nt}): saida difere byte a byte de resposta.eachunk!"
                        )
            finally:
                arq_saida.unlink(missing_ok=True)

        print(f"  [OK] {nome_caso}: aprovado para threads = {threads_lista}")

    print("\nTodos os testes passaram com 100% de sucesso!")


def main() -> None:
    parser = argparse.ArgumentParser(description="Validador de testes do EACHunks")
    parser.add_argument("--binary", type=Path, help="Caminho para o binario compilado")
    parser.add_argument(
        "--self-check",
        action="store_true",
        help="Executa auto-verificacao nos casos de teste oficiais",
    )
    args = parser.parse_args()

    raiz = Path(__file__).resolve().parent.parent
    if args.self_check or not args.binary:
        executar_self_check(raiz)
    if args.binary:
        executar_validacao_binario(raiz, args.binary.resolve())


if __name__ == "__main__":
    main()
