/*
 * DF IPTV - il ponte del video di FFmpeg (libdfvideo.so).
 *
 * Collega il player (com.dfiptv.app.player.PonteVideo) alle librerie di
 * FFmpeg: prende i pezzi del video come li da' Media3 (un'immagine per
 * pezzo), li decodifica con libavcodec, toglie le righe a pettine dei video
 * interlacciati col filtro bwdif di libavfilter e disegna l'immagine sulla
 * Surface del player (ANativeWindow, formato YV12, come fanno i decoder VP9 e
 * AV1 di Media3). Oggi solo l'MPEG-2.
 *
 * Le librerie di FFmpeg restano file separati (LGPL 2.1 o successiva): chi
 * vuole le sostituisce con una sua versione.
 *
 * Come si usa, dal lato Java/Kotlin (tutti metodi statici):
 *   regge(formato)                  1 se il decoder del formato c'e'
 *   versione()                      una riga per il Registro
 *   apri(formato, extra, fili)      il contesto, 0 se non si apre
 *   deinterlaccia(ctx, modo)        0 spento, 1 a immagini (25), 2 a semiquadri (50)
 *   manda(ctx, dati, n, tempoUs)    0 preso, 1 pieno (prima ricevi), 3 scartato, <0 errore
 *   fine(ctx)                       la fine del flusso: ricevi da' le ultime
 *   ricevi(ctx, info)               1 immagine, 0 serve un pezzo, 2 finito, <0 errore
 *   disegna(ctx, id, surface)       0 disegnata, 1 senza finestra, <0 errore
 *   lascia(ctx, id)                 l'immagine non serve piu'
 *   svuota(ctx)                     dopo un salto
 *   chiudi(ctx)                     sgancia anche la Surface (sgancia, qui sotto)
 * info (8 long): id, tempoUs, larghezza, altezza, interlacciata (1 da quando
 *   il flusso ne ha data una), la proporzione del pixel (num << 32 | den),
 *   passata dal filtro (1/0), riservato.
 * manda, ricevi, deinterlaccia, fine e svuota vanno chiamati da un solo filo
 * (quello del decoder); disegna e lascia possono arrivare da altri fili.
 */

#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <android/native_window.h>
#include <android/native_window_jni.h>

#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>

#define FUNZIONE(tipo, nome, ...) \
  JNIEXPORT tipo JNICALL Java_com_dfiptv_app_player_PonteVideo_##nome(JNIEnv *env, jclass cls, ##__VA_ARGS__)

/* I formati che il ponte conosce: il numero e' quello del lato Kotlin. */
#define FORMATO_MPEG2 1

/* YV12 di Android (ImageFormat.YV12): Y, poi V, poi U. */
#define YV12 0x32315659

/* Le immagini date al lato Java e non ancora lasciate. */
#define POSTI 32

/* Le risposte. */
#define PRESO 0
#define PIENO 1
#define SCARTATO 3
#define SERVE_UN_PEZZO 0
#define UN_IMMAGINE 1
#define FINITO 2
#define DISEGNATA 0
#define SENZA_FINESTRA 1

/* INIZIO SGANCIO
 * LO SGANCIO DELLA SURFACE. ANativeWindow_lock collega la Surface al
 * processore (NATIVE_WINDOW_API_CPU, 2) e il collegamento resta finche' la
 * Surface vive. Chiuso il decoder nostro, il decoder del chip trovava la
 * Surface ancora presa e non partiva: "connect: already connected (cur=2
 * req=3)", sull'A10 il 21/12, e cosi' ogni canale dopo l'MPEG-2. Percio'
 * chi lascia la finestra la sgancia, come fa Android coi suoi decoder
 * (native_window_api_disconnect di system/window.h). L'NDK non ha una
 * funzione per farlo: si chiama perform() della finestra, con la struttura
 * di ANativeWindow copiata da system/window.h e nativebase.h di AOSP, campo
 * per campo. Quella struttura non cambia: i driver dei produttori sono
 * compilati con lei. Prima si guarda il segno della finestra ('_wnd'): se
 * non e' lui, non si chiama niente. */
