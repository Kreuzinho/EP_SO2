#!/usr/bin/env python3
"""
Gerador de cargas sinteticas (pequena e grande) e avaliador estatistico de desempenho
para o relatorio do EP2 (EACHunks).
Mede media, desvio padrao, intervalo de confianca de 95% (t-Student) e outliers (IQR)
para <threads> variando em [1, 2, 4, 8] (e tambem 0).
"""

import argparse
import csv
import math
import random
import statistics
import struct
import subprocess
import time
from pathlib import Path
from typing import Dict, List, Tuple

# Valores criticos t-Student bicaudal (95% de confianca) por graus de liberdade (n - 1)
T_CRITICO_95: Dict[int, float] = {
    4: 2.776,
    9: 2.262,
    14: 2.145,
    19: 2.093,
    29: 2.045,
}


def obter_t_critico(n: int) -> float:
    gl = n - 1
    if gl in T_CRITICO_95:
        return T_CRITICO_95[gl]
    if gl >= 30:
        return 1.960
    # Aproximacao conservadora para valores intermediarios
    chaves = sorted(T_CRITICO_95.keys())
    for k in chaves:
        if gl <= k:
            return T_CRITICO_95[k]
    return 2.000


def gerar_carga(
    pasta: Path,
    semente: int,
    num_blocos_iniciais: int,
    num_inserts: int,
    num_inputs: int,
    num_defrags: int,
) -> Tuple[Path, Path]:
    pasta.mkdir(parents=True, exist_ok=True)
    rng = random.Random(semente)

    # Cria imagem fragmentada (blocos intercalados com lacunas de tamanhos variados)
    partes_img = []
    endereco_atual = 0
    blocos_ativos = []
    for i in range(1, num_blocos_iniciais + 1):
        lacuna = rng.randint(16, 512)
        endereco_atual += lacuna
        tam_tot = rng.randint(64, 512)
        tam_cnt = rng.randint(16, tam_tot)
        dados = bytearray(rng.randbytes(tam_cnt))
        dados[-1] = rng.randint(1, 255)  # Garante sem zero final
        partes_img.append(struct.pack("<IIII", endereco_atual, i, tam_tot, tam_cnt))
        partes_img.append(bytes(dados))
        blocos_ativos.append(i)
        endereco_atual += tam_tot

    # Espaco extra suficiente para acomodar insercoes e forcar buscas Best Fit + DEFRAGs
    tamanho_mem = endereco_atual + num_inserts * 400 + 65536
    arq_img = pasta / "image.eachunk"
    with arq_img.open("wb") as f:
        f.write(struct.pack("<I", tamanho_mem))
        for p in partes_img:
            f.write(p)

    # Cria alguns arquivos de modelo de INSERT variados
    nomes_dumps = []
    for d in range(1, 9):
        tam_tot = rng.randint(128, 600)
        tam_cnt = rng.randint(32, tam_tot)
        dados = bytearray(rng.randbytes(tam_cnt))
        dados[-1] = rng.randint(1, 255)
        nome = f"DumpBench{d}.bin"
        (pasta / nome).write_bytes(struct.pack("<II", tam_tot, tam_cnt) + bytes(dados))
        nomes_dumps.append(nome)

    # Monta sequencia de comandos misturando INSERT, REMOVE, INPUT em lotes e DEFRAG
    comandos: List[str] = []
    ids_livres: List[int] = []
    prox_id_novo = num_blocos_iniciais + 1
    intervalo_defrag = max(1, num_inserts // max(1, num_defrags))

    for passo in range(num_inserts):
        if passo > 0 and rng.random() < 0.25 and len(blocos_ativos) > 100:
            idx_rem = rng.randrange(len(blocos_ativos))
            id_rem = blocos_ativos.pop(idx_rem)
            ids_livres.append(id_rem)
            ids_livres.sort()
            comandos.append(f"REMOVE {id_rem}")

        comandos.append(f"INSERT {rng.choice(nomes_dumps)}")
        if ids_livres:
            novo_id = ids_livres.pop(0)
        else:
            novo_id = prox_id_novo
            prox_id_novo += 1
        blocos_ativos.append(novo_id)

        if passo % 25 == 0 and num_inputs > 0:
            lote = min(50, num_inputs)
            num_inputs -= lote
            for _ in range(lote):
                alvo = rng.choice(blocos_ativos)
                comandos.append(f"INPUT {alvo} 0x4 BenchmarkPayloadDados")

        if num_defrags > 0 and (passo + 1) % intervalo_defrag == 0:
            comandos.append("DEFRAG")
            num_defrags -= 1

    while num_inputs > 0:
        alvo = rng.choice(blocos_ativos)
        comandos.append(f"INPUT {alvo} 0x2 FinalBatchUpdate")
        num_inputs -= 1

    arq_cmd = pasta / "comandos.txt"
    arq_cmd.write_text("\n".join(comandos) + "\n", encoding="utf-8")
    return arq_cmd, arq_img


def detectar_outliers_iqr(amostras: List[float]) -> List[float]:
    if len(amostras) < 4:
        return []
    ordenadas = sorted(amostras)
    q1 = statistics.quantiles(ordenadas, n=4)[0]
    q3 = statistics.quantiles(ordenadas, n=4)[2]
    iqr = q3 - q1
    lim_inf = q1 - 1.5 * iqr
    lim_sup = q3 + 1.5 * iqr
    return [x for x in amostras if x < lim_inf or x > lim_sup]


def medir_configuracao(
    binario: Path, arq_cmd: Path, arq_img: Path, arq_saida: Path, threads: int, repeticoes: int
) -> List[float]:
    # Aquecimento (warm-up) de cache de disco
    subprocess.run(
        [str(binario), str(arq_cmd), str(arq_img), str(arq_saida), str(threads)],
        check=True,
    )

    tempos: List[float] = []
    for _ in range(repeticoes):
        t0 = time.perf_counter()
        subprocess.run(
            [str(binario), str(arq_cmd), str(arq_img), str(arq_saida), str(threads)],
            check=True,
        )
        t1 = time.perf_counter()
        tempos.append(t1 - t0)
        arq_saida.unlink(missing_ok=True)
    return tempos


def main() -> None:
    parser = argparse.ArgumentParser(description="Benchmark estatistico do EACHunks")
    parser.add_argument("--binary", type=Path, default=Path("./eachunks17071082"))
    parser.add_argument("--runs", type=int, default=15, help="Repeticoes por par (carga, threads)")
    args = parser.parse_args()

    raiz = Path(__file__).resolve().parent.parent
    binario = args.binary.resolve()
    pasta_res = raiz / "resultados_benchmark"
    pasta_res.mkdir(parents=True, exist_ok=True)

    print("[1/3] Gerando cargas de teste ('pequena' ~ dezenas/centenas de ms; 'grande' ~ segundos)...")
    cargas = {
        "pequena": gerar_carga(
            pasta_res / "carga_pequena",
            semente=42,
            num_blocos_iniciais=6000,
            num_inserts=2500,
            num_inputs=2000,
            num_defrags=10,
        ),
        "grande": gerar_carga(
            pasta_res / "carga_grande",
            semente=101,
            num_blocos_iniciais=45000,
            num_inserts=16000,
            num_inputs=15000,
            num_defrags=40,
        ),
    }

    threads_lista = [1, 2, 4, 8, 0]
    t_crit = obter_t_critico(args.runs)
    linhas_csv = []
    linhas_md = [
        "# Resultados do Benchmark — EACHunks\n",
        f"- Repeticoes por ponto (`n`): **{args.runs}** (apos 1 execucao de warm-up)\n",
        f"- Nivel de confianca: **95%** ($t_{{crit}} = {t_crit:.3f}$)\n\n",
        "| Carga | Threads | Media (s) | Desvio Padrao (s) | IC 95% (+/- s) | Speedup vs 1T | Outliers (IQR) |",
        "| :--- | :---: | :---: | :---: | :---: | :---: | :---: |",
    ]

    print(f"[2/3] Executando medicoes ({args.runs} repeticoes por configuracao)...")
    for nome_carga, (arq_cmd, arq_img) in cargas.items():
        arq_saida = pasta_res / f"saida_{nome_carga}.tmp.eachunk"
        media_1t = None
        for nt in threads_lista:
            tempos = medir_configuracao(binario, arq_cmd, arq_img, arq_saida, nt, args.runs)
            media = statistics.mean(tempos)
            desvio = statistics.stdev(tempos) if len(tempos) > 1 else 0.0
            margem_ic = t_crit * (desvio / math.sqrt(len(tempos)))
            outliers = detectar_outliers_iqr(tempos)

            if nt == 1:
                media_1t = media
            speedup = (media_1t / media) if (media_1t and media > 0) else 1.0

            rotulo_nt = f"{nt} (auto)" if nt == 0 else str(nt)
            print(
                f"  Carga={nome_carga:<8} | Threads={rotulo_nt:<8} | "
                f"Media={media:.4f}s +/- {margem_ic:.4f}s | Speedup={speedup:.2f}x | Outliers={len(outliers)}"
            )

            linhas_md.append(
                f"| {nome_carga} | {rotulo_nt} | {media:.4f} | {desvio:.4f} | "
                f"{margem_ic:.4f} | {speedup:.2f}x | {len(outliers)} |"
            )
            linhas_csv.append(
                {
                    "carga": nome_carga,
                    "threads": nt,
                    "media_s": f"{media:.6f}",
                    "desvio_padrao_s": f"{desvio:.6f}",
                    "ic95_margem_s": f"{margem_ic:.6f}",
                    "speedup": f"{speedup:.4f}",
                    "num_outliers": len(outliers),
                    "amostras_s": ";".join(f"{x:.6f}" for x in tempos),
                }
            )

    arq_csv = pasta_res / "dados.csv"
    with arq_csv.open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=list(linhas_csv[0].keys()))
        writer.writeheader()
        writer.writerows(linhas_csv)

    arq_md = pasta_res / "resumo.md"
    arq_md.write_text("\n".join(linhas_md) + "\n", encoding="utf-8")
    print(f"\n[3/3] Concluido! Resultados salvos em:\n  - {arq_md}\n  - {arq_csv}")


if __name__ == "__main__":
    main()
