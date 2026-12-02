#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <unistd.h>

/* ========================================================================== *
 * Utilitarios de leitura/escrita little-endian e manipulacao de bytes        *
 * ========================================================================== */

static inline uint32_t ler_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void escrever_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static inline uint32_t aparar_zeros_finais(const uint8_t *dados, uint32_t tam) {
    while (tam > 0 && dados[tam - 1] == 0) {
        tam--;
    }
    return tam;
}

static bool ler_tudo_fd(int fd, uint8_t *destino, size_t tamanho) {
    size_t lidos = 0;
    while (lidos < tamanho) {
        ssize_t r = read(fd, destino + lidos, tamanho - lidos);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (r == 0) {
            return false;
        }
        lidos += (size_t)r;
    }
    return true;
}

static bool escrever_tudo_fd(int fd, const uint8_t *origem, size_t tamanho) {
    size_t escritos = 0;
    while (escritos < tamanho) {
        ssize_t w = write(fd, origem + escritos, tamanho - escritos);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        escritos += (size_t)w;
    }
    return true;
}

/* ========================================================================== *
 * Buffer de arquivo de entrada (mmap com fallback para leitura em heap)      *
 * ========================================================================== */

typedef struct {
    uint8_t *dados;
    size_t tamanho;
    bool via_mmap;
} BufferArquivo;

static bool carregar_arquivo(const char *caminho, bool tentar_mmap, BufferArquivo *out) {
    memset(out, 0, sizeof(*out));

    int fd = open(caminho, O_RDONLY);
    if (fd < 0) {
        return false;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return false;
    }

    size_t tam = (size_t)st.st_size;
    out->tamanho = tam;

    if (tam == 0) {
        close(fd);
        return true;
    }

    if (tentar_mmap) {
        void *ptr = mmap(NULL, tam, PROT_READ, MAP_PRIVATE, fd, 0);
        if (ptr != MAP_FAILED) {
            close(fd);
            out->dados = (uint8_t *)ptr;
            out->via_mmap = true;
            return true;
        }
    }

    uint8_t *buf = (uint8_t *)malloc(tam);
    if (buf == NULL) {
        close(fd);
        return false;
    }

    if (!ler_tudo_fd(fd, buf, tam)) {
        free(buf);
        close(fd);
        return false;
    }

    close(fd);
    out->dados = buf;
    out->via_mmap = false;
    return true;
}

static void liberar_arquivo(BufferArquivo *arq) {
    if (arq->dados != NULL) {
        if (arq->via_mmap) {
            munmap(arq->dados, arq->tamanho);
        } else {
            free(arq->dados);
        }
    }
    memset(arq, 0, sizeof(*arq));
}

/* ========================================================================== *
 * Tabela Hash (ID -> Slot) com enderecamento aberto e remocao sem tombstones *
 * ========================================================================== */

typedef struct {
    uint32_t id;
    uint32_t slot;
    bool ocupado;
} EntradaHash;

typedef struct {
    EntradaHash *itens;
    size_t capacidade;
    size_t quantidade;
} TabelaId;

static inline uint32_t hash_u32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x85ebca6bU;
    x ^= x >> 13;
    x *= 0xc2b2ae35U;
    x ^= x >> 16;
    return x;
}

static bool tabela_id_iniciar(TabelaId *t, size_t cap_inicial) {
    size_t cap = 1024;
    while (cap < cap_inicial * 2) {
        cap <<= 1;
    }
    t->itens = (EntradaHash *)calloc(cap, sizeof(EntradaHash));
    if (t->itens == NULL) {
        return false;
    }
    t->capacidade = cap;
    t->quantidade = 0;
    return true;
}

static void tabela_id_destruir(TabelaId *t) {
    free(t->itens);
    memset(t, 0, sizeof(*t));
}

static bool tabela_id_expandir(TabelaId *t, size_t nova_cap) {
    EntradaHash *novos = (EntradaHash *)calloc(nova_cap, sizeof(EntradaHash));
    if (novos == NULL) {
        return false;
    }

    size_t mascara = nova_cap - 1;
    for (size_t i = 0; i < t->capacidade; i++) {
        if (t->itens[i].ocupado) {
            size_t pos = (size_t)hash_u32(t->itens[i].id) & mascara;
            while (novos[pos].ocupado) {
                pos = (pos + 1) & mascara;
            }
            novos[pos] = t->itens[i];
        }
    }

    free(t->itens);
    t->itens = novos;
    t->capacidade = nova_cap;
    return true;
}

static bool tabela_id_inserir(TabelaId *t, uint32_t id, uint32_t slot) {
    if ((t->quantidade + 1) * 2 >= t->capacidade) {
        if (!tabela_id_expandir(t, t->capacidade * 2)) {
            return false;
        }
    }

    size_t mascara = t->capacidade - 1;
    size_t pos = (size_t)hash_u32(id) & mascara;
    while (t->itens[pos].ocupado) {
        if (t->itens[pos].id == id) {
            t->itens[pos].slot = slot;
            return true;
        }
        pos = (pos + 1) & mascara;
    }

    t->itens[pos].id = id;
    t->itens[pos].slot = slot;
    t->itens[pos].ocupado = true;
    t->quantidade++;
    return true;
}

static bool tabela_id_buscar(const TabelaId *t, uint32_t id, uint32_t *slot_out) {
    if (t->capacidade == 0) {
        return false;
    }
    size_t mascara = t->capacidade - 1;
    size_t pos = (size_t)hash_u32(id) & mascara;
    while (t->itens[pos].ocupado) {
        if (t->itens[pos].id == id) {
            if (slot_out != NULL) {
                *slot_out = t->itens[pos].slot;
            }
            return true;
        }
        pos = (pos + 1) & mascara;
    }
    return false;
}

static bool tabela_id_remover(TabelaId *t, uint32_t id, uint32_t *slot_removido) {
    if (t->capacidade == 0) {
        return false;
    }
    size_t mascara = t->capacidade - 1;
    size_t pos = (size_t)hash_u32(id) & mascara;
    while (t->itens[pos].ocupado) {
        if (t->itens[pos].id == id) {
            if (slot_removido != NULL) {
                *slot_removido = t->itens[pos].slot;
            }

            /* Remocao por deslocamento reverso (Algoritmo R de Knuth) */
            size_t i = pos;
            size_t j = i;
            for (;;) {
                j = (j + 1) & mascara;
                if (!t->itens[j].ocupado) {
                    break;
                }
                size_t k = (size_t)hash_u32(t->itens[j].id) & mascara;
                bool fora_ciclo = (j > i) ? (k <= i || k > j) : (k <= i && k > j);
                if (fora_ciclo) {
                    t->itens[i] = t->itens[j];
                    i = j;
                }
            }
            t->itens[i].ocupado = false;
            t->quantidade--;
            return true;
        }
        pos = (pos + 1) & mascara;
    }
    return false;
}

/* ========================================================================== *
 * Gerenciador de menor ID positivo livre via Bitmap de 64 bits               *
 * ========================================================================== */

#define LIMITE_DIRETO_ID (16U * 1024U * 1024U)

typedef struct {
    uint64_t *palavras;
    size_t num_palavras;
    size_t primeira_livre;
} MapaIds;