typedef void (*FunzioneDellaFinestra)(void);
typedef struct {
  int magic;
  int version;
  void *reserved[4];
  FunzioneDellaFinestra incRef;
  FunzioneDellaFinestra decRef;
  uint32_t flags;
  int minSwapInterval;
  int maxSwapInterval;
  float xdpi;
  float ydpi;
  intptr_t oem[4];
  FunzioneDellaFinestra setSwapInterval;
  FunzioneDellaFinestra dequeueBuffer_DEPRECATED;
  FunzioneDellaFinestra lockBuffer_DEPRECATED;
  FunzioneDellaFinestra queueBuffer_DEPRECATED;
  FunzioneDellaFinestra query;
  int (*perform)(void *finestra, int operazione, ...);
} FinestraDiAndroid;

/* Dove sta perform(): 152 byte coi chip a 64 bit, 88 con quelli a 32. */
_Static_assert(offsetof(FinestraDiAndroid, perform) == (sizeof(void *) == 8 ? 152 : 88),
               "la struttura di ANativeWindow non e' quella di AOSP");

#define SEGNO_FINESTRA (('_' << 24) | ('w' << 16) | ('n' << 8) | 'd')
#define SGANCIA_DA 14        /* NATIVE_WINDOW_API_DISCONNECT */
#define DAL_PROCESSORE 2     /* NATIVE_WINDOW_API_CPU */

/* 0 sganciata; sotto zero la risposta di Android (non era collegata, o la
 * Surface non c'e' piu'); 1 non e' una finestra di Android: non toccata. */
static int sgancia(void *finestra) {
  FinestraDiAndroid *f = (FinestraDiAndroid *)finestra;
  if (f->magic != SEGNO_FINESTRA || f->perform == NULL) return 1;
  return f->perform(finestra, SGANCIA_DA, DAL_PROCESSORE);
}
/* FINE SGANCIO */

typedef struct {
  AVCodecContext *dec;
  AVPacket *pacchetto;
  AVFrame *decodificata;
  AVFrame *filtrata;

  /* Il filtro: nasce alla prima immagine interlacciata, se il modo e' acceso. */
  int modo;              /* quello chiesto */
  int modoDelFiltro;     /* quello del filtro che c'e' */
  AVFilterGraph *grafo;
  AVFilterContext *entrata;
  AVFilterContext *uscita;
  int filtroW, filtroH, filtroFormato;
  int interlacciato;     /* da quando un'immagine interlacciata e' passata */
  int fineAlFiltro;      /* la fine gia' data al filtro */

  /* Le immagini date al lato Java. */
  pthread_mutex_t serratura;
  AVFrame *posti[POSTI];

  /* La finestra della Surface. */
  jobject superficie;    /* riferimento globale */
  ANativeWindow *finestra;
  int finestraW, finestraH;
  int presa;             /* ANativeWindow_lock chiamato: da sganciare lasciandola */
} Contesto;

static enum AVCodecID codiceDi(jint formato) {
  switch (formato) {
    case FORMATO_MPEG2: return AV_CODEC_ID_MPEG2VIDEO;
    default: return AV_CODEC_ID_NONE;
  }
}

FUNZIONE(jboolean, regge, jint formato) {
  enum AVCodecID codice = codiceDi(formato);
  return codice != AV_CODEC_ID_NONE && avcodec_find_decoder(codice) != NULL;
}

FUNZIONE(jstring, versione) {
  char riga[160];
  snprintf(riga, sizeof(riga), "FFmpeg %s, libavcodec %d.%d.%d, libavfilter %d.%d.%d",
           av_version_info(),
           AV_VERSION_MAJOR(avcodec_version()), AV_VERSION_MINOR(avcodec_version()),
           AV_VERSION_MICRO(avcodec_version()),
           AV_VERSION_MAJOR(avfilter_version()), AV_VERSION_MINOR(avfilter_version()),
           AV_VERSION_MICRO(avfilter_version()));
  return (*env)->NewStringUTF(env, riga);
}

