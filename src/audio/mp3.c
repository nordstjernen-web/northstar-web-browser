/* Northstar Web Browser — MP3 decoding through the system's decoder.
 * GStreamer where it is built in (the Linux default), Media Foundation on Windows;
 * a build with neither plays no MP3. No MP3 decoder is carried in the tree.
 * Copyright 2026 Andreas Røsdal
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "mp3.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Collects decoded PCM, growing geometrically up to a sample limit. */
typedef struct {
    float  *pcm;
    size_t  len;
    size_t  cap;
    size_t  max;
    int     rate;
    int     channels;
} ns_mp3_output;

/* Appends interleaved floats; FALSE once the limit is reached or memory runs out. */
static gboolean
output_append(ns_mp3_output *out, const float *samples, size_t count)
{
    if (out->len >= out->max) return FALSE;
    if (count > out->max - out->len) count = out->max - out->len;
    if (out->len + count > out->cap) {
        size_t want = out->cap ? out->cap : 65536;
        while (out->len + count > want) {
            if (want > SIZE_MAX / (2u * sizeof(float))) return FALSE;
            want *= 2;
        }
        float *grown = realloc(out->pcm, want * sizeof(float));
        if (!grown) return FALSE;
        out->pcm = grown;
        out->cap = want;
    }
    memcpy(out->pcm + out->len, samples, count * sizeof(float));
    out->len += count;
    return out->len < out->max;
}

/* Hands the collected PCM to the caller, or frees it when nothing was decoded. */
static int
output_finish(ns_mp3_output *out, float **out_pcm, size_t *out_frames,
              int *out_rate, int *out_ch)
{
    if (out->len == 0 || out->rate <= 0 || out->channels < 1) {
        free(out->pcm);
        return 0;
    }
    *out_pcm = out->pcm;
    *out_frames = out->len / (size_t)out->channels;
    *out_rate = out->rate;
    *out_ch = out->channels;
    return 1;
}

/* Length of a leading ID3v2 tag, which no MPEG audio parser should see. */
static size_t
id3v2_length(const unsigned char *b, size_t n)
{
    if (n < 10 || memcmp(b, "ID3", 3) != 0) return 0;
    if ((b[6] | b[7] | b[8] | b[9]) & 0x80) return 0;
    size_t size = ((size_t)b[6] << 21) | ((size_t)b[7] << 14) |
                  ((size_t)b[8] << 7) | (size_t)b[9];
    size += 10;
    if (b[5] & 0x10) size += 10;
    return size < n ? size : 0;
}

#if defined(NS_HAVE_GSTREAMER)

#include <gst/app/gstappsink.h>
#include <gst/gst.h>

#if G_BYTE_ORDER == G_LITTLE_ENDIAN
#define NS_MP3_RAW_CAPS "audio/x-raw, format=(string)F32LE, layout=(string)interleaved"
#else
#define NS_MP3_RAW_CAPS "audio/x-raw, format=(string)F32BE, layout=(string)interleaved"
#endif

enum { NS_MP3_CHUNK = 256 * 1024 };

static GstElementFactory *mp3_parser;
static GstElementFactory *mp3_decoder;
static GstElementFactory *mp3_convert;
static GstElementFactory *mp3_sink;

typedef struct {
    GstElement *pipeline;
    GstAppSink *sink;
    GstPad     *src;
} ns_mp3_pipeline;

/* Loads an element factory by name (ref'd), or NULL. */
static GstElementFactory *
load_factory(const char *name)
{
    GstElementFactory *factory = gst_element_factory_find(name);
    if (!factory) return NULL;
    GstPluginFeature *loaded = gst_plugin_feature_load(GST_PLUGIN_FEATURE(factory));
    gst_object_unref(factory);
    return loaded ? GST_ELEMENT_FACTORY(loaded) : NULL;
}