static bool mapa_ids_iniciar(MapaIds *m, size_t max_id_inicial) {
    size_t palavras = (max_id_inicial / 64) + 4;
    if (palavras < 16) {
        palavras = 16;
    }
    m->palavras = (uint64_t *)calloc(palavras, sizeof(uint64_t));
    if (m->palavras == NULL) {
        return false;
    }
    /* ID 0 permanece reservado; IDs novos iniciam em 1 */
    m->palavras[0] = 1ULL;
    m->num_palavras = palavras;
    m->primeira_livre = 0;
    return true;
}

static void mapa_ids_destruir(MapaIds *m) {
    free(m->palavras);
    memset(m, 0, sizeof(*m));
}

static bool mapa_ids_garantir_bit(MapaIds *m, size_t id) {
    size_t necessaria = (id / 64) + 2;
    if (necessaria <= m->num_palavras) {
        return true;
    }
    size_t nova = m->num_palavras * 2;
    while (nova < necessaria) {
        nova *= 2;
    }
    uint64_t *p = (uint64_t *)realloc(m->palavras, nova * sizeof(uint64_t));
    if (p == NULL) {
        return false;
    }
    memset(p + m->num_palavras, 0, (nova - m->num_palavras) * sizeof(uint64_t));
    m->palavras = p;
    m->num_palavras = nova;
    return true;
}

static bool mapa_ids_marcar(MapaIds *m, uint32_t id) {
    if (id == 0 || id > LIMITE_DIRETO_ID) {
        return true;
    }
    if (!mapa_ids_garantir_bit(m, (size_t)id)) {
        return false;
    }
    size_t w = (size_t)id / 64;
    uint64_t bit = 1ULL << (id % 64);
    m->palavras[w] |= bit;
    return true;
}

static void mapa_ids_liberar(MapaIds *m, uint32_t id) {
    if (id == 0) {
        return;
    }
    size_t w = (size_t)id / 64;
    if (w < m->num_palavras) {
        m->palavras[w] &= ~(1ULL << (id % 64));
        if (w < m->primeira_livre) {
            m->primeira_livre = w;
        }
    }
}

static uint32_t mapa_ids_alocar(MapaIds *m, const TabelaId *tabela) {
    for (;;) {
        size_t w = m->primeira_livre;
        while (w < m->num_palavras && m->palavras[w] == UINT64_MAX) {
            w++;
        }
        if (w == m->num_palavras) {
            if (!mapa_ids_garantir_bit(m, m->num_palavras * 64)) {
                return 0;
            }
        }
        m->primeira_livre = w;
        unsigned int bit = (unsigned int)__builtin_ctzll(~m->palavras[w]);
        uint32_t candidato = (uint32_t)(w * 64 + (size_t)bit);
        m->palavras[w] |= (1ULL << bit);

        /* Caso raro de ID acima de LIMITE_DIRETO_ID vindo da imagem inicial */
        if (candidato <= LIMITE_DIRETO_ID || !tabela_id_buscar(tabela, candidato, NULL)) {
            return candidato;
        }
    }
}

/* ========================================================================== *
 * Estruturas dos blocos de memoria e comandos                                *
 * ========================================================================== */

typedef struct {
    uint32_t endereco;
    uint32_t id;
    uint32_t tamanho_total;
    uint32_t tamanho_conteudo;
    uint32_t capacidade;
    bool ativo;
    bool possui_buffer; /* Copy-on-write: false aponta p/ mmap ou cache INSERT */
    uint8_t *dados;
} BlocoSlot;

typedef struct {
    uint32_t endereco;
    uint32_t tamanho_total;
    uint32_t slot;
} EntradaOrdem;

typedef struct {
    size_t offset_arquivo;
    uint32_t endereco;
    uint32_t id;
    uint32_t tamanho_total;
    uint32_t tamanho_conteudo;
} IndiceBlocoBruto;

typedef struct {
    char *caminho;
    BufferArquivo buffer;
    uint32_t tamanho_total;
    uint32_t tamanho_conteudo;
    const uint8_t *dados;
    bool valido;
} ModeloInsert;

typedef enum {
    CMD_INSERT = 0,
    CMD_REMOVE,
    CMD_DEFRAG,
    CMD_INPUT
} TipoComando;

typedef struct {
    TipoComando tipo;
    uint32_t id;
    uint32_t offset;
    uint32_t tamanho;
    uint32_t indice_modelo;
    const uint8_t *dados;
} Comando;

/* ========================================================================== *
 * Sincronizacao: Barreira interna reutilizavel e Pool de Threads             *
 * ========================================================================== */

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int total;
    int chegaram;
    uint64_t fase;
} Barreira;

static bool barreira_iniciar(Barreira *b, int total) {
    if (pthread_mutex_init(&b->mutex, NULL) != 0) {
        return false;
    }
    if (pthread_cond_init(&b->cond, NULL) != 0) {
        pthread_mutex_destroy(&b->mutex);
        return false;
    }
    b->total = total;
    b->chegaram = 0;
    b->fase = 0;
    return true;
}

static void barreira_destruir(Barreira *b) {
    pthread_cond_destroy(&b->cond);
    pthread_mutex_destroy(&b->mutex);
}

static void barreira_sincronizar(Barreira *b, void (*acao_serial)(void *), void *arg) {
    pthread_mutex_lock(&b->mutex);
    uint64_t minha_fase = b->fase;
    b->chegaram++;
    if (b->chegaram == b->total) {
        if (acao_serial != NULL) {
            acao_serial(arg);
        }
        b->chegaram = 0;
        b->fase++;
        pthread_cond_broadcast(&b->cond);
        pthread_mutex_unlock(&b->mutex);
        return;
    }
    while (b->fase == minha_fase) {
        pthread_cond_wait(&b->cond, &b->mutex);
    }
    pthread_mutex_unlock(&b->mutex);
}

typedef enum {
    TAREFA_NENHUMA = 0,
    TAREFA_CARREGAR_IMAGEM,
    TAREFA_PRECARREGAR_INSERTS,
    TAREFA_BEST_FIT,
    TAREFA_DEFRAG,
    TAREFA_LOTE_INPUT,
    TAREFA_PREPARAR_SAIDA,
    TAREFA_SERIALIZAR_SAIDA,
    TAREFA_ENCERRAR
} TipoTarefa;

typedef struct {
    bool encontrou;
    uint32_t tamanho_lacuna;
    uint32_t endereco;
    size_t posicao_insercao;
} ResultadoBestFit;

typedef struct ContextoExecucao ContextoExecucao;

typedef struct {
    ContextoExecucao *ctx;
    int tid;
} ArgWorker;

struct ContextoExecucao {
    /* Configuracao de threads e sincronizacao */
    int num_threads;
    int threads_criadas;
    bool sync_iniciado;
    pthread_t *threads;
    ArgWorker *args_workers;

    pthread_mutex_t mutex_pool;
    pthread_cond_t cond_inicio;
    pthread_cond_t cond_fim;
    uint64_t geracao;
    int concluidas;
    TipoTarefa tarefa_atual;
    Barreira barreira_interna;

    /* Arquivos e diretorio base de comandos */
    BufferArquivo arq_imagem;
    BufferArquivo arq_comandos;
    char *dir_comandos;

    /* Estado da memoria fisica simulada */
    uint32_t tamanho_mem;
    uint64_t espaco_usado;

    BlocoSlot *slots;
    size_t num_slots;
    size_t cap_slots;