static void liberaFiltro(Contesto *c) {
  avfilter_graph_free(&c->grafo);
  c->entrata = NULL;
  c->uscita = NULL;
  c->fineAlFiltro = 0;
}

/* Si lascia la finestra: alla chiusura, a una Surface nuova, senza Surface.
 * Sganciata prima, se il ponte l'ha presa: il prossimo che la vuole (il
 * decoder del chip) la trova libera. */
static void liberaFinestra(JNIEnv *env, Contesto *c) {
  if (c->finestra != NULL) {
    if (c->presa) sgancia(c->finestra);
    ANativeWindow_release(c->finestra);
    c->finestra = NULL;
  }
  c->presa = 0;
  if (c->superficie != NULL) {
    (*env)->DeleteGlobalRef(env, c->superficie);
    c->superficie = NULL;
  }
  c->finestraW = 0;
  c->finestraH = 0;
}

FUNZIONE(jlong, apri, jint formato, jbyteArray extra, jint fili) {
  const AVCodec *codec = avcodec_find_decoder(codiceDi(formato));
  if (codec == NULL) return 0;
  Contesto *c = av_mallocz(sizeof(Contesto));
  if (c == NULL) return 0;
  pthread_mutex_init(&c->serratura, NULL);
  c->dec = avcodec_alloc_context3(codec);
  c->pacchetto = av_packet_alloc();
  c->decodificata = av_frame_alloc();
  c->filtrata = av_frame_alloc();
  if (c->dec == NULL || c->pacchetto == NULL || c->decodificata == NULL || c->filtrata == NULL) {
    goto male;
  }
  if (extra != NULL) {
    jsize n = (*env)->GetArrayLength(env, extra);
    if (n > 0) {
      c->dec->extradata = av_mallocz(n + AV_INPUT_BUFFER_PADDING_SIZE);
      if (c->dec->extradata == NULL) goto male;
      (*env)->GetByteArrayRegion(env, extra, 0, n, (jbyte *)c->dec->extradata);
      c->dec->extradata_size = n;
    }
  }
  c->dec->pkt_timebase = (AVRational){1, 1000000};
  /* L'MPEG-2 divide il lavoro per fette, non per immagini. */
  c->dec->thread_count = fili > 0 ? fili : 1;
  c->dec->thread_type = FF_THREAD_SLICE;
  if (avcodec_open2(c->dec, codec, NULL) < 0) goto male;
  return (jlong)(intptr_t)c;

male:
  avcodec_free_context(&c->dec);
  av_packet_free(&c->pacchetto);
  av_frame_free(&c->decodificata);
  av_frame_free(&c->filtrata);
  pthread_mutex_destroy(&c->serratura);
  av_free(c);
  return 0;
}

FUNZIONE(void, deinterlaccia, jlong ctx, jint modo) {
  Contesto *c = (Contesto *)(intptr_t)ctx;
  c->modo = (modo == 1 || modo == 2) ? modo : 0;
}

FUNZIONE(jint, manda, jlong ctx, jobject dati, jint n, jlong tempoUs) {
  Contesto *c = (Contesto *)(intptr_t)ctx;
  uint8_t *sorgente = (*env)->GetDirectBufferAddress(env, dati);
  if (sorgente == NULL || n < 0 || n > (*env)->GetDirectBufferCapacity(env, dati)) return AVERROR(EINVAL);
  /* Un pezzo vuoto, per FFmpeg, vorrebbe dire la fine: si scarta. */
  if (n == 0) return SCARTATO;
  av_packet_unref(c->pacchetto);
  int r = av_new_packet(c->pacchetto, n);
  if (r < 0) return r;
  memcpy(c->pacchetto->data, sorgente, n);
  c->pacchetto->pts = tempoUs;
  r = avcodec_send_packet(c->dec, c->pacchetto);
  if (r == AVERROR(EAGAIN)) return PIENO;
  /* Un pezzo rovinato non ferma il video: il decoder copre i buchi. */
  if (r == AVERROR_INVALIDDATA) return SCARTATO;
  return r < 0 ? r : PRESO;
}