/* Returns the highest-ranked software audio decoder that takes parsed MP3 (ref'd). */
static GstElementFactory *
best_decoder(void)
{
    GstCaps *caps = gst_caps_from_string(
        "audio/mpeg, mpegversion=(int)1, layer=(int)3, parsed=(boolean)true");
    GList *all = gst_element_factory_list_get_elements(
        GST_ELEMENT_FACTORY_TYPE_DECODER | GST_ELEMENT_FACTORY_TYPE_MEDIA_AUDIO,
        GST_RANK_MARGINAL);
    GList *fit = gst_element_factory_list_filter(all, caps, GST_PAD_SINK, FALSE);
    fit = g_list_sort(fit, gst_plugin_feature_rank_compare_func);
    GstElementFactory *chosen = NULL;
    for (GList *l = fit; l && !chosen; l = l->next) {
        const char *klass = gst_element_factory_get_metadata(
            l->data, GST_ELEMENT_METADATA_KLASS);
        if (klass && strstr(klass, "Hardware")) continue;
        GstPluginFeature *loaded = gst_plugin_feature_load(GST_PLUGIN_FEATURE(l->data));
        if (loaded) chosen = GST_ELEMENT_FACTORY(loaded);
    }
    gst_plugin_feature_list_free(fit);
    gst_plugin_feature_list_free(all);
    gst_caps_unref(caps);
    return chosen;
}

static void
pipeline_free(ns_mp3_pipeline *self)
{
    if (!self) return;
    if (self->src) {
        gst_pad_set_active(self->src, FALSE);
        gst_object_unref(self->src);
    }
    if (self->pipeline) {
        gst_element_set_state(self->pipeline, GST_STATE_NULL);
        gst_object_unref(self->pipeline);
    }
    g_free(self);
}

/* Builds pad → mpegaudioparse → decoder → audioconvert → appsink. Data pushed
 * into the pad is decoded on the calling thread before the push returns. */
static ns_mp3_pipeline *
pipeline_new(void)
{
    if (!mp3_parser || !mp3_decoder || !mp3_convert || !mp3_sink) return NULL;
    GstElement *pipeline = gst_pipeline_new(NULL);
    GstElement *parser = gst_element_factory_create(mp3_parser, NULL);
    GstElement *decoder = gst_element_factory_create(mp3_decoder, NULL);
    GstElement *convert = gst_element_factory_create(mp3_convert, NULL);
    GstElement *sink = gst_element_factory_create(mp3_sink, NULL);
    if (!pipeline || !parser || !decoder || !convert || !sink) {
        if (parser) gst_object_unref(parser);
        if (decoder) gst_object_unref(decoder);
        if (convert) gst_object_unref(convert);
        if (sink) gst_object_unref(sink);
        if (pipeline) gst_object_unref(pipeline);
        return NULL;
    }
    GstCaps *raw = gst_caps_from_string(NS_MP3_RAW_CAPS);
    g_object_set(sink, "sync", FALSE, "async", FALSE, "qos", FALSE,
                 "enable-last-sample", FALSE, "max-buffers", 0u, "drop", FALSE,
                 "emit-signals", FALSE, "caps", raw, NULL);
    gst_caps_unref(raw);
    gst_bin_add_many(GST_BIN(pipeline), parser, decoder, convert, sink, NULL);
    gboolean linked = gst_element_link_many(parser, decoder, convert, sink, NULL);
    GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));
    gst_bus_set_flushing(bus, TRUE);
    gst_object_unref(bus);

    ns_mp3_pipeline *self = g_new0(ns_mp3_pipeline, 1);
    self->pipeline = pipeline;
    self->sink = GST_APP_SINK(sink);
    self->src = gst_pad_new("src", GST_PAD_SRC);
    GstPad *first = gst_element_get_static_pad(parser, "sink");
    linked = linked && first && gst_pad_link(self->src, first) == GST_PAD_LINK_OK;
    if (first) gst_object_unref(first);
    if (!linked || !gst_pad_set_active(self->src, TRUE) ||
        gst_element_set_state(pipeline, GST_STATE_PLAYING) ==
            GST_STATE_CHANGE_FAILURE) {
        pipeline_free(self);
        return NULL;
    }
    return self;
}