    uint32_t *slots_livres;
    size_t topo_livres;
    size_t cap_livres;

    EntradaOrdem *ordem;
    size_t num_blocos;
    size_t cap_ordem;

    TabelaId tabela_id;
    MapaIds mapa_ids;

    /* Dados auxiliares para tarefas paralelas */
    IndiceBlocoBruto *indices_brutos;
    size_t num_brutos;
    uint64_t *soma_usado_local;

    ModeloInsert *modelos;
    size_t num_modelos;
    size_t cap_modelos;

    Comando *comandos;
    size_t num_comandos;
    size_t cap_comandos;

    /* Parametros/resultados de TAREFA_BEST_FIT */
    uint32_t req_tamanho_insert;
    ResultadoBestFit *resultados_bf;

    /* Parametros/resultados de TAREFA_DEFRAG */
    uint64_t *soma_defrag_local;
    uint32_t *prefixo_defrag;

    /* Parametros de TAREFA_LOTE_INPUT */
    size_t lote_input_ini;
    size_t lote_input_fim;
    bool erro_alocacao_worker;

    /* Parametros/resultados de TAREFA_SERIALIZAR_SAIDA */
    size_t *bytes_saida_local;
    size_t *offset_saida_prefixo;
    size_t tamanho_total_saida;
    uint8_t *buffer_saida;
};

/* ========================================================================== *
 * Particionamento balanceado de intervalos entre T threads                   *
 * ========================================================================== */

static inline void calcular_fatia(size_t total, int num_threads, int tid,
                                  size_t *ini, size_t *fim) {
    size_t base = total / (size_t)num_threads;
    size_t resto = total % (size_t)num_threads;
    size_t t = (size_t)tid;
    if (t < resto) {
        *ini = t * (base + 1);
        *fim = *ini + base + 1;
    } else {
        *ini = resto * (base + 1) + (t - resto) * base;
        *fim = *ini + base;
    }
}

/* ========================================================================== *
 * Implementacao das tarefas paralelas executadas pelas threads trabalhadoras *
 * ========================================================================== */

static void worker_carregar_imagem(ContextoExecucao *ctx, int tid) {
    size_t ini = 0;
    size_t fim = 0;
    calcular_fatia(ctx->num_brutos, ctx->num_threads, tid, &ini, &fim);

    uint64_t soma = 0;
    const uint8_t *base = ctx->arq_imagem.dados;

    for (size_t i = ini; i < fim; i++) {
        const IndiceBlocoBruto *bruto = &ctx->indices_brutos[i];
        const uint8_t *conteudo = base + bruto->offset_arquivo;
        uint32_t tam_util = aparar_zeros_finais(conteudo, bruto->tamanho_conteudo);

        BlocoSlot *s = &ctx->slots[i];
        s->endereco = bruto->endereco;
        s->id = bruto->id;
        s->tamanho_total = bruto->tamanho_total;
        s->tamanho_conteudo = tam_util;
        s->capacidade = 0;
        s->ativo = true;
        s->possui_buffer = false;
        s->dados = (tam_util > 0) ? (uint8_t *)(uintptr_t)conteudo : NULL;

        ctx->ordem[i].endereco = bruto->endereco;
        ctx->ordem[i].tamanho_total = bruto->tamanho_total;
        ctx->ordem[i].slot = (uint32_t)i;

        soma += (uint64_t)bruto->tamanho_total;
    }

    ctx->soma_usado_local[tid] = soma;
}

static bool abrir_com_fallback_dir(const ContextoExecucao *ctx, const char *nome,
                                   BufferArquivo *out) {
    if (carregar_arquivo(nome, false, out)) {
        return true;
    }
    if (nome[0] != '/' && ctx->dir_comandos != NULL) {
        size_t tam_dir = strlen(ctx->dir_comandos);
        size_t tam_nome = strlen(nome);
        char *combinado = (char *)malloc(tam_dir + 1 + tam_nome + 1);
        if (combinado == NULL) {
            return false;
        }
        memcpy(combinado, ctx->dir_comandos, tam_dir);
        combinado[tam_dir] = '/';
        memcpy(combinado + tam_dir + 1, nome, tam_nome + 1);

        bool ok = carregar_arquivo(combinado, false, out);
        free(combinado);
        return ok;
    }
    return false;
}

static void worker_precarregar_inserts(ContextoExecucao *ctx, int tid) {
    size_t ini = 0;
    size_t fim = 0;
    calcular_fatia(ctx->num_modelos, ctx->num_threads, tid, &ini, &fim);

    for (size_t i = ini; i < fim; i++) {
        ModeloInsert *m = &ctx->modelos[i];
        m->valido = false;

        if (!abrir_com_fallback_dir(ctx, m->caminho, &m->buffer)) {
            continue;
        }
        if (m->buffer.tamanho < 8) {
            liberar_arquivo(&m->buffer);
            continue;
        }

        uint32_t tam_total = ler_u32_le(m->buffer.dados);
        uint32_t tam_cont = ler_u32_le(m->buffer.dados + 4);

        if (tam_cont > tam_total || (size_t)tam_cont + 8 > m->buffer.tamanho) {
            liberar_arquivo(&m->buffer);
            continue;
        }

        const uint8_t *ptr_dados = m->buffer.dados + 8;
        uint32_t tam_util = aparar_zeros_finais(ptr_dados, tam_cont);

        m->tamanho_total = tam_total;
        m->tamanho_conteudo = tam_util;
        m->dados = (tam_util > 0) ? ptr_dados : NULL;
        m->valido = true;
    }
}

static void worker_best_fit(ContextoExecucao *ctx, int tid) {
    size_t total_lacunas = ctx->num_blocos + 1;
    size_t ini = 0;
    size_t fim = 0;
    calcular_fatia(total_lacunas, ctx->num_threads, tid, &ini, &fim);

    ResultadoBestFit local = {false, UINT32_MAX, UINT32_MAX, 0};
    uint32_t req = ctx->req_tamanho_insert;
    size_t n = ctx->num_blocos;
    const EntradaOrdem *ord = ctx->ordem;
    uint32_t tam_mem = ctx->tamanho_mem;

    for (size_t g = ini; g < fim; g++) {
        uint32_t inicio_lacuna = (g == 0) ? 0U : (ord[g - 1].endereco + ord[g - 1].tamanho_total);
        uint32_t fim_lacuna = (g == n) ? tam_mem : ord[g].endereco;
        uint32_t tam_lacuna = fim_lacuna - inicio_lacuna;

        if (tam_lacuna >= req) {
            if (!local.encontrou ||
                tam_lacuna < local.tamanho_lacuna ||
                (tam_lacuna == local.tamanho_lacuna && inicio_lacuna < local.endereco)) {
                local.encontrou = true;
                local.tamanho_lacuna = tam_lacuna;
                local.endereco = inicio_lacuna;
                local.posicao_insercao = g;

                /* Como g cresce em ordem de endereco, encaixe exato ja e otimo na fatia */
                if (tam_lacuna == req) {
                    break;
                }
            }
        }
    }

    ctx->resultados_bf[tid] = local;
}

static void calcular_prefixos_defrag(void *arg) {
    ContextoExecucao *ctx = (ContextoExecucao *)arg;
    uint64_t acum = 0;
    for (int t = 0; t < ctx->num_threads; t++) {
        ctx->prefixo_defrag[t] = (uint32_t)acum;
        acum += ctx->soma_defrag_local[t];
    }
}