FUNZIONE(jint, fine, jlong ctx) {
  Contesto *c = (Contesto *)(intptr_t)ctx;
  int r = avcodec_send_packet(c->dec, NULL);
  if (r == AVERROR_EOF) return PRESO;
  return r < 0 ? r : PRESO;
}

static int preparaFiltro(Contesto *c, const AVFrame *f) {
  char argomenti[256];
  const AVFilter *buffer = avfilter_get_by_name("buffer");
  const AVFilter *bwdif = avfilter_get_by_name("bwdif");
  const AVFilter *buffersink = avfilter_get_by_name("buffersink");
  AVFilterContext *filtro = NULL;
  AVRational pixel = f->sample_aspect_ratio;
  if (pixel.num <= 0 || pixel.den <= 0) pixel = (AVRational){1, 1};
  if (buffer == NULL || bwdif == NULL || buffersink == NULL) return AVERROR_FILTER_NOT_FOUND;
  liberaFiltro(c);
  c->grafo = avfilter_graph_alloc();
  if (c->grafo == NULL) return AVERROR(ENOMEM);
  /* Un filo solo: il lavoro e' poco e gli altri servono al decoder. */
  c->grafo->nb_threads = 1;
  snprintf(argomenti, sizeof(argomenti),
           "video_size=%dx%d:pix_fmt=%d:time_base=1/1000000:pixel_aspect=%d/%d",
           f->width, f->height, f->format, pixel.num, pixel.den);
  int r = avfilter_graph_create_filter(&c->entrata, buffer, "entrata", argomenti, NULL, c->grafo);
  if (r < 0) goto male;
  /* deint=interlaced: le immagini non interlacciate passano come sono. */
  r = avfilter_graph_create_filter(&filtro, bwdif, "bwdif",
                                   c->modo == 2 ? "mode=send_field:parity=auto:deint=interlaced"
                                                : "mode=send_frame:parity=auto:deint=interlaced",
                                   NULL, c->grafo);
  if (r < 0) goto male;
  r = avfilter_graph_create_filter(&c->uscita, buffersink, "uscita", NULL, NULL, c->grafo);
  if (r < 0) goto male;
  if ((r = avfilter_link(c->entrata, 0, filtro, 0)) < 0) goto male;
  if ((r = avfilter_link(filtro, 0, c->uscita, 0)) < 0) goto male;
  if ((r = avfilter_graph_config(c->grafo, NULL)) < 0) goto male;
  c->filtroW = f->width;
  c->filtroH = f->height;
  c->filtroFormato = f->format;
  c->modoDelFiltro = c->modo;
  return 0;
male:
  liberaFiltro(c);
  return r;
}

/* Mette l'immagine in un posto libero e scrive info. */
static int consegna(JNIEnv *env, Contesto *c, AVFrame *f, AVRational base, int dalFiltro,
                    jlongArray info) {
  int id = -1;
  pthread_mutex_lock(&c->serratura);
  for (int i = 0; i < POSTI; i++) {
    if (c->posti[i] == NULL) { id = i; break; }
  }
  if (id >= 0) {
    c->posti[id] = av_frame_alloc();
    if (c->posti[id] == NULL) {
      id = -2;
    } else {
      av_frame_move_ref(c->posti[id], f);
    }
  }
  pthread_mutex_unlock(&c->serratura);
  if (id == -1) { av_frame_unref(f); return AVERROR(ENOSPC); }
  if (id == -2) { av_frame_unref(f); return AVERROR(ENOMEM); }
  AVFrame *g = c->posti[id];
  int64_t tempo = g->pts != AV_NOPTS_VALUE ? g->pts : g->best_effort_timestamp;
  if (tempo != AV_NOPTS_VALUE) tempo = av_rescale_q(tempo, base, (AVRational){1, 1000000});
  AVRational pixel = g->sample_aspect_ratio;
  jlong valori[8];
  valori[0] = id;
  valori[1] = tempo == AV_NOPTS_VALUE ? INT64_MIN : tempo;
  valori[2] = g->width;
  valori[3] = g->height;
  valori[4] = c->interlacciato;
  valori[5] = (pixel.num > 0 && pixel.den > 0) ? (((jlong)pixel.num << 32) | (jlong)(uint32_t)pixel.den) : 0;
  valori[6] = dalFiltro;
  valori[7] = 0;
  (*env)->SetLongArrayRegion(env, info, 0, 8, valori);
  return UN_IMMAGINE;
}