void
ns_mp3_preinit(void)
{
    static gboolean done;
    if (done) return;
    done = TRUE;
    /* Orc compiles its kernels into executable memory, which the sandbox
     * refuses; its portable C fallbacks need nothing of the kind. */
    g_setenv("ORC_CODE", "backup", FALSE);
    if (!gst_init_check(NULL, NULL, NULL)) return;
    mp3_parser = load_factory("mpegaudioparse");
    mp3_convert = load_factory("audioconvert");
    mp3_sink = load_factory("appsink");
    if (mp3_parser && mp3_convert && mp3_sink) mp3_decoder = best_decoder();
    /* Instantiate the pipeline once now, so libraries an element opens
     * lazily are mapped while dlopen still works. */
    ns_mp3_pipeline *warm = pipeline_new();
    if (!warm) {
        g_clear_object(&mp3_decoder);
        g_info("mp3: no GStreamer MP3 decoder; MP3 audio is off");
    } else {
        g_debug("mp3: decoding with %s", GST_OBJECT_NAME(mp3_decoder));
    }
    pipeline_free(warm);
}

gboolean
ns_mp3_available(void)
{
    return mp3_decoder != NULL;
}

/* Moves decoded audio from the sink to out; FALSE once the limit is reached. */
static gboolean
drain(ns_mp3_pipeline *self, ns_mp3_output *out)
{
    gboolean more = TRUE;
    GstSample *sample;
    while ((sample = gst_app_sink_try_pull_sample(self->sink, 0)) != NULL) {
        GstCaps *caps = gst_sample_get_caps(sample);
        GstBuffer *buffer = gst_sample_get_buffer(sample);
        const GstStructure *s = caps ? gst_caps_get_structure(caps, 0) : NULL;
        int rate = 0, channels = 0;
        GstMapInfo map;
        if (more && s && buffer && gst_structure_get_int(s, "rate", &rate) &&
            gst_structure_get_int(s, "channels", &channels) &&
            rate > 0 && channels >= 1 && channels <= 8 &&
            gst_buffer_map(buffer, &map, GST_MAP_READ)) {
            if (out->rate == 0) {
                out->rate = rate;
                out->channels = channels;
            }
            if (rate == out->rate && channels == out->channels) {
                size_t count = map.size / sizeof(float);
                count -= count % (size_t)channels;
                more = output_append(out, (const float *)(const void *)map.data, count);
            }
            gst_buffer_unmap(buffer, &map);
        }
        gst_sample_unref(sample);
    }
    return more;
}

int
ns_mp3_decode(const unsigned char *bytes, size_t n, size_t max_floats,
              float **out_pcm, size_t *out_frames, int *out_rate, int *out_ch)
{
    if (!bytes || n == 0 || max_floats == 0) return 0;
    size_t skip = id3v2_length(bytes, n);
    bytes += skip;
    n -= skip;
    ns_mp3_pipeline *self = pipeline_new();
    if (!self) return 0;

    gst_pad_push_event(self->src, gst_event_new_stream_start("ns-mp3"));
    GstCaps *caps = gst_caps_from_string("audio/mpeg, mpegversion=(int)1");
    gst_pad_push_event(self->src, gst_event_new_caps(caps));
    gst_caps_unref(caps);
    GstSegment segment;
    gst_segment_init(&segment, GST_FORMAT_BYTES);
    gst_pad_push_event(self->src, gst_event_new_segment(&segment));

    ns_mp3_output out = { .max = max_floats };
    gboolean more = TRUE;
    for (size_t at = 0; at < n && more; at += NS_MP3_CHUNK) {
        size_t len = MIN((size_t)NS_MP3_CHUNK, n - at);
        GstBuffer *buffer = gst_buffer_new_wrapped_full(
            GST_MEMORY_FLAG_READONLY, (gpointer)(bytes + at), len, 0, len, NULL, NULL);
        GST_BUFFER_OFFSET(buffer) = at;
        GstFlowReturn flow = gst_pad_push(self->src, buffer);
        more = drain(self, &out);
        if (flow != GST_FLOW_OK) break;
    }
    if (more) {
        gst_pad_push_event(self->src, gst_event_new_eos());
        drain(self, &out);
    }
    pipeline_free(self);
    return output_finish(&out, out_pcm, out_frames, out_rate, out_ch);
}

#elif defined(NS_HAVE_MEDIA_FOUNDATION)

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>