static void worker_defrag(ContextoExecucao *ctx, int tid) {
    size_t ini = 0;
    size_t fim = 0;
    calcular_fatia(ctx->num_blocos, ctx->num_threads, tid, &ini, &fim);

    /* Fase 1: soma paralela dos tamanhos de cada particao */
    uint64_t soma = 0;
    EntradaOrdem *ord = ctx->ordem;
    for (size_t i = ini; i < fim; i++) {
        soma += (uint64_t)ord[i].tamanho_total;
    }
    ctx->soma_defrag_local[tid] = soma;

    /* Barreira com calculo dos prefixos antes de liberar a Fase 2 */
    barreira_sincronizar(&ctx->barreira_interna, calcular_prefixos_defrag, ctx);

    /* Fase 2: atualizacao paralela dos enderecos compactados no inicio da memoria */
    uint32_t end_atual = ctx->prefixo_defrag[tid];
    BlocoSlot *slots = ctx->slots;
    for (size_t i = ini; i < fim; i++) {
        ord[i].endereco = end_atual;
        slots[ord[i].slot].endereco = end_atual;
        end_atual += ord[i].tamanho_total;
    }
}

static bool aplicar_escrita_slot(BlocoSlot *s, uint32_t offset,
                                 const uint8_t *escrita, uint32_t tam_escrita) {
    if (offset >= s->tamanho_total || tam_escrita == 0) {
        return true;
    }
    if (tam_escrita > s->tamanho_total - offset) {
        tam_escrita = s->tamanho_total - offset;
    }

    uint32_t fim_escrita = offset + tam_escrita;
    uint32_t novo_tam = (fim_escrita > s->tamanho_conteudo) ? fim_escrita : s->tamanho_conteudo;

    if (!s->possui_buffer || s->capacidade < novo_tam) {
        uint32_t nova_cap = (s->capacidade > 0) ? s->capacidade : 64U;
        while (nova_cap < novo_tam) {
            if (nova_cap > s->tamanho_total / 2) {
                nova_cap = s->tamanho_total;
                break;
            }
            nova_cap *= 2;
        }
        if (nova_cap < novo_tam) {
            nova_cap = novo_tam;
        }

        uint8_t *novo_buf = NULL;
        if (s->possui_buffer) {
            novo_buf = (uint8_t *)realloc(s->dados, nova_cap);
            if (novo_buf == NULL) {
                return false;
            }
        } else {
            novo_buf = (uint8_t *)malloc(nova_cap);
            if (novo_buf == NULL) {
                return false;
            }
            if (s->tamanho_conteudo > 0 && s->dados != NULL) {
                memcpy(novo_buf, s->dados, s->tamanho_conteudo);
            }
            s->possui_buffer = true;
        }
        s->dados = novo_buf;
        s->capacidade = nova_cap;
    }

    if (offset > s->tamanho_conteudo) {
        memset(s->dados + s->tamanho_conteudo, 0, offset - s->tamanho_conteudo);
    }

    memcpy(s->dados + offset, escrita, tam_escrita);
    s->tamanho_conteudo = aparar_zeros_finais(s->dados, novo_tam);
    return true;
}

static void worker_lote_input(ContextoExecucao *ctx, int tid) {
    uint32_t nthreads = (uint32_t)ctx->num_threads;
    uint32_t meu_tid = (uint32_t)tid;

    /*
     * Particionamento por (id % num_threads):
     * - Escritas para o mesmo bloco caem sempre na mesma thread, preservando a
     *   ordem cronologica exata dos comandos.
     * - Escritas para blocos distintos executam em paralelo sem lock por bloco.
     */
    for (size_t i = ctx->lote_input_ini; i < ctx->lote_input_fim; i++) {
        const Comando *cmd = &ctx->comandos[i];
        if ((cmd->id % nthreads) != meu_tid) {
            continue;
        }
        uint32_t slot = 0;
        if (!tabela_id_buscar(&ctx->tabela_id, cmd->id, &slot)) {
            continue;
        }
        if (!aplicar_escrita_slot(&ctx->slots[slot], cmd->offset, cmd->dados, cmd->tamanho)) {
            ctx->erro_alocacao_worker = true;
            return;
        }
    }
}

static void worker_preparar_saida(ContextoExecucao *ctx, int tid) {
    size_t ini = 0;
    size_t fim = 0;
    calcular_fatia(ctx->num_blocos, ctx->num_threads, tid, &ini, &fim);

    size_t bytes_fatia = 0;
    const EntradaOrdem *ord = ctx->ordem;
    const BlocoSlot *slots = ctx->slots;

    for (size_t i = ini; i < fim; i++) {
        const BlocoSlot *s = &slots[ord[i].slot];
        uint32_t tam_util = aparar_zeros_finais(s->dados, s->tamanho_conteudo);
        bytes_fatia += 16U + (size_t)tam_util;
    }
    ctx->bytes_saida_local[tid] = bytes_fatia;
}

static void worker_serializar_saida(ContextoExecucao *ctx, int tid) {
    size_t ini = 0;
    size_t fim = 0;
    calcular_fatia(ctx->num_blocos, ctx->num_threads, tid, &ini, &fim);

    uint8_t *cursor = ctx->buffer_saida + ctx->offset_saida_prefixo[tid];
    const EntradaOrdem *ord = ctx->ordem;
    const BlocoSlot *slots = ctx->slots;

    for (size_t i = ini; i < fim; i++) {
        const BlocoSlot *s = &slots[ord[i].slot];
        uint32_t tam_util = aparar_zeros_finais(s->dados, s->tamanho_conteudo);

        escrever_u32_le(cursor + 0, s->endereco);
        escrever_u32_le(cursor + 4, s->id);
        escrever_u32_le(cursor + 8, s->tamanho_total);
        escrever_u32_le(cursor + 12, tam_util);
        cursor += 16;

        if (tam_util > 0 && s->dados != NULL) {
            memcpy(cursor, s->dados, tam_util);
            cursor += tam_util;
        }
    }
}

static void *rotina_worker(void *arg) {
    ArgWorker *aw = (ArgWorker *)arg;
    ContextoExecucao *ctx = aw->ctx;
    int tid = aw->tid;
    uint64_t minha_geracao = 0;

    for (;;) {
        pthread_mutex_lock(&ctx->mutex_pool);
        while (ctx->geracao == minha_geracao) {
            pthread_cond_wait(&ctx->cond_inicio, &ctx->mutex_pool);
        }
        minha_geracao = ctx->geracao;
        TipoTarefa tarefa = ctx->tarefa_atual;
        pthread_mutex_unlock(&ctx->mutex_pool);

        if (tarefa == TAREFA_ENCERRAR) {
            break;
        }

        switch (tarefa) {
            case TAREFA_CARREGAR_IMAGEM:
                worker_carregar_imagem(ctx, tid);
                break;
            case TAREFA_PRECARREGAR_INSERTS:
                worker_precarregar_inserts(ctx, tid);
                break;
            case TAREFA_BEST_FIT:
                worker_best_fit(ctx, tid);
                break;
            case TAREFA_DEFRAG:
                worker_defrag(ctx, tid);
                break;
            case TAREFA_LOTE_INPUT:
                worker_lote_input(ctx, tid);
                break;
            case TAREFA_PREPARAR_SAIDA:
                worker_preparar_saida(ctx, tid);
                break;
            case TAREFA_SERIALIZAR_SAIDA:
                worker_serializar_saida(ctx, tid);
                break;
            default:
                break;
        }

        pthread_mutex_lock(&ctx->mutex_pool);
        ctx->concluidas++;
        if (ctx->concluidas == ctx->num_threads) {
            pthread_cond_signal(&ctx->cond_fim);
        }
        pthread_mutex_unlock(&ctx->mutex_pool);
    }

    return NULL;
}