FUNZIONE(jint, ricevi, jlong ctx, jlongArray info) {
  Contesto *c = (Contesto *)(intptr_t)ctx;
  if (info == NULL || (*env)->GetArrayLength(env, info) < 8) return AVERROR(EINVAL);
  for (;;) {
    /* Prima cio' che il filtro ha gia' pronto. */
    if (c->grafo != NULL) {
      int r = av_buffersink_get_frame(c->uscita, c->filtrata);
      if (r >= 0) return consegna(env, c, c->filtrata, av_buffersink_get_time_base(c->uscita), 1, info);
      if (r == AVERROR_EOF) return FINITO;
      if (r != AVERROR(EAGAIN)) return r;
      if (c->fineAlFiltro) return FINITO;
    }
    int r = avcodec_receive_frame(c->dec, c->decodificata);
    if (r == AVERROR(EAGAIN)) return SERVE_UN_PEZZO;
    if (r == AVERROR_EOF) {
      if (c->grafo != NULL && !c->fineAlFiltro) {
        c->fineAlFiltro = 1;
        r = av_buffersrc_add_frame_flags(c->entrata, NULL, 0);
        if (r < 0) return r;
        continue;
      }
      return FINITO;
    }
    if (r < 0) return r;
    AVFrame *f = c->decodificata;
    if (f->interlaced_frame) c->interlacciato = 1;
    /* Il modo cambiato, o un'immagine diversa: il filtro si rifa'. */
    if (c->grafo != NULL &&
        (c->modo != c->modoDelFiltro || f->width != c->filtroW || f->height != c->filtroH ||
         f->format != c->filtroFormato)) {
      liberaFiltro(c);
    }
    if (c->grafo == NULL && c->modo != 0 && c->interlacciato) {
      r = preparaFiltro(c, f);
      if (r < 0) { av_frame_unref(f); return r; }
    }
    if (c->grafo == NULL) {
      return consegna(env, c, f, (AVRational){1, 1000000}, 0, info);
    }
    r = av_buffersrc_add_frame_flags(c->entrata, f, 0);
    av_frame_unref(f);
    if (r < 0) return r;
  }
}

/* Copia un piano di crominanza: da 4:2:0 com'e', da 4:2:2 la media di due righe. */
static void copiaCroma(uint8_t *dest, int passoDest, const uint8_t *sorg, int passoSorg,
                       int larghezza, int righe, int verticale) {
  for (int y = 0; y < righe; y++) {
    if (verticale == 1) {
      memcpy(dest, sorg + (size_t)y * passoSorg, larghezza);
    } else {
      const uint8_t *a = sorg + (size_t)(2 * y) * passoSorg;
      const uint8_t *b = a + passoSorg;
      for (int x = 0; x < larghezza; x++) dest[x] = (uint8_t)((a[x] + b[x] + 1) >> 1);
    }
    dest += passoDest;
  }
}