typedef HRESULT (WINAPI *ns_mf_startup_fn)(ULONG, DWORD);
typedef HRESULT (WINAPI *ns_mf_media_type_fn)(IMFMediaType **);
typedef HRESULT (WINAPI *ns_mf_stream_fn)(IStream *, IMFByteStream **);
typedef HRESULT (WINAPI *ns_mf_reader_fn)(IMFByteStream *, IMFAttributes *,
                                          IMFSourceReader **);
typedef IStream *(WINAPI *ns_mem_stream_fn)(const BYTE *, UINT);

static struct {
    ns_mf_media_type_fn create_media_type;
    ns_mf_stream_fn     stream_on_stream;
    ns_mf_reader_fn     reader_from_stream;
    ns_mem_stream_fn    mem_stream;
    gboolean            ready;
} g_mf;

static const DWORD NS_MF_FIRST_AUDIO = (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM;
static const DWORD NS_MF_ALL_STREAMS = (DWORD)MF_SOURCE_READER_ALL_STREAMS;

/* Joins the multithreaded COM apartment once per thread. */
static gboolean
com_ready(void)
{
    static GPrivate joined;
    if (g_private_get(&joined)) return TRUE;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return FALSE;
    g_private_set(&joined, GINT_TO_POINTER(1));
    return TRUE;
}

/* Starts Media Foundation off the calling thread: GDK needs the main thread
 * in a single-threaded apartment for OLE, and aborts if it finds it joined
 * to the multithreaded one. */
static gpointer
startup_thread(gpointer data)
{
    ns_mf_startup_fn startup = (ns_mf_startup_fn)data;
    if (!com_ready() || FAILED(startup(MF_VERSION, MFSTARTUP_LITE))) return NULL;
    return GINT_TO_POINTER(1);
}

void
ns_mp3_preinit(void)
{
    static gboolean done;
    if (done) return;
    done = TRUE;
    HMODULE mfplat = LoadLibraryW(L"mfplat.dll");
    HMODULE mfreadwrite = LoadLibraryW(L"mfreadwrite.dll");
    HMODULE shlwapi = LoadLibraryW(L"shlwapi.dll");
    if (!mfplat || !mfreadwrite || !shlwapi) return;
    ns_mf_startup_fn startup =
        (ns_mf_startup_fn)(void *)GetProcAddress(mfplat, "MFStartup");
    g_mf.create_media_type =
        (ns_mf_media_type_fn)(void *)GetProcAddress(mfplat, "MFCreateMediaType");
    g_mf.stream_on_stream =
        (ns_mf_stream_fn)(void *)GetProcAddress(mfplat, "MFCreateMFByteStreamOnStream");
    g_mf.reader_from_stream = (ns_mf_reader_fn)(void *)GetProcAddress(
        mfreadwrite, "MFCreateSourceReaderFromByteStream");
    g_mf.mem_stream =
        (ns_mem_stream_fn)(void *)GetProcAddress(shlwapi, "SHCreateMemStream");
    if (!startup || !g_mf.create_media_type || !g_mf.stream_on_stream ||
        !g_mf.reader_from_stream || !g_mf.mem_stream)
        return;
    g_mf.ready = g_thread_join(g_thread_new("mp3-preinit", startup_thread,
                                            (gpointer)startup)) != NULL;
}

gboolean
ns_mp3_available(void)
{
    return g_mf.ready;
}

/* Opens a source reader over the bytes, typed as MPEG audio. */
static IMFSourceReader *
open_reader(const unsigned char *bytes, size_t n)
{
    IStream *stream = g_mf.mem_stream(bytes, (UINT)n);
    if (!stream) return NULL;
    IMFByteStream *byte_stream = NULL;
    HRESULT hr = g_mf.stream_on_stream(stream, &byte_stream);
    IStream_Release(stream);
    if (FAILED(hr) || !byte_stream) return NULL;
    IMFAttributes *attributes = NULL;
    if (SUCCEEDED(IMFByteStream_QueryInterface(byte_stream, &IID_IMFAttributes,
                                               (void **)&attributes))) {
        IMFAttributes_SetString(attributes, &MF_BYTESTREAM_CONTENT_TYPE,
                                L"audio/mpeg");
        IMFAttributes_Release(attributes);
    }
    IMFSourceReader *reader = NULL;
    hr = g_mf.reader_from_stream(byte_stream, NULL, &reader);
    IMFByteStream_Release(byte_stream);
    return SUCCEEDED(hr) ? reader : NULL;
}

/* Asks the reader for float PCM from its first audio stream; reports rate and channels. */
static gboolean
select_float_output(IMFSourceReader *reader, int *rate, int *channels)
{
    IMFSourceReader_SetStreamSelection(reader, NS_MF_ALL_STREAMS, FALSE);
    if (FAILED(IMFSourceReader_SetStreamSelection(reader, NS_MF_FIRST_AUDIO, TRUE)))
        return FALSE;
    IMFMediaType *want = NULL;
    if (FAILED(g_mf.create_media_type(&want))) return FALSE;
    IMFMediaType_SetGUID(want, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(want, &MF_MT_SUBTYPE, &MFAudioFormat_Float);
    HRESULT hr = IMFSourceReader_SetCurrentMediaType(reader, NS_MF_FIRST_AUDIO,
                                                     NULL, want);
    IMFMediaType_Release(want);
    if (FAILED(hr)) return FALSE;
    IMFMediaType *got = NULL;
    if (FAILED(IMFSourceReader_GetCurrentMediaType(reader, NS_MF_FIRST_AUDIO, &got)))
        return FALSE;
    UINT32 r = 0, c = 0, bits = 0;
    gboolean ok =
        SUCCEEDED(IMFMediaType_GetUINT32(got, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &r)) &&
        SUCCEEDED(IMFMediaType_GetUINT32(got, &MF_MT_AUDIO_NUM_CHANNELS, &c)) &&
        SUCCEEDED(IMFMediaType_GetUINT32(got, &MF_MT_AUDIO_BITS_PER_SAMPLE, &bits)) &&
        bits == 32 && r > 0 && r <= 384000 && c >= 1 && c <= 8;
    IMFMediaType_Release(got);
    *rate = (int)r;
    *channels = (int)c;
    return ok;
}

int
ns_mp3_decode(const unsigned char *bytes, size_t n, size_t max_floats,
              float **out_pcm, size_t *out_frames, int *out_rate, int *out_ch)
{
    if (!g_mf.ready || !bytes || n == 0 || n > UINT_MAX || max_floats == 0)
        return 0;
    if (!com_ready()) return 0;
    size_t skip = id3v2_length(bytes, n);
    IMFSourceReader *reader = open_reader(bytes + skip, n - skip);
    if (!reader) return 0;
    ns_mp3_output out = { .max = max_floats };
    gboolean more = select_float_output(reader, &out.rate, &out.channels);
    while (more) {
        DWORD flags = 0;
        IMFSample *sample = NULL;
        HRESULT hr = IMFSourceReader_ReadSample(reader, NS_MF_FIRST_AUDIO, 0, NULL,
                                                &flags, NULL, &sample);
        if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR |
                                    MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)))
            more = FALSE;
        if (sample && more) {
            IMFMediaBuffer *buffer = NULL;
            BYTE *data = NULL;
            DWORD len = 0;
            if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(sample, &buffer)) &&
                SUCCEEDED(IMFMediaBuffer_Lock(buffer, &data, NULL, &len))) {
                size_t count = len / sizeof(float);
                count -= count % (size_t)out.channels;
                more = output_append(&out, (const float *)(const void *)data, count);
                IMFMediaBuffer_Unlock(buffer);
            }
            if (buffer) IMFMediaBuffer_Release(buffer);
        }
        if (sample) IMFSample_Release(sample);
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) more = FALSE;
    }
    IMFSourceReader_Release(reader);
    return output_finish(&out, out_pcm, out_frames, out_rate, out_ch);
}

#else

void
ns_mp3_preinit(void)
{
}

gboolean
ns_mp3_available(void)
{
    return FALSE;
}

int
ns_mp3_decode(const unsigned char *bytes, size_t n, size_t max_floats,
              float **out_pcm, size_t *out_frames, int *out_rate, int *out_ch)
{
    (void)bytes;
    (void)n;
    (void)max_floats;
    (void)out_pcm;
    (void)out_frames;
    (void)out_rate;
    (void)out_ch;
    (void)id3v2_length;
    (void)output_append;
    (void)output_finish;
    return 0;
}

#endif