/* ========================================================================== *
 * Coordenacao do Pool de Threads (executada exclusivamente pela thread main) *
 * ========================================================================== */

static bool pool_iniciar(ContextoExecucao *ctx, int num_threads) {
    ctx->num_threads = num_threads;
    ctx->threads_criadas = 0;
    ctx->sync_iniciado = false;
    ctx->geracao = 0;
    ctx->concluidas = 0;
    ctx->tarefa_atual = TAREFA_NENHUMA;

    if (pthread_mutex_init(&ctx->mutex_pool, NULL) != 0) {
        return false;
    }
    if (pthread_cond_init(&ctx->cond_inicio, NULL) != 0) {
        pthread_mutex_destroy(&ctx->mutex_pool);
        return false;
    }
    if (pthread_cond_init(&ctx->cond_fim, NULL) != 0) {
        pthread_cond_destroy(&ctx->cond_inicio);
        pthread_mutex_destroy(&ctx->mutex_pool);
        return false;
    }
    if (!barreira_iniciar(&ctx->barreira_interna, num_threads)) {
        pthread_cond_destroy(&ctx->cond_fim);
        pthread_cond_destroy(&ctx->cond_inicio);
        pthread_mutex_destroy(&ctx->mutex_pool);
        return false;
    }
    ctx->sync_iniciado = true;

    ctx->threads = (pthread_t *)calloc((size_t)num_threads, sizeof(pthread_t));
    ctx->args_workers = (ArgWorker *)calloc((size_t)num_threads, sizeof(ArgWorker));
    ctx->soma_usado_local = (uint64_t *)calloc((size_t)num_threads, sizeof(uint64_t));
    ctx->resultados_bf = (ResultadoBestFit *)calloc((size_t)num_threads, sizeof(ResultadoBestFit));
    ctx->soma_defrag_local = (uint64_t *)calloc((size_t)num_threads, sizeof(uint64_t));
    ctx->prefixo_defrag = (uint32_t *)calloc((size_t)num_threads, sizeof(uint32_t));
    ctx->bytes_saida_local = (size_t *)calloc((size_t)num_threads, sizeof(size_t));
    ctx->offset_saida_prefixo = (size_t *)calloc((size_t)num_threads, sizeof(size_t));

    if (!ctx->threads || !ctx->args_workers || !ctx->soma_usado_local ||
        !ctx->resultados_bf || !ctx->soma_defrag_local || !ctx->prefixo_defrag ||
        !ctx->bytes_saida_local || !ctx->offset_saida_prefixo) {
        return false;
    }

    for (int i = 0; i < num_threads; i++) {
        ctx->args_workers[i].ctx = ctx;
        ctx->args_workers[i].tid = i;
        if (pthread_create(&ctx->threads[i], NULL, rotina_worker, &ctx->args_workers[i]) != 0) {
            return false;
        }
        ctx->threads_criadas++;
    }

    return true;
}

static void pool_disparar(ContextoExecucao *ctx, TipoTarefa tarefa) {
    pthread_mutex_lock(&ctx->mutex_pool);
    ctx->tarefa_atual = tarefa;
    ctx->concluidas = 0;
    ctx->geracao++;
    pthread_cond_broadcast(&ctx->cond_inicio);
    while (ctx->concluidas < ctx->num_threads) {
        pthread_cond_wait(&ctx->cond_fim, &ctx->mutex_pool);
    }
    pthread_mutex_unlock(&ctx->mutex_pool);
}

static void pool_encerrar(ContextoExecucao *ctx) {
    if (ctx->sync_iniciado) {
        if (ctx->threads != NULL && ctx->threads_criadas > 0) {
            pthread_mutex_lock(&ctx->mutex_pool);
            ctx->tarefa_atual = TAREFA_ENCERRAR;
            ctx->geracao++;
            pthread_cond_broadcast(&ctx->cond_inicio);
            pthread_mutex_unlock(&ctx->mutex_pool);

            for (int i = 0; i < ctx->threads_criadas; i++) {
                pthread_join(ctx->threads[i], NULL);
            }
        }
        barreira_destruir(&ctx->barreira_interna);
        pthread_cond_destroy(&ctx->cond_fim);
        pthread_cond_destroy(&ctx->cond_inicio);
        pthread_mutex_destroy(&ctx->mutex_pool);
        ctx->sync_iniciado = false;
    }
    free(ctx->threads);
    ctx->threads = NULL;
}

/* ========================================================================== *
 * Operacoes de gerenciamento da imagem de memoria e parsing de comandos      *
 * ========================================================================== */

static bool indexar_e_carregar_imagem(ContextoExecucao *ctx) {
    const uint8_t *buf = ctx->arq_imagem.dados;
    size_t tam_arq = ctx->arq_imagem.tamanho;

    size_t cap_idx = 256;
    IndiceBlocoBruto *indices = (IndiceBlocoBruto *)malloc(cap_idx * sizeof(IndiceBlocoBruto));
    if (indices == NULL) {
        return false;
    }

    size_t qtd = 0;
    size_t pos = 4;
    uint32_t maior_id = 0;

    while (pos < tam_arq) {
        if (tam_arq - pos < 16) {
            free(indices);
            return false;
        }
        uint32_t endereco = ler_u32_le(buf + pos);
        uint32_t id = ler_u32_le(buf + pos + 4);
        uint32_t tam_tot = ler_u32_le(buf + pos + 8);
        uint32_t tam_cnt = ler_u32_le(buf + pos + 12);
        pos += 16;

        if (tam_cnt > tam_arq - pos) {
            free(indices);
            return false;
        }

        if (qtd == cap_idx) {
            cap_idx *= 2;
            IndiceBlocoBruto *novo = (IndiceBlocoBruto *)realloc(
                indices, cap_idx * sizeof(IndiceBlocoBruto));
            if (novo == NULL) {
                free(indices);
                return false;
            }
            indices = novo;
        }

        indices[qtd].offset_arquivo = pos;
        indices[qtd].endereco = endereco;
        indices[qtd].id = id;
        indices[qtd].tamanho_total = tam_tot;
        indices[qtd].tamanho_conteudo = tam_cnt;
        if (id <= LIMITE_DIRETO_ID && id > maior_id) {
            maior_id = id;
        }

        pos += (size_t)tam_cnt;
        qtd++;
    }

    size_t cap_inicial = (qtd > 64) ? (qtd * 2) : 128;
    ctx->slots = (BlocoSlot *)calloc(cap_inicial, sizeof(BlocoSlot));
    ctx->ordem = (EntradaOrdem *)malloc(cap_inicial * sizeof(EntradaOrdem));
    ctx->slots_livres = (uint32_t *)malloc(cap_inicial * sizeof(uint32_t));
    if (!ctx->slots || !ctx->ordem || !ctx->slots_livres) {
        free(indices);
        return false;
    }

    ctx->num_slots = qtd;
    ctx->cap_slots = cap_inicial;
    ctx->num_blocos = qtd;
    ctx->cap_ordem = cap_inicial;
    ctx->topo_livres = 0;
    ctx->cap_livres = cap_inicial;

    if (!tabela_id_iniciar(&ctx->tabela_id, cap_inicial) ||
        !mapa_ids_iniciar(&ctx->mapa_ids, (size_t)maior_id + cap_inicial)) {
        free(indices);
        return false;
    }

    ctx->indices_brutos = indices;
    ctx->num_brutos = qtd;

    if (qtd > 0) {
        pool_disparar(ctx, TAREFA_CARREGAR_IMAGEM);
    }

    free(indices);
    ctx->indices_brutos = NULL;

    uint64_t total_usado = 0;
    for (int t = 0; t < ctx->num_threads; t++) {
        total_usado += ctx->soma_usado_local[t];
    }
    ctx->espaco_usado = total_usado;

    for (size_t i = 0; i < qtd; i++) {
        uint32_t id = ctx->slots[i].id;
        if (!tabela_id_inserir(&ctx->tabela_id, id, (uint32_t)i) ||
            !mapa_ids_marcar(&ctx->mapa_ids, id)) {
            return false;
        }
    }

    return true;
}