FUNZIONE(jint, disegna, jlong ctx, jint id, jobject superficie) {
  Contesto *c = (Contesto *)(intptr_t)ctx;
  if (id < 0 || id >= POSTI) return AVERROR(EINVAL);
  if (superficie == NULL) {
    liberaFinestra(env, c);
    return SENZA_FINESTRA;
  }
  if (c->superficie == NULL || !(*env)->IsSameObject(env, c->superficie, superficie)) {
    liberaFinestra(env, c);
    c->finestra = ANativeWindow_fromSurface(env, superficie);
    if (c->finestra == NULL) return SENZA_FINESTRA;
    c->superficie = (*env)->NewGlobalRef(env, superficie);
  }
  /* Un riferimento suo: intanto il lato Java puo' lasciare l'immagine. */
  AVFrame *f = av_frame_alloc();
  if (f == NULL) return AVERROR(ENOMEM);
  pthread_mutex_lock(&c->serratura);
  int r = c->posti[id] != NULL ? av_frame_ref(f, c->posti[id]) : AVERROR(EINVAL);
  pthread_mutex_unlock(&c->serratura);
  if (r < 0) { av_frame_free(&f); return r; }

  int verticale;
  switch (f->format) {
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P: verticale = 1; break;
    case AV_PIX_FMT_YUV422P:
    case AV_PIX_FMT_YUVJ422P: verticale = 2; break;
    default: av_frame_free(&f); return AVERROR_PATCHWELCOME;
  }
  /* YV12 vuole misure pari. */
  int w = f->width & ~1;
  int h = f->height & ~1;
  if (w <= 0 || h <= 0) { av_frame_free(&f); return AVERROR(EINVAL); }
  if (c->finestraW != w || c->finestraH != h) {
    r = ANativeWindow_setBuffersGeometry(c->finestra, w, h, YV12);
    if (r != 0) { av_frame_free(&f); return AVERROR(EIO); }
    c->finestraW = w;
    c->finestraH = h;
  }
  ANativeWindow_Buffer b;
  /* Prima del lock: il collegamento nasce li' dentro e resta anche se poi
   * il lock non riesce. */
  c->presa = 1;
  r = ANativeWindow_lock(c->finestra, &b, NULL);
  if (r != 0 || b.bits == NULL) { av_frame_free(&f); return AVERROR(EIO); }
  int hh = h < b.height ? h : b.height;
  int ww = w < b.width ? w : b.width;
  uint8_t *y = b.bits;
  for (int i = 0; i < hh; i++) {
    memcpy(y + (size_t)i * b.stride, f->data[0] + (size_t)i * f->linesize[0], ww);
  }
  int passoC = ((b.stride / 2) + 15) & ~15;
  int altC = (b.height + 1) / 2;
  uint8_t *v = y + (size_t)b.stride * b.height;
  uint8_t *u = v + (size_t)passoC * altC;
  int righeC = (hh + 1) / 2;
  int largC = (ww + 1) / 2;
  copiaCroma(v, passoC, f->data[2], f->linesize[2], largC, righeC, verticale);
  copiaCroma(u, passoC, f->data[1], f->linesize[1], largC, righeC, verticale);
  r = ANativeWindow_unlockAndPost(c->finestra);
  av_frame_free(&f);
  return r == 0 ? DISEGNATA : AVERROR(EIO);
}

FUNZIONE(void, lascia, jlong ctx, jint id) {
  Contesto *c = (Contesto *)(intptr_t)ctx;
  if (id < 0 || id >= POSTI) return;
  pthread_mutex_lock(&c->serratura);
  av_frame_free(&c->posti[id]);
  pthread_mutex_unlock(&c->serratura);
}

FUNZIONE(void, svuota, jlong ctx) {
  Contesto *c = (Contesto *)(intptr_t)ctx;
  avcodec_flush_buffers(c->dec);
  /* Il filtro tiene le immagini di prima del salto: si rifa'. */
  liberaFiltro(c);
}

FUNZIONE(void, chiudi, jlong ctx) {
  Contesto *c = (Contesto *)(intptr_t)ctx;
  if (c == NULL) return;
  liberaFiltro(c);
  liberaFinestra(env, c);
  for (int i = 0; i < POSTI; i++) av_frame_free(&c->posti[i]);
  avcodec_free_context(&c->dec);
  av_packet_free(&c->pacchetto);
  av_frame_free(&c->decodificata);
  av_frame_free(&c->filtrata);
  pthread_mutex_destroy(&c->serratura);
  av_free(c);
}

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
  (void)vm;
  (void)reserved;
  return JNI_VERSION_1_6;
}