static char *extrair_diretorio(const char *caminho) {
    const char *barra = strrchr(caminho, '/');
    if (barra == NULL) {
        return NULL;
    }
    size_t tam = (size_t)(barra - caminho);
    if (tam == 0) {
        tam = 1;
    }
    char *dir = (char *)malloc(tam + 1);
    if (dir == NULL) {
        return NULL;
    }
    memcpy(dir, caminho, tam);
    dir[tam] = '\0';
    return dir;
}

static bool registrar_modelo_insert(ContextoExecucao *ctx, const char *nome,
                                    size_t tam_nome, uint32_t *idx_out) {
    for (size_t i = 0; i < ctx->num_modelos; i++) {
        if (strlen(ctx->modelos[i].caminho) == tam_nome &&
            memcmp(ctx->modelos[i].caminho, nome, tam_nome) == 0) {
            *idx_out = (uint32_t)i;
            return true;
        }
    }

    if (ctx->num_modelos == ctx->cap_modelos) {
        size_t nova_cap = (ctx->cap_modelos == 0) ? 32 : (ctx->cap_modelos * 2);
        ModeloInsert *novos = (ModeloInsert *)realloc(
            ctx->modelos, nova_cap * sizeof(ModeloInsert));
        if (novos == NULL) {
            return false;
        }
        ctx->modelos = novos;
        ctx->cap_modelos = nova_cap;
    }

    char *copia = (char *)malloc(tam_nome + 1);
    if (copia == NULL) {
        return false;
    }
    memcpy(copia, nome, tam_nome);
    copia[tam_nome] = '\0';

    size_t idx = ctx->num_modelos++;
    memset(&ctx->modelos[idx], 0, sizeof(ModeloInsert));
    ctx->modelos[idx].caminho = copia;
    *idx_out = (uint32_t)idx;
    return true;
}

static bool adicionar_comando(ContextoExecucao *ctx, const Comando *cmd) {
    if (ctx->num_comandos == ctx->cap_comandos) {
        size_t nova_cap = (ctx->cap_comandos == 0) ? 128 : (ctx->cap_comandos * 2);
        Comando *novos = (Comando *)realloc(ctx->comandos, nova_cap * sizeof(Comando));
        if (novos == NULL) {
            return false;
        }
        ctx->comandos = novos;
        ctx->cap_comandos = nova_cap;
    }
    ctx->comandos[ctx->num_comandos++] = *cmd;
    return true;
}

static bool ler_u32_token(const char **cursor, const char *fim, uint32_t *valor_out) {
    const char *p = *cursor;
    while (p < fim && (*p == ' ' || *p == '\t')) {
        p++;
    }
    if (p >= fim) {
        return false;
    }

    int base = 10;
    if ((fim - p) > 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16;
        p += 2;
    }

    if (p >= fim) {
        return false;
    }

    uint64_t acum = 0;
    bool leu_digito = false;
    while (p < fim) {
        char c = *p;
        uint32_t d = 0;
        if (c >= '0' && c <= '9') {
            d = (uint32_t)(c - '0');
        } else if (base == 16 && c >= 'a' && c <= 'f') {
            d = (uint32_t)(10 + (c - 'a'));
        } else if (base == 16 && c >= 'A' && c <= 'F') {
            d = (uint32_t)(10 + (c - 'A'));
        } else {
            break;
        }
        leu_digito = true;
        acum = acum * (uint64_t)base + (uint64_t)d;
        if (acum > UINT32_MAX) {
            return false;
        }
        p++;
    }

    if (!leu_digito) {
        return false;
    }

    *cursor = p;
    *valor_out = (uint32_t)acum;
    return true;
}

static bool carregar_e_parsear_comandos(ContextoExecucao *ctx, const char *caminho_comandos) {
    ctx->dir_comandos = extrair_diretorio(caminho_comandos);
    if (!carregar_arquivo(caminho_comandos, false, &ctx->arq_comandos)) {
        return false;
    }

    const char *inicio = (const char *)ctx->arq_comandos.dados;
    const char *fim_arq = inicio + ctx->arq_comandos.tamanho;
    const char *linha = inicio;

    while (linha < fim_arq) {
        const char *quebra = (const char *)memchr(linha, '\n', (size_t)(fim_arq - linha));
        const char *fim_linha = (quebra != NULL) ? quebra : fim_arq;
        if (fim_linha > linha && fim_linha[-1] == '\r') {
            fim_linha--;
        }

        const char *p = linha;
        while (p < fim_linha && (*p == ' ' || *p == '\t')) {
            p++;
        }

        if (p < fim_linha) {
            const char *ini_op = p;
            while (p < fim_linha && *p != ' ' && *p != '\t') {
                p++;
            }
            size_t tam_op = (size_t)(p - ini_op);
            Comando cmd;
            memset(&cmd, 0, sizeof(cmd));

            if (tam_op == 6 && memcmp(ini_op, "INSERT", 6) == 0) {
                while (p < fim_linha && (*p == ' ' || *p == '\t')) {
                    p++;
                }
                const char *fim_nome = fim_linha;
                while (fim_nome > p && (fim_nome[-1] == ' ' || fim_nome[-1] == '\t')) {
                    fim_nome--;
                }
                if (fim_nome > p) {
                    cmd.tipo = CMD_INSERT;
                    if (!registrar_modelo_insert(ctx, p, (size_t)(fim_nome - p),
                                                 &cmd.indice_modelo) ||
                        !adicionar_comando(ctx, &cmd)) {
                        return false;
                    }
                }
            } else if (tam_op == 6 && memcmp(ini_op, "REMOVE", 6) == 0) {
                uint32_t id = 0;
                if (ler_u32_token(&p, fim_linha, &id)) {
                    cmd.tipo = CMD_REMOVE;
                    cmd.id = id;
                    if (!adicionar_comando(ctx, &cmd)) {
                        return false;
                    }
                }
            } else if (tam_op == 6 && memcmp(ini_op, "DEFRAG", 6) == 0) {
                cmd.tipo = CMD_DEFRAG;
                if (!adicionar_comando(ctx, &cmd)) {
                    return false;
                }
            } else if ((tam_op == 5 && memcmp(ini_op, "INPUT", 5) == 0) ||
                       (tam_op == 5 && memcmp(ini_op, "WRITE", 5) == 0)) {
                uint32_t id = 0;
                uint32_t offset = 0;
                if (ler_u32_token(&p, fim_linha, &id) &&
                    ler_u32_token(&p, fim_linha, &offset)) {
                    if (p < fim_linha && (*p == ' ' || *p == '\t')) {
                        p++;
                    }
                    cmd.tipo = CMD_INPUT;
                    cmd.id = id;
                    cmd.offset = offset;
                    cmd.tamanho = (uint32_t)(fim_linha - p);
                    cmd.dados = (const uint8_t *)p;
                    if (!adicionar_comando(ctx, &cmd)) {
                        return false;
                    }
                }
            }
        }

        linha = (quebra != NULL) ? (quebra + 1) : fim_arq;
    }

    if (ctx->num_modelos > 0) {
        pool_disparar(ctx, TAREFA_PRECARREGAR_INSERTS);
    }

    return true;
}

static bool alocar_slot_bloco(ContextoExecucao *ctx, uint32_t *slot_out) {
    if (ctx->topo_livres > 0) {
        *slot_out = ctx->slots_livres[--ctx->topo_livres];
        return true;
    }
    if (ctx->num_slots == ctx->cap_slots) {
        size_t nova_cap = ctx->cap_slots * 2;
        BlocoSlot *novos = (BlocoSlot *)realloc(ctx->slots, nova_cap * sizeof(BlocoSlot));
        if (novos == NULL) {
            return false;
        }
        memset(novos + ctx->cap_slots, 0, (nova_cap - ctx->cap_slots) * sizeof(BlocoSlot));
        ctx->slots = novos;
        ctx->cap_slots = nova_cap;
    }
    *slot_out = (uint32_t)(ctx->num_slots++);
    return true;
}

static bool empilhar_slot_livre(ContextoExecucao *ctx, uint32_t slot) {
    if (ctx->topo_livres == ctx->cap_livres) {
        size_t nova_cap = ctx->cap_livres * 2;
        uint32_t *novos = (uint32_t *)realloc(ctx->slots_livres, nova_cap * sizeof(uint32_t));
        if (novos == NULL) {
            return false;
        }
        ctx->slots_livres = novos;
        ctx->cap_livres = nova_cap;
    }
    ctx->slots_livres[ctx->topo_livres++] = slot;
    return true;
}

static bool inserir_entrada_ordem(ContextoExecucao *ctx, size_t pos, EntradaOrdem entrada) {
    if (ctx->num_blocos == ctx->cap_ordem) {
        size_t nova_cap = ctx->cap_ordem * 2;
        EntradaOrdem *novos = (EntradaOrdem *)realloc(ctx->ordem, nova_cap * sizeof(EntradaOrdem));
        if (novos == NULL) {
            return false;
        }
        ctx->ordem = novos;
        ctx->cap_ordem = nova_cap;
    }
    if (pos < ctx->num_blocos) {
        memmove(&ctx->ordem[pos + 1], &ctx->ordem[pos],
                (ctx->num_blocos - pos) * sizeof(EntradaOrdem));
    }
    ctx->ordem[pos] = entrada;
    ctx->num_blocos++;
    return true;
}

static bool buscar_posicao_ordem(const ContextoExecucao *ctx, uint32_t endereco,
                                 uint32_t slot_esperado, size_t *pos_out) {
    size_t esq = 0;
    size_t dir = ctx->num_blocos;
    while (esq < dir) {
        size_t meio = esq + (dir - esq) / 2;
        if (ctx->ordem[meio].endereco < endereco) {
            esq = meio + 1;
        } else {
            dir = meio;
        }
    }
    while (esq < ctx->num_blocos && ctx->ordem[esq].endereco == endereco) {
        if (ctx->ordem[esq].slot == slot_esperado) {
            *pos_out = esq;
            return true;
        }
        esq++;
    }
    return false;
}

static bool executar_insert(ContextoExecucao *ctx, const ModeloInsert *m) {
    if (!m->valido) {
        return true;
    }

    uint64_t livre_total = (uint64_t)ctx->tamanho_mem - ctx->espaco_usado;
    if ((uint64_t)m->tamanho_total > livre_total) {
        /* Falha silenciosa sem desfragmentar a memoria */
        return true;
    }

    uint32_t endereco_escolhido = 0;
    size_t pos_insercao = 0;

    if (m->tamanho_total == 0) {
        endereco_escolhido = 0;
        pos_insercao = 0;
    } else {
        ctx->req_tamanho_insert = m->tamanho_total;
        pool_disparar(ctx, TAREFA_BEST_FIT);

        ResultadoBestFit melhor = {false, UINT32_MAX, UINT32_MAX, 0};
        for (int t = 0; t < ctx->num_threads; t++) {
            const ResultadoBestFit *r = &ctx->resultados_bf[t];
            if (r->encontrou) {
                if (!melhor.encontrou ||
                    r->tamanho_lacuna < melhor.tamanho_lacuna ||
                    (r->tamanho_lacuna == melhor.tamanho_lacuna && r->endereco < melhor.endereco)) {
                    melhor = *r;
                }
            }
        }

        if (!melhor.encontrou) {
            /* Espaco livre total suficiente, porem fragmentado: desfragmentacao compulsoria */
            if (ctx->num_blocos > 0) {
                pool_disparar(ctx, TAREFA_DEFRAG);
            }
            endereco_escolhido = (uint32_t)ctx->espaco_usado;
            pos_insercao = ctx->num_blocos;
        } else {
            endereco_escolhido = melhor.endereco;
            pos_insercao = melhor.posicao_insercao;
        }
    }

    uint32_t novo_id = mapa_ids_alocar(&ctx->mapa_ids, &ctx->tabela_id);
    if (novo_id == 0) {
        return false;
    }

    uint32_t slot = 0;
    if (!alocar_slot_bloco(ctx, &slot)) {
        return false;
    }

    BlocoSlot *s = &ctx->slots[slot];
    s->endereco = endereco_escolhido;
    s->id = novo_id;
    s->tamanho_total = m->tamanho_total;
    s->tamanho_conteudo = m->tamanho_conteudo;
    s->capacidade = 0;
    s->ativo = true;
    s->possui_buffer = false;
    s->dados = (m->tamanho_conteudo > 0) ? (uint8_t *)(uintptr_t)m->dados : NULL;

    EntradaOrdem ent = {endereco_escolhido, m->tamanho_total, slot};
    if (!inserir_entrada_ordem(ctx, pos_insercao, ent) ||
        !tabela_id_inserir(&ctx->tabela_id, novo_id, slot)) {
        return false;
    }

    ctx->espaco_usado += (uint64_t)m->tamanho_total;
    return true;
}

static bool executar_remove(ContextoExecucao *ctx, uint32_t id) {
    uint32_t slot = 0;
    if (!tabela_id_remover(&ctx->tabela_id, id, &slot)) {
        return true;
    }

    BlocoSlot *s = &ctx->slots[slot];
    size_t pos = 0;
    if (buscar_posicao_ordem(ctx, s->endereco, slot, &pos)) {
        if (pos + 1 < ctx->num_blocos) {
            memmove(&ctx->ordem[pos], &ctx->ordem[pos + 1],
                    (ctx->num_blocos - pos - 1) * sizeof(EntradaOrdem));
        }
        ctx->num_blocos--;
    }

    ctx->espaco_usado -= (uint64_t)s->tamanho_total;

    if (s->possui_buffer && s->dados != NULL) {
        free(s->dados);
    }
    memset(s, 0, sizeof(*s));

    mapa_ids_liberar(&ctx->mapa_ids, id);
    return empilhar_slot_livre(ctx, slot);
}

static bool processar_comandos(ContextoExecucao *ctx) {
    size_t i = 0;
    while (i < ctx->num_comandos) {
        const Comando *cmd = &ctx->comandos[i];
        if (cmd->tipo == CMD_INPUT) {
            /* Agrupa sequencias contiguas de comandos INPUT em lote paralelo */
            size_t j = i + 1;
            while (j < ctx->num_comandos && ctx->comandos[j].tipo == CMD_INPUT) {
                j++;
            }
            ctx->lote_input_ini = i;
            ctx->lote_input_fim = j;
            ctx->erro_alocacao_worker = false;
            pool_disparar(ctx, TAREFA_LOTE_INPUT);
            if (ctx->erro_alocacao_worker) {
                return false;
            }
            i = j;
            continue;
        }

        if (cmd->tipo == CMD_INSERT) {
            if (!executar_insert(ctx, &ctx->modelos[cmd->indice_modelo])) {
                return false;
            }
        } else if (cmd->tipo == CMD_REMOVE) {
            if (!executar_remove(ctx, cmd->id)) {
                return false;
            }
        } else if (cmd->tipo == CMD_DEFRAG) {
            if (ctx->num_blocos > 0) {
                pool_disparar(ctx, TAREFA_DEFRAG);
            }
        }
        i++;
    }
    return true;
}

static bool gravar_imagem_saida(ContextoExecucao *ctx, const char *caminho_saida) {
    if (ctx->num_blocos > 0) {
        pool_disparar(ctx, TAREFA_PREPARAR_SAIDA);
    }

    size_t offset_acum = 4;
    for (int t = 0; t < ctx->num_threads; t++) {
        ctx->offset_saida_prefixo[t] = offset_acum;
        offset_acum += ctx->bytes_saida_local[t];
    }

    ctx->tamanho_total_saida = offset_acum;

    int fd = open(caminho_saida, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return false;
    }

    bool usou_mmap = false;
    uint8_t *buf_saida = NULL;

    if (ftruncate(fd, (off_t)ctx->tamanho_total_saida) == 0) {
        void *ptr = mmap(NULL, ctx->tamanho_total_saida, PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd, 0);
        if (ptr != MAP_FAILED) {
            buf_saida = (uint8_t *)ptr;
            usou_mmap = true;
        }
    }

    if (!usou_mmap) {
        buf_saida = (uint8_t *)malloc(ctx->tamanho_total_saida);
        if (buf_saida == NULL) {
            close(fd);
            return false;
        }
    }

    escrever_u32_le(buf_saida, ctx->tamanho_mem);
    ctx->buffer_saida = buf_saida;

    if (ctx->num_blocos > 0) {
        pool_disparar(ctx, TAREFA_SERIALIZAR_SAIDA);
    }

    bool ok = true;
    if (usou_mmap) {
        munmap(buf_saida, ctx->tamanho_total_saida);
    } else {
        if (lseek(fd, 0, SEEK_SET) < 0 ||
            !escrever_tudo_fd(fd, buf_saida, ctx->tamanho_total_saida)) {
            ok = false;
        }
        free(buf_saida);
    }

    if (close(fd) != 0) {
        ok = false;
    }
    return ok;
}

static void liberar_contexto(ContextoExecucao *ctx) {
    pool_encerrar(ctx);

    if (ctx->slots != NULL) {
        for (size_t i = 0; i < ctx->num_slots; i++) {
            if (ctx->slots[i].ativo && ctx->slots[i].possui_buffer &&
                ctx->slots[i].dados != NULL) {
                free(ctx->slots[i].dados);
            }
        }
        free(ctx->slots);
    }

    free(ctx->ordem);
    free(ctx->slots_livres);
    tabela_id_destruir(&ctx->tabela_id);
    mapa_ids_destruir(&ctx->mapa_ids);

    if (ctx->modelos != NULL) {
        for (size_t i = 0; i < ctx->num_modelos; i++) {
            free(ctx->modelos[i].caminho);
            liberar_arquivo(&ctx->modelos[i].buffer);
        }
        free(ctx->modelos);
    }

    free(ctx->comandos);
    free(ctx->dir_comandos);
    liberar_arquivo(&ctx->arq_comandos);
    liberar_arquivo(&ctx->arq_imagem);

    free(ctx->args_workers);
    free(ctx->soma_usado_local);
    free(ctx->resultados_bf);
    free(ctx->soma_defrag_local);
    free(ctx->prefixo_defrag);
    free(ctx->bytes_saida_local);
    free(ctx->offset_saida_prefixo);
}

/* ========================================================================== *
 * Ponto de entrada principal (coordenacao)                                   *
 * ========================================================================== */

static int determinar_num_threads(const char *arg_threads, uint32_t tamanho_mem) {
    char *fim = NULL;
    errno = 0;
    long val = strtol(arg_threads, &fim, 10);
    if (errno != 0 || fim == arg_threads || *fim != '\0' || val < 0) {
        return -1;
    }
    if (val > 0) {
        return (val > 1024) ? 1024 : (int)val;
    }
    int nprocs = get_nprocs();
    if (nprocs < 1) {
        nprocs = 4;
    }
    if (tamanho_mem > 0 && (uint32_t)nprocs > tamanho_mem) {
        nprocs = (int)tamanho_mem;
    }
    return nprocs;
}

int main(int argc, char *argv[]) {
    if (argc != 5) {
        fprintf(stderr, "Uso: %s <comandos> <imagem> <saida> <threads>\n", argv[0]);
        return EXIT_FAILURE;
    }

    ContextoExecucao ctx;
    memset(&ctx, 0, sizeof(ctx));

    if (!carregar_arquivo(argv[2], true, &ctx.arq_imagem) || ctx.arq_imagem.tamanho < 4) {
        liberar_contexto(&ctx);
        return EXIT_FAILURE;
    }
    ctx.tamanho_mem = ler_u32_le(ctx.arq_imagem.dados);

    int num_threads = determinar_num_threads(argv[4], ctx.tamanho_mem);
    if (num_threads < 1) {
        fprintf(stderr, "Parametro <threads> invalido: %s\n", argv[4]);
        liberar_contexto(&ctx);
        return EXIT_FAILURE;
    }

    if (!pool_iniciar(&ctx, num_threads) ||
        !indexar_e_carregar_imagem(&ctx) ||
        !carregar_e_parsear_comandos(&ctx, argv[1]) ||
        !processar_comandos(&ctx) ||
        !gravar_imagem_saida(&ctx, argv[3])) {
        liberar_contexto(&ctx);
        return EXIT_FAILURE;
    }

    liberar_contexto(&ctx);
    return EXIT_SUCCESS;
}
