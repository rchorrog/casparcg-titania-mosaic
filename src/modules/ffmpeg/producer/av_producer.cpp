#include "av_producer.h"

#include "av_input.h"

#include "../util/av_assert.h"
#include "../util/av_util.h"

#include <boost/exception/exception.hpp>
#include <boost/format.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/range/algorithm/rotate.hpp>
#include <boost/rational.hpp>
#include <boost/thread.hpp>
#include <boost/thread/condition_variable.hpp>
#include <boost/thread/mutex.hpp>

#include <common/diagnostics/graph.h>
#include <common/env.h>
#include <common/except.h>
#include <common/executor.h>
#include <common/os/thread.h>
#include <common/scope_exit.h>
#include <common/timer.h>

#include <core/frame/draw_frame.h>
#include <core/frame/frame_factory.h>
#include <core/monitor/monitor.h>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <iterator>
#include <iomanip>
#include <memory>
#include <queue>
#include <sstream>
#include <string>
#include <thread>

namespace caspar { namespace ffmpeg {

const AVRational TIME_BASE_Q = {1, AV_TIME_BASE};

struct Frame
{
    std::shared_ptr<AVFrame> video;
    std::shared_ptr<AVFrame> audio;
    core::draw_frame         frame;
    int64_t                  start_time  = AV_NOPTS_VALUE;
    int64_t                  pts         = AV_NOPTS_VALUE;
    int64_t                  duration    = 0;
    int64_t                  frame_count = 0;
};

AVPixelFormat get_pix_fmt_with_alpha(AVPixelFormat fmt)
{
    switch (fmt) {
        case AV_PIX_FMT_YUV420P:
            return AV_PIX_FMT_YUVA420P;
        case AV_PIX_FMT_YUV422P:
            return AV_PIX_FMT_YUVA422P;
        case AV_PIX_FMT_YUV444P:
            return AV_PIX_FMT_YUVA444P;
        default:
            break;
    }
    return fmt;
}

const AVCodec* get_decoder(AVCodecID codec_id)
{
    // enforce use of libvpx for vp8 and vp9 codecs to be able
    // to decode webm files with alpha channel
    const AVCodec* result = nullptr;
    if (codec_id == AV_CODEC_ID_VP9)
        result = avcodec_find_decoder_by_name("libvpx-vp9");
    else if (codec_id == AV_CODEC_ID_VP8)
        result = avcodec_find_decoder_by_name("libvpx");
    return result != nullptr ? result : avcodec_find_decoder(codec_id);
}

// TODO (fix) Handle ts discontinuities.
// TODO (feat) Forward options.

core::color_space get_color_space(const std::shared_ptr<AVFrame>& video)
{
    auto result = core::color_space::bt709;
    if (video) {
        switch (video->colorspace) {
            case AVColorSpace::AVCOL_SPC_BT2020_NCL:
                result = core::color_space::bt2020;
                break;
            case AVColorSpace::AVCOL_SPC_BT470BG:
            case AVColorSpace::AVCOL_SPC_SMPTE170M:
            case AVColorSpace::AVCOL_SPC_SMPTE240M:
                result = core::color_space::bt601;
                break;
            case AVColorSpace::AVCOL_SPC_UNSPECIFIED:
                // Sin marca: 700 líneas o menos = SD (BT.601). Es la regla que antes aplicaba
                // image_kernel a TODA capa pequeña aunque trajera marca; aquí solo cubre la falta de
                // marca, así que un media SD sin marca se pinta igual que siempre. Las casillas de
                // mosaico (NUT no transporta la marca) la reciben explícita con VF setparams.
                result = video->height > 700 ? core::color_space::bt709 : core::color_space::bt601;
                break;
            default:
                break;
        }
    }

    return result;
}

/// Consecutive failed decode iterations after which a decoder is replaced rather than retried.
/// Generous on purpose: a lossy live feed can deliver a long run of corrupt packets, and each
/// one is dropped and survived; only a decoder that never succeeds again is rebuilt.
constexpr int kDecoderRebuildAfter = 100;

/// The FFmpeg call and error of the exception in flight, for a one-line log.
inline std::string describe_current_exception()
{
    try {
        throw;
    } catch (const ffmpeg_error_t& ex) {
        std::string out;
        if (const auto* fn = boost::get_error_info<boost::errinfo_api_function>(ex)) {
            out += *fn;
        }
        if (const auto* errn = boost::get_error_info<ffmpeg_errn_info>(ex)) {
            char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
            av_strerror(*errn, buf, sizeof(buf));
            out += std::string(out.empty() ? "" : ": ") + buf;
        }
        return out.empty() ? std::string("ffmpeg error") : out;
    } catch (const std::exception& ex) {
        return ex.what();
    } catch (...) {
        return "unknown exception";
    }
}

class Decoder
{
    Decoder(const Decoder&)            = delete;
    Decoder& operator=(const Decoder&) = delete;

    /// The format context `st` belongs to. Held so `st` stays valid for this decoder's whole
    /// life: a live input's reconnect (Input::internal_reset) replaces the context, and the old
    /// one used to be freed while this thread still read st->time_base and its parser.
    std::shared_ptr<AVFormatContext> owner;
    AVStream*                        st       = nullptr;
    int64_t                          next_pts = AV_NOPTS_VALUE;
    std::atomic<bool>                eof      = {false};

    /// Set once kDecoderRebuildAfter iterations in a row have failed; consumed by the producer
    /// thread, which replaces this decoder. See the decode loop.
    std::atomic<bool> broken         = {false};
    int64_t           failures_total = 0;

    // The timeline filter in the decode loop (decode thread only): frames of a jump not yet
    // confirmed, with their durations; where the next of them is expected; and latched counters.
    std::vector<std::pair<std::shared_ptr<AVFrame>, int64_t>> held;
    int64_t                                                   held_next        = AV_NOPTS_VALUE;
    int64_t                                                   held_start       = AV_NOPTS_VALUE;
    int64_t                                                   nopts_filled     = 0;
    int64_t                                                   nopts_dropped    = 0;
    int64_t                                                   outliers_dropped = 0;

    /// Vueltas del PTS de 33 bits de MPEG-TS ya desenrolladas (hilo de decodificación): lo que se
    /// suma a cada pts para que la línea de tiempo siga continua. Ver el punto de detección.
    int64_t wrap_offset     = 0;
    int64_t wraps_unwrapped = 0;

    /// Set by the decode thread when the source's timeline jumps; consumed once by the
    /// producer thread, which rebuilds the filter graph. See the detection site below for why
    /// it cannot be done anywhere later.
    std::atomic<bool> discontinuity = {false};

    /// SOURCE timestamp (AV_TIME_BASE) of the first frame after the jump, i.e. where the new
    /// timeline starts. The filter graph must be re-seeded HERE, not at input_->start_time:
    /// re-seeding at the start of the stream recreates the very gap the reset is meant to clear.
    std::atomic<int64_t> discontinuity_time = {AV_NOPTS_VALUE};

    /// Latest decoded SOURCE timestamp, in AV_TIME_BASE units; AV_NOPTS_VALUE until the first
    /// frame carries one. Written by the decode thread, read by the producer thread for state.
    std::atomic<int64_t> source_time = {AV_NOPTS_VALUE};

    std::queue<std::shared_ptr<AVPacket>> input;
    mutable boost::mutex                  input_mutex;
    boost::condition_variable             input_cond;
    int                                   input_capacity = 2;

    std::queue<std::shared_ptr<AVFrame>> output;
    mutable boost::mutex                 output_mutex;
    boost::condition_variable            output_cond;
    int                                  output_capacity = 8;

    boost::thread thread;

  public:
    std::shared_ptr<AVCodecContext> ctx;

    Decoder() = default;

    Decoder(AVStream* stream, std::shared_ptr<AVFormatContext> owner_context)
        : owner(std::move(owner_context))
        , st(stream)
    {
        const auto codec = get_decoder(stream->codecpar->codec_id);

        if (!codec) {
            FF_RET(AVERROR_DECODER_NOT_FOUND, "avcodec_find_decoder");
        }

        ctx = std::shared_ptr<AVCodecContext>(avcodec_alloc_context3(codec),
                                              [](AVCodecContext* ptr) { avcodec_free_context(&ptr); });

        if (!ctx) {
            FF_RET(AVERROR(ENOMEM), "avcodec_alloc_context3");
        }

        FF(avcodec_parameters_to_context(ctx.get(), stream->codecpar));

        if (stream->metadata != NULL) {
            auto entry = av_dict_get(stream->metadata, "alpha_mode", NULL, AV_DICT_MATCH_CASE);
            if (entry != NULL && entry->value != NULL && *entry->value == '1')
                ctx->pix_fmt = get_pix_fmt_with_alpha(ctx->pix_fmt);
        }

        int thread_count = env::properties().get(L"configuration.ffmpeg.producer.threads", 0);
        FF(av_opt_set_int(ctx.get(), "threads", thread_count, 0));

        ctx->pkt_timebase = stream->time_base;

        if (ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
            ctx->framerate           = av_guess_frame_rate(nullptr, stream, nullptr);
            ctx->sample_aspect_ratio = av_guess_sample_aspect_ratio(nullptr, stream, nullptr);
        } else if (ctx->codec_type == AVMEDIA_TYPE_AUDIO) {
#if !(FFMPEG_NEW_CHANNEL_LAYOUT)
            if (!ctx->channel_layout && ctx->channels) {
                ctx->channel_layout = av_get_default_channel_layout(ctx->channels);
            }
            if (!ctx->channels && ctx->channel_layout) {
                ctx->channels = av_get_channel_layout_nb_channels(ctx->channel_layout);
            }
#endif
        }

        FF(avcodec_open2(ctx.get(), codec, nullptr));

        thread = boost::thread([=]() {
            // ── The try is INSIDE the loop, and that is the fix ─────────────────────────────
            // It used to wrap the whole loop, with `eof = true` in the catch. On a live input one
            // corrupt packet makes avcodec_send_packet return AVERROR_INVALIDDATA -- routine after
            // SRT/UDP loss -- and FF() throws: the thread ended and the stream was dead until the
            // next PLAY, because a reconnect keeps its decoders. Measured on WSL with
            // tools/test/live_input_test.py: 3 s of corrupted MPEG-TS left video AND audio dead for
            // good. Now a failing iteration drops its packet and the next one carries on; only
            // kDecoderRebuildAfter failures IN A ROW ask the producer to rebuild this decoder.
            //
            // boost::this_thread, not `thread.interruption_requested()`: `thread` is the member
            // being assigned by this very statement, so the worker read it while it was written.
            int consecutive_failures = 0;
            while (!boost::this_thread::interruption_requested()) {
                try {
                        auto av_frame = alloc_frame();
                        auto ret      = avcodec_receive_frame(ctx.get(), av_frame.get());

                        if (ret == AVERROR(EAGAIN)) {
                            std::shared_ptr<AVPacket> packet;
                            {
                                boost::unique_lock<boost::mutex> lock(input_mutex);
                                input_cond.wait(lock, [&]() { return !input.empty(); });
                                packet = std::move(input.front());
                                input.pop();
                            }
                            FF(avcodec_send_packet(ctx.get(), packet.get()));
                        } else if (ret == AVERROR_EOF) {
                            avcodec_flush_buffers(ctx.get());
                            held.clear(); // an unconfirmed jump at end of stream is not shown
                            av_frame->pts = next_pts;
                            next_pts      = AV_NOPTS_VALUE;
                            eof           = true;

                            {
                                boost::unique_lock<boost::mutex> lock(output_mutex);
                                output_cond.wait(lock, [&]() { return output.size() < output_capacity; });
                                output.push(std::move(av_frame));
                            }
                        } else {
                            FF_RET(ret, "avcodec_receive_frame");

                            // TODO: Maybe Fixed in:
                            // https://github.com/FFmpeg/FFmpeg/commit/33203a08e0a26598cb103508327a1dc184b27bc6
                            // NOTE This is a workaround for DVCPRO HD.
    #if LIBAVCODEC_VERSION_MAJOR < 61
                            if (av_frame->width > 1024 && av_frame->interlaced_frame) {
                                av_frame->top_field_first = 1;
                            }
    #else
                            if (av_frame->width > 1024 && (av_frame->flags & AV_FRAME_FLAG_INTERLACED)) {
                                av_frame->flags |= AV_FRAME_FLAG_TOP_FIELD_FIRST;
                            }
    #endif

                            // TODO (fix) is this always best?
                            av_frame->pts = av_frame->best_effort_timestamp;

    #if LIBAVUTIL_VERSION_MAJOR < 58
                            auto duration_pts = av_frame->pkt_duration;
    #else
                            auto duration_pts = av_frame->duration;
    #endif
                            if (duration_pts <= 0) {
                                if (ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
    #if LIBAVCODEC_VERSION_MAJOR < 62
                                    const int ticks_per_frame = ctx->ticks_per_frame;
    #else
                                    // https://github.com/FFmpeg/FFmpeg/commit/e930b834a928546f9cbc937f6633709053448232#diff-115616f8a2b59cab3aac4e7f4c8c31e69e94e7fcfa339b9f65b0bf34308aa80fR682
                                    const int ticks_per_frame =
                                        (ctx->codec_descriptor && (ctx->codec_descriptor->props & AV_CODEC_PROP_FIELDS))
                                            ? 2
                                            : 1;
    #endif
                                    const auto ticks = av_stream_get_parser(st) ? av_stream_get_parser(st)->repeat_pict + 1
                                                                                : ticks_per_frame;
                                    duration_pts     = static_cast<int64_t>(AV_TIME_BASE) * ctx->framerate.den * ticks /
                                                   ctx->framerate.num / ticks_per_frame;
                                    duration_pts = av_rescale_q(duration_pts, {1, AV_TIME_BASE}, st->time_base);
                                } else if (ctx->codec_type == AVMEDIA_TYPE_AUDIO) {
                                    duration_pts = av_rescale_q(av_frame->nb_samples, {1, ctx->sample_rate}, st->time_base);
                                }
                            }

                            // ── Discontinuity detection, and it has to be HERE ──────────────
                            // This is the last point where the timestamp is still the source's own.
                            // Downstream, vf_fps replaces it with a counter and never re-seeds it, so
                            // after a jump it drops every frame (backward) or duplicates one
                            // (forward) until the gap is made up: a tile frozen with a healthy buffer.
                            // Five seconds in stream time is far past jitter and far below a wrap.
                            // source_time is published from here for the same reason (accept()).
                            //
                            // ── ONLY A TRUSTED TIMELINE REACHES THE FILTER GRAPH (2026-11) ───────
                            // Two kinds of frame, both routine after SRT/UDP corruption and both
                            // emitted by FFmpeg 6.1's and 8.1.2's decoders, wedge the bwdif -> fps
                            // chain. Reproduced outside CasparCG by feeding that exact chain (the
                            // same with both FFmpeg versions):
                            //  * a frame with NO timestamp -> the graph runs away: it emits frames
                            //    forever with no input and never asks for another (100001+ per
                            //    pull, failed requests 0). In the server: a frozen tile with live
                            //    audio. It also poisoned next_pts (NOPTS + duration), so the next
                            //    good frame always looked like a jump -- the storms of 25-49 resyncs
                            //    per corrupt burst in every log.
                            //  * a single far-off OUTLIER (one frame at 3831 s inside a stream at
                            //    10 s) -> vf_fps pads the gap: 191073 copies of one picture; and as
                            //    a resync seed, a start time far from the frames, after which
                            //    nothing is ever output.
                            // The freeze needed one of these to land in the LAST graph of a burst,
                            // which FFmpeg 8's decoder made frequent (5 of 37 runs) and 6.1's rare.
                            //
                            // So: a frame more than five seconds off the expected timeline is HELD.
                            // If the old timeline resumes, it was an outlier and is dropped. If the
                            // new one holds for a second, the jump is real (encoder restart, wrap)
                            // and is confirmed at the first frame still held. A frame with no
                            // timestamp takes the expected one -- only from the trusted timeline,
                            // never while a jump is unconfirmed, when it is dropped instead.
                            const auto threshold = av_rescale_q(5 * AV_TIME_BASE, {1, AV_TIME_BASE}, st->time_base);
                            const auto log_latched = [&](int64_t& counter, const char* what) {
                                counter += 1;
                                if (counter == 1 || counter % 100 == 0) {
                                    CASPAR_LOG(warning) << "[ffmpeg] decoder (" << av_get_media_type_string(ctx->codec_type)
                                                        << ") " << what << " (" << counter << " so far)";
                                }
                            };

                            // ── VUELTA DEL PTS DE 33 BITS (2026-11-30) ──────────────────────
                            // Con -copyts (toda señal con Backup, ver MosaicSignalService de Titania)
                            // llega el PTS crudo del origen, que da la vuelta cada 2^33 / 90 kHz
                            // (~26,5 h). ffmpeg en el docker la corrige solo respecto a su referencia
                            // de arranque, así que tarde o temprano entra aquí un salto de una vuelta
                            // exacta (95443,7 s visto en mosaicblg4 el 29/11/2026). No es un salto del
                            // origen: se desenrolla, y la línea de tiempo sigue continua sin
                            // reconstruir filtros (cada reconstrucción es una ocasión de que aresample
                            // vea un hueco). Solo cuenta un salto que sea un múltiplo de vueltas con
                            // el mismo margen (threshold) que el resto de la detección.
                            if (av_frame->pts != AV_NOPTS_VALUE) {
                                av_frame->pts += wrap_offset;
                                const auto wrap = av_rescale_q(int64_t{1} << 33, {1, 90000}, st->time_base);
                                if (next_pts != AV_NOPTS_VALUE && wrap > 0) {
                                    const auto delta = av_frame->pts - next_pts;
                                    const auto turns = (delta + (delta >= 0 ? wrap / 2 : -wrap / 2)) / wrap;
                                    if (turns != 0 && std::abs(delta - turns * wrap) <= threshold) {
                                        wrap_offset -= turns * wrap;
                                        av_frame->pts -= turns * wrap;
                                        wraps_unwrapped += 1;
                                        CASPAR_LOG(warning)
                                            << "[ffmpeg] decoder (" << av_get_media_type_string(ctx->codec_type) << ") "
                                            << (owner && owner->url ? owner->url : "") << ": 33-bit PTS wrap ("
                                            << turns << " turn(s)); unwrapped, timeline kept (" << wraps_unwrapped
                                            << " so far)";
                                    }
                                }
                            }

                            if (av_frame->pts == AV_NOPTS_VALUE) {
                                if (!held.empty() || next_pts == AV_NOPTS_VALUE) {
                                    log_latched(nopts_dropped, "dropped a frame with no timestamp");
                                    continue;
                                }
                                log_latched(nopts_filled, "gave a frame with no timestamp the expected one");
                                av_frame->pts = next_pts;
                            }

                            // Hand a frame on, as the old code did after the checks below, and
                            // advance the trusted timeline to just after it.
                            const auto accept = [&](std::shared_ptr<AVFrame> f, int64_t dur) {
                                source_time = av_rescale_q(f->pts, st->time_base, TIME_BASE_Q);
                                next_pts    = dur > 0 ? f->pts + dur : AV_NOPTS_VALUE;
                                boost::unique_lock<boost::mutex> lock(output_mutex);
                                output_cond.wait(lock, [&]() { return output.size() < output_capacity; });
                                output.push(std::move(f));
                            };

                            if (next_pts == AV_NOPTS_VALUE || std::abs(av_frame->pts - next_pts) <= threshold) {
                                if (!held.empty()) {
                                    outliers_dropped += static_cast<int64_t>(held.size()) - 1;
                                    log_latched(outliers_dropped, "dropped frames whose timestamps were far off the stream's");
                                    held.clear();
                                }
                                accept(std::move(av_frame), duration_pts);
                            } else if (!held.empty() && held_next != AV_NOPTS_VALUE &&
                                       std::abs(av_frame->pts - held_next) <= threshold) {
                                // Confirmed only once the new timeline has held for a second: ONE
                                // damaged PES timestamp is enough to produce three or more frames
                                // that agree with each other. "Three in a row" accepted such false
                                // jumps and left the layer waiting for frames, about one corrupt-
                                // input test in ten. Only the last three are kept, so a layer does
                                // not hold a second of decoded video.
                                const auto one_second = av_rescale_q(AV_TIME_BASE, {1, AV_TIME_BASE}, st->time_base);
                                const auto pts        = av_frame->pts;
                                held_next = duration_pts > 0 ? pts + duration_pts : AV_NOPTS_VALUE;
                                held.emplace_back(std::move(av_frame), duration_pts);
                                if (held.size() > 3) {
                                    held.erase(held.begin());
                                    outliers_dropped += 1;
                                }
                                if (pts - held_start >= one_second) {
                                    // Confirmed: the stream really moved. Downstream resyncs at the
                                    // first frame of the new timeline (see run()).
                                    discontinuity_time = av_rescale_q(held.front().first->pts, st->time_base, TIME_BASE_Q);
                                    discontinuity      = true;
                                    for (auto& h : held) {
                                        accept(std::move(h.first), h.second);
                                    }
                                    held.clear();
                                }
                            } else {
                                if (!held.empty()) {
                                    outliers_dropped += static_cast<int64_t>(held.size()) - 1;
                                    log_latched(outliers_dropped, "dropped frames whose timestamps were far off the stream's");
                                }
                                held.clear();
                                held_start = av_frame->pts;
                                held_next  = duration_pts > 0 ? av_frame->pts + duration_pts : AV_NOPTS_VALUE;
                                held.emplace_back(std::move(av_frame), duration_pts);
                            }
                            continue;
                        }
                    consecutive_failures = 0;
                } catch (boost::thread_interrupted&) {
                    return;
                } catch (...) {
                    failures_total += 1;
                    consecutive_failures += 1;
                    if (failures_total == 1 || failures_total % 100 == 0) {
                        // Latched: a lossy feed produces these by the hundred, across many layers.
                        CASPAR_LOG(warning) << "[ffmpeg] decoder (" << av_get_media_type_string(ctx->codec_type)
                                            << ") dropped a packet it could not decode: "
                                            << describe_current_exception() << " (" << failures_total << " so far)";
                    }
                    if (consecutive_failures == kDecoderRebuildAfter) {
                        broken = true;
                    }
                    if (consecutive_failures >= kDecoderRebuildAfter) {
                        // Waiting to be replaced; do not spin while that happens.
                        try {
                            boost::this_thread::sleep_for(boost::chrono::milliseconds(10));
                        } catch (boost::thread_interrupted&) {
                            return;
                        }
                    }
                }
            }
        });
    }

    ~Decoder()
    {
        try {
            if (thread.joinable()) {
                thread.interrupt();
                thread.join();
            }
        } catch (boost::thread_interrupted&) {
            // Do nothing...
        }
    }

    /// True once since the last call: this stream's timeline jumped. Consumed by the producer
    /// thread, which rebuilds the filter graph so `vf_fps` re-seeds its output counter.
    bool take_discontinuity() { return discontinuity.exchange(false); }

    /// True once since the last call: this decoder has failed kDecoderRebuildAfter times in a
    /// row and should be replaced.
    bool take_broken() { return broken.exchange(false); }

    /// The time base of this decoder's own stream (kept alive by `owner`).
    AVRational time_base() const { return st->time_base; }

    /// Where the new timeline starts (see `discontinuity_time`); AV_NOPTS_VALUE if unknown.
    int64_t take_discontinuity_time() { return discontinuity_time.exchange(AV_NOPTS_VALUE); }

    /// Source-side clock, AV_TIME_BASE units. See the write site for why this is not the same
    /// thing as `Frame::pts`.
    int64_t take_source_time() const { return source_time.load(); }

    bool want_packet() const
    {
        if (eof) {
            return false;
        }

        {
            boost::lock_guard<boost::mutex> lock(input_mutex);
            return input.size() < input_capacity;
        }
    }

    /// Paquetes esperando a este decodificador (para el tope del audio que sigue al vídeo).
    size_t queued_packets() const
    {
        boost::lock_guard<boost::mutex> lock(input_mutex);
        return input.size();
    }

    void push(std::shared_ptr<AVPacket> packet)
    {
        if (eof) {
            return;
        }

        {
            boost::lock_guard<boost::mutex> lock(input_mutex);
            input.push(std::move(packet));
        }

        input_cond.notify_all();
    }

    std::shared_ptr<AVFrame> pop()
    {
        std::shared_ptr<AVFrame> frame;

        {
            boost::lock_guard<boost::mutex> lock(output_mutex);

            if (!output.empty()) {
                frame = std::move(output.front());
                output.pop();
            }
        }

        if (frame) {
            output_cond.notify_all();
        } else if (eof) {
            frame = alloc_frame();
        }

        return frame;
    }
};

struct Filter
{
    std::shared_ptr<AVFilterGraph>  graph;
    AVFilterContext*                sink = nullptr;
    std::map<int, AVFilterContext*> sources;
    std::shared_ptr<AVFrame>        frame;
    bool                            eof = false;

    Filter() = default;

    Filter(std::string                    filter_spec,
           const Input&                   input,
           std::map<int, Decoder>&        streams,
           int64_t                        start_time,
           AVMediaType                    media_type,
           const core::video_format_desc& format_desc,
           bool                           audio_follows_video = false)
    {
        // ONE snapshot of the input's context for the whole construction, also handed to every
        // decoder created here: a reconnect on the read thread can replace the context at any
        // moment, and each `input->` alone would otherwise be free to see a different one.
        const auto input_ctx = input.context();
        if (!input_ctx) {
            FF_RET(AVERROR(EINVAL), "Filter: input has no format context");
        }

        if (media_type == AVMEDIA_TYPE_VIDEO) {
            if (filter_spec.empty()) {
                filter_spec = "null";
            }

            auto deint = u8(
                env::properties().get<std::wstring>(L"configuration.ffmpeg.producer.auto-deinterlace", L"interlaced"));

            if (deint != "none") {
                filter_spec += (boost::format(",bwdif=mode=send_field:parity=auto:deint=%s") % deint).str();
            }

            filter_spec += (boost::format(",fps=fps=%d/%d:start_time=%f") %
                            (format_desc.framerate.numerator() * format_desc.field_count) %
                            format_desc.framerate.denominator() % (static_cast<double>(start_time) / AV_TIME_BASE))
                               .str();
        } else if (media_type == AVMEDIA_TYPE_AUDIO) {
            if (filter_spec.empty()) {
                filter_spec = "anull";
            }

            // Find first audio stream to get a time_base for the first_pts calculation
            AVRational tb = {1, format_desc.audio_sample_rate};
            for (auto n = 0U; n < input_ctx->nb_streams; ++n) {
                const auto st = input_ctx->streams[n];
#if FFMPEG_NEW_CHANNEL_LAYOUT
                const auto codec_channels = st->codecpar->ch_layout.nb_channels;
#else
                const auto codec_channels = st->codecpar->channels;
#endif
                if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && codec_channels > 0) {
                    tb = {1, st->codecpar->sample_rate};
                    break;
                }
            }
            if (audio_follows_video) {
                // El audio sigue al vídeo (ver AVProducer::Impl::audio_follows_video_): aresample solo
                // convierte formato y frecuencia. Sin async ni first_pts no compensa nada por marcas de
                // tiempo, así que un hueco o un salto de pts nunca se convierte en silencio reservado.
                filter_spec += (boost::format(",aresample=osr=%d") % format_desc.audio_sample_rate).str();
            } else {
                filter_spec += (boost::format(",aresample=async=1000:first_pts=%d:min_comp=0.01:osr=%d,"
                                              "asetnsamples=n=1024:p=0") %
                                av_rescale_q(start_time, TIME_BASE_Q, tb) % format_desc.audio_sample_rate)
                                   .str();
            }
        }

        AVFilterInOut* outputs = nullptr;
        AVFilterInOut* inputs  = nullptr;

        CASPAR_SCOPE_EXIT
        {
            avfilter_inout_free(&inputs);
            avfilter_inout_free(&outputs);
        };

        int video_input_count = 0;
        int audio_input_count = 0;
        {
            auto graph2 = avfilter_graph_alloc();
            if (!graph2) {
                FF_RET(AVERROR(ENOMEM), "avfilter_graph_alloc");
            }
            // Ver la nota de nb_threads en el grafo real, más abajo.
            graph2->nb_threads = 1;

            CASPAR_SCOPE_EXIT
            {
                avfilter_graph_free(&graph2);
                avfilter_inout_free(&inputs);
                avfilter_inout_free(&outputs);
            };

            FF(avfilter_graph_parse2(graph2, filter_spec.c_str(), &inputs, &outputs));

            for (auto cur = inputs; cur; cur = cur->next) {
                const auto type = avfilter_pad_get_type(cur->filter_ctx->input_pads, cur->pad_idx);
                if (type == AVMEDIA_TYPE_VIDEO) {
                    video_input_count += 1;
                } else if (type == AVMEDIA_TYPE_AUDIO) {
                    audio_input_count += 1;
                }
            }
        }

        std::vector<AVStream*> av_streams;
        for (auto n = 0U; n < input_ctx->nb_streams; ++n) {
            const auto st = input_ctx->streams[n];

#if FFMPEG_NEW_CHANNEL_LAYOUT
            const auto codec_channels = st->codecpar->ch_layout.nb_channels;
#else
            const auto codec_channels = st->codecpar->channels;
#endif
            if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && codec_channels == 0) {
                continue;
            }

            auto disposition = st->disposition;
            if (!disposition || disposition == AV_DISPOSITION_DEFAULT) {
                av_streams.push_back(st);
            }
        }

        if (audio_input_count == 1) {
            auto count = std::count_if(av_streams.begin(), av_streams.end(), [](auto s) {
                return s->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
            });

            // TODO (fix) Use some form of stream meta data to do this.
            // https://github.com/CasparCG/server/issues/833
            if (count > 1) {
                filter_spec = (boost::format("amerge=inputs=%d,") % count).str() + filter_spec;
            }
        }

        if (video_input_count == 1) {
            std::stable_sort(av_streams.begin(), av_streams.end(), [](auto lhs, auto rhs) {
                return lhs->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && lhs->codecpar->height > rhs->codecpar->height;
            });

            std::vector<AVStream*> video_av_streams;
            std::copy_if(av_streams.begin(), av_streams.end(), std::back_inserter(video_av_streams), [](auto s) {
                return s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
            });

            // TODO (fix) Use some form of stream meta data to do this.
            // https://github.com/CasparCG/server/issues/832
            if (video_av_streams.size() >= 2 &&
                video_av_streams[0]->codecpar->height == video_av_streams[1]->codecpar->height) {
                filter_spec = "alphamerge," + filter_spec;
            }
        }

        graph = std::shared_ptr<AVFilterGraph>(avfilter_graph_alloc(),
                                               [](AVFilterGraph* ptr) { avfilter_graph_free(&ptr); });

        if (!graph) {
            FF_RET(AVERROR(ENOMEM), "avfilter_graph_alloc");
        }

        // nb_threads = 1 ANTES de crear el primer filtro (parse2): con el valor por defecto (0)
        // libavfilter abre un pool de hilos de slice de ~av_cpu_count() hilos por grafo, y aquí hay
        // dos grafos por capa (vídeo y audio) más el grafo de sondeo de arriba en cada reset().
        // Ninguno de estos filtros (null, fps, amerge, aresample, asetnsamples) usa threading por
        // slice: eran ~16 hilos ociosos por capa en un host de 8 CPUs (~256 en un 4x4, ~1500 en uno
        // de 48), creados y destruidos además en cada PLAY/discontinuidad.
        graph->nb_threads = 1;

        FF(avfilter_graph_parse2(graph.get(), filter_spec.c_str(), &inputs, &outputs));

        // inputs
        {
            for (auto cur = inputs; cur; cur = cur->next) {
                const auto type = avfilter_pad_get_type(cur->filter_ctx->input_pads, cur->pad_idx);
                if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO) {
                    CASPAR_THROW_EXCEPTION(ffmpeg_error_t() << boost::errinfo_errno(EINVAL)
                                                            << msg_info_t("only video and audio filters supported"));
                }

                unsigned index = 0;

                // TODO find stream based on link name
                while (true) {
                    if (index == av_streams.size()) {
                        graph = nullptr;
                        return;
                    }
                    if (av_streams.at(index)->codecpar->codec_type == type &&
                        sources.find(static_cast<int>(index)) == sources.end()) {
                        break;
                    }
                    index++;
                }

                index = av_streams.at(index)->index;

                auto it = streams.find(index);
                if (it == streams.end()) {
                    it = streams
                             .emplace(std::piecewise_construct,
                                      std::forward_as_tuple(index),
                                      std::forward_as_tuple(input_ctx->streams[index], input_ctx))
                             .first;
                }

                auto st = it->second.ctx;

                if (st->codec_type == AVMEDIA_TYPE_VIDEO) {
                    auto args = (boost::format("video_size=%dx%d:pix_fmt=%d:time_base=%d/%d") % st->width % st->height %
                                 st->pix_fmt % st->pkt_timebase.num % st->pkt_timebase.den)
                                    .str();
                    auto name = (boost::format("in_%d") % index).str();

                    if (st->sample_aspect_ratio.num > 0 && st->sample_aspect_ratio.den > 0) {
                        args +=
                            (boost::format(":sar=%d/%d") % st->sample_aspect_ratio.num % st->sample_aspect_ratio.den)
                                .str();
                    }

                    if (st->framerate.num > 0 && st->framerate.den > 0) {
                        args += (boost::format(":frame_rate=%d/%d") % st->framerate.num % st->framerate.den).str();
                    }

                    AVFilterContext* source = nullptr;
                    FF(avfilter_graph_create_filter(
                        &source, avfilter_get_by_name("buffer"), name.c_str(), args.c_str(), nullptr, graph.get()));
                    FF(avfilter_link(source, 0, cur->filter_ctx, cur->pad_idx));
                    sources.emplace(index, source);
                } else if (st->codec_type == AVMEDIA_TYPE_AUDIO) {
#if FFMPEG_NEW_CHANNEL_LAYOUT
                    char channel_layout[128];
                    FF(av_channel_layout_describe(&st->ch_layout, channel_layout, sizeof(channel_layout)));
#else
                    const auto channel_layout = st->channel_layout;
#endif

                    auto args = (boost::format("time_base=%d/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%#x") %
                                 st->pkt_timebase.num % st->pkt_timebase.den % st->sample_rate %
                                 av_get_sample_fmt_name(st->sample_fmt) % channel_layout)
                                    .str();
                    auto name = (boost::format("in_%d") % index).str();

                    AVFilterContext* source = nullptr;
                    FF(avfilter_graph_create_filter(
                        &source, avfilter_get_by_name("abuffer"), name.c_str(), args.c_str(), nullptr, graph.get()));
                    FF(avfilter_link(source, 0, cur->filter_ctx, cur->pad_idx));
                    sources.emplace(index, source);
                } else {
                    CASPAR_THROW_EXCEPTION(ffmpeg_error_t() << boost::errinfo_errno(EINVAL)
                                                            << msg_info_t("invalid filter input media type"));
                }
            }
        }

        // FFmpeg 8 removed the buffersink's list options (pix_fmts, sample_fmts, sample_rates): set
        // through av_opt_set_int_list they fail with EINVAL, so on FFmpeg 8 every PLAY and every
        // STREAM/FILE output failed at graph construction (measured: titania built against 8.1.2).
        // The sink is allocated, given the array options, then initialised -- upstream 480e9b00e
        // (#1715). Below FFmpeg 8 the code is exactly what it was.
        if (media_type == AVMEDIA_TYPE_VIDEO) {
#if LIBAVUTIL_VERSION_MAJOR >= 60
            sink = FFMEM(avfilter_graph_alloc_filter(graph.get(), avfilter_get_by_name("buffersink"), "out"));
#else
            FF(avfilter_graph_create_filter(
                &sink, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, graph.get()));
#endif

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4245)
#endif
            const AVPixelFormat pix_fmts[] = {AV_PIX_FMT_RGB24,
                                              AV_PIX_FMT_BGR24,
                                              AV_PIX_FMT_BGRA,
                                              AV_PIX_FMT_ARGB,
                                              AV_PIX_FMT_RGBA,
                                              AV_PIX_FMT_ABGR,
                                              AV_PIX_FMT_YUV444P,
                                              AV_PIX_FMT_YUV444P10,
                                              AV_PIX_FMT_YUV444P12,
                                              AV_PIX_FMT_YUV422P,
                                              AV_PIX_FMT_YUV422P10,
                                              AV_PIX_FMT_YUV422P12,
                                              AV_PIX_FMT_YUV420P,
                                              AV_PIX_FMT_YUV420P10,
                                              AV_PIX_FMT_YUV420P12,
                                              AV_PIX_FMT_YUV410P,
                                              AV_PIX_FMT_YUVA444P,
                                              AV_PIX_FMT_YUVA422P,
                                              AV_PIX_FMT_YUVA420P,
                                              AV_PIX_FMT_UYVY422,
                                              // bwdif needs planar rgb
                                              AV_PIX_FMT_GBRP,
                                              AV_PIX_FMT_GBRP10,
                                              AV_PIX_FMT_GBRP12,
                                              AV_PIX_FMT_GBRP16,
                                              AV_PIX_FMT_GBRAP,
                                              AV_PIX_FMT_GBRAP16,
                                              AV_PIX_FMT_NONE};
#if LIBAVUTIL_VERSION_MAJOR >= 60
            FF(av_opt_set_array(sink, "pixel_formats", AV_OPT_SEARCH_CHILDREN | AV_OPT_ARRAY_REPLACE, 0,
                                static_cast<unsigned>(std::size(pix_fmts) - 1), AV_OPT_TYPE_PIXEL_FMT, pix_fmts));
#else
            FF(av_opt_set_int_list(sink, "pix_fmts", pix_fmts, -1, AV_OPT_SEARCH_CHILDREN));
#endif
#ifdef _MSC_VER
#pragma warning(pop)
#endif
        } else if (media_type == AVMEDIA_TYPE_AUDIO) {
#if LIBAVUTIL_VERSION_MAJOR >= 60
            sink = FFMEM(avfilter_graph_alloc_filter(graph.get(), avfilter_get_by_name("abuffersink"), "out"));
#else
            FF(avfilter_graph_create_filter(
                &sink, avfilter_get_by_name("abuffersink"), "out", nullptr, nullptr, graph.get()));
#endif
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4245)
#endif
            const AVSampleFormat sample_fmts[]  = {AV_SAMPLE_FMT_S32, AV_SAMPLE_FMT_NONE};
            const int            sample_rates[] = {format_desc.audio_sample_rate, -1};
#if LIBAVUTIL_VERSION_MAJOR >= 60
            FF(av_opt_set_int(sink, "all_channel_counts", 1, AV_OPT_SEARCH_CHILDREN));
            FF(av_opt_set_array(sink, "sample_formats", AV_OPT_SEARCH_CHILDREN | AV_OPT_ARRAY_REPLACE, 0,
                                static_cast<unsigned>(std::size(sample_fmts) - 1), AV_OPT_TYPE_SAMPLE_FMT,
                                sample_fmts));
            FF(av_opt_set_array(sink, "samplerates", AV_OPT_SEARCH_CHILDREN | AV_OPT_ARRAY_REPLACE, 0,
                                static_cast<unsigned>(std::size(sample_rates) - 1), AV_OPT_TYPE_INT, sample_rates));
#else
            FF(av_opt_set_int_list(sink, "sample_fmts", sample_fmts, -1, AV_OPT_SEARCH_CHILDREN));

            FF(av_opt_set_int(sink, "all_channel_counts", 1, AV_OPT_SEARCH_CHILDREN));

            FF(av_opt_set_int_list(sink, "sample_rates", sample_rates, -1, AV_OPT_SEARCH_CHILDREN));
#endif
#ifdef _MSC_VER
#pragma warning(pop)
#endif
        } else {
            CASPAR_THROW_EXCEPTION(ffmpeg_error_t()
                                   << boost::errinfo_errno(EINVAL) << msg_info_t("invalid output media type"));
        }

#if LIBAVUTIL_VERSION_MAJOR >= 60
        FF(avfilter_init_str(sink, nullptr));
#endif

        // output
        {
            const auto cur = outputs;

            if (!cur || cur->next) {
                CASPAR_THROW_EXCEPTION(ffmpeg_error_t() << boost::errinfo_errno(EINVAL)
                                                        << msg_info_t("invalid filter graph output count"));
            }

            if (avfilter_pad_get_type(cur->filter_ctx->output_pads, cur->pad_idx) != media_type) {
                CASPAR_THROW_EXCEPTION(ffmpeg_error_t() << boost::errinfo_errno(EINVAL)
                                                        << msg_info_t("invalid filter output media type"));
            }

            FF(avfilter_link(cur->filter_ctx, cur->pad_idx, sink, 0));
        }

        FF(avfilter_graph_config(graph.get(), nullptr));

        CASPAR_LOG(debug) << avfilter_graph_dump(graph.get(), nullptr);
    }

    bool operator()(int nb_samples = -1)
    {
        if (frame || eof) {
            return false;
        }

        if (!sink || sources.empty()) {
            eof   = true;
            frame = nullptr;
            return true;
        }

        auto av_frame = alloc_frame();
        auto ret      = nb_samples >= 0 ? av_buffersink_get_samples(sink, av_frame.get(), nb_samples)
                                        : av_buffersink_get_frame(sink, av_frame.get());

        if (ret == AVERROR(EAGAIN)) {
            return false;
        }
        if (ret == AVERROR_EOF) {
            eof   = true;
            frame = nullptr;
            return true;
        }
        FF_RET(ret, "av_buffersink_get_frame");
        frame = std::move(av_frame);
        return true;
    }
};

struct AVProducer::Impl
{
    caspar::core::monitor::state state_;
    mutable boost::mutex         state_mutex_;

    spl::shared_ptr<diagnostics::graph> graph_;

    const std::shared_ptr<core::frame_factory> frame_factory_;
    const core::video_format_desc              format_desc_;
    const AVRational                           format_tb_;
    const std::string                          name_;
    const std::string                          path_;

    Input                  input_;
    std::map<int, Decoder> decoders_;
    Filter                 video_filter_;
    Filter                 audio_filter_;

    std::map<int, std::vector<AVFilterContext*>> sources_;

    /// Línea de tiempo de cada pista de audio a la entrada de `audio_filter_` (ver `align_audio`).
    struct AudioTimeline
    {
        int64_t next   = AV_NOPTS_VALUE; // pts esperado de la siguiente muestra (time_base de la pista)
        int64_t offset = 0;              // corrección acumulada que se suma a los pts de origen
    };
    std::map<int, AudioTimeline> audio_timelines_;
    int64_t                      audio_seed_         = AV_NOPTS_VALUE; // start_time del último reset()
    int64_t                      audio_realignments_ = 0;

    /// Tope del relleno de aresample (ver run()): hasta dónde se le ha dado audio a `audio_filter_`
    /// desde el último reset(), en AV_TIME_BASE; y cuántas veces se ha tenido que reconstruir.
    int64_t audio_in_end_         = AV_NOPTS_VALUE;
    int64_t audio_padding_resets_ = 0;

    /// ── EL AUDIO SIGUE AL VÍDEO (2026-12-01, `configuration.ffmpeg.producer.audio-follows-video`) ──
    /// En Mosaic se monitoriza vídeo; el audio es secundario y no puede desestabilizar nada. Con la
    /// opción activa el vídeo marca el ritmo: cada frame sale en cuanto hay vídeo, con el audio que
    /// haya en `audio_fifo_` en ese momento. Si falta, ese frame lleva silencio (solo su cadencia, no el
    /// hueco); si sobra más de audio_max_queue_s_, se descarta lo más antiguo. Los pts del audio no se
    /// usan: saltos, vueltas de 33 bits o desfases del origen no pueden reservar memoria ni parar el
    /// vídeo. Memoria acotada por diseño: como mucho audio_max_queue_s_ de audio por capa. A cambio la
    /// sincronía labial es la mejor posible (el orden de llegada), con un error de hasta ese margen
    /// tras un corte de audio. Activada por defecto; desactivada = comportamiento anterior, exactamente.
    const double                        audio_max_queue_s_  = 0.5;
    bool                                audio_follows_video_ = false;
    std::shared_ptr<AVAudioFifo>        audio_fifo_;
    int                                 audio_fifo_channels_ = 0;
    std::atomic<int64_t>                audio_silence_frames_{0};   // frames que salieron con silencio (todo o parte)
    std::atomic<int64_t>                audio_dropped_samples_{0};  // muestras descartadas por exceso de cola
    std::atomic<int64_t>                audio_queue_samples_{0};    // tamaño actual de la cola (para INFO)
    std::atomic<int64_t>                audio_packets_dropped_{0};  // paquetes de audio perdidos con su decodificador lleno

    std::atomic<int64_t> start_{AV_NOPTS_VALUE};
    std::atomic<int64_t> duration_{AV_NOPTS_VALUE};
    std::atomic<int64_t> input_duration_{AV_NOPTS_VALUE};
    // Cache de input_->start_time para exponerla desde update_state() (hilo del monitor/OSC, no el
    // hilo de decodificacion que es el unico dueno de input_ - ver input_duration_ justo arriba,
    // mismo motivo). Leer input_-> directamente desde update_state() es una carrera de datos con
    // los reconnects internos de Input (Input::internal_reset()), mas probable con varias señales
    // UDP en vivo a la vez - causaba un SIGSEGV intermitente.
    std::atomic<int64_t> origin_start_time_{AV_NOPTS_VALUE};
    std::atomic<int64_t> seek_{AV_NOPTS_VALUE};
    std::atomic<bool>    loop_{false};

    std::string afilter_;
    std::string vfilter_;

    int                              seekable_ = 2;
    core::frame_geometry::scale_mode scale_mode_;
    int64_t                          frame_count_    = 0;
    bool                             frame_flush_    = true;
    int64_t                          frame_time_     = AV_NOPTS_VALUE;
    int64_t                          frame_duration_ = AV_NOPTS_VALUE;
    core::draw_frame                 frame_;

    std::deque<Frame>         buffer_;
    mutable boost::mutex      buffer_mutex_;
    boost::condition_variable buffer_cond_;
    std::atomic<bool>         buffer_eof_{false};
    int                       buffer_capacity_ = static_cast<int>(format_desc_.fps) / 4;

    int latency_ = 0;

    // ── Rate governor ──────────────────────────────────────────────────────────────────
    // Twenty encoders and the host each run a free crystal, and nothing locks them together.
    // A source fractionally FASTER than the channel fills `buffer_`, parks the producer thread
    // on `buffer_cond_`, back-pressures the demuxer and eventually overflows the socket --
    // packet loss and macroblocking, not a clean drop. A source fractionally SLOWER starves,
    // and each starve costs a frame of latency that is never given back, because underflow
    // repeats without consuming.
    //
    // So the system can currently only repeat or corrupt; it has no way to DROP. The governor
    // adds that one missing direction, and reports the offset it is correcting for, in ppm,
    // which is the number that identifies which encoder is actually at fault.
    //
    // Deliberately NOT timestamp-based: `vf_fps` replaces every PTS with a counter
    // (`libavfilter/vf_fps.c:305`), so downstream timestamps carry no source timing at all and
    // scheduling on them would be `pop_front()` in disguise.
    bool   governor_enabled_ = false;
    int    governor_target_  = 4;
    int    governor_band_    = 2;
    int    governor_min_gap_ = 25;
    double occupancy_avg_    = 0.0;
    bool   occupancy_primed_ = false;

    int64_t ticks_            = 0;
    int64_t drops_            = 0;
    int64_t repeats_          = 0;
    int64_t discontinuities_  = 0;

    /// Set by schedule() when the filter graph refuses a frame (in-band change of size, format or
    /// rate); consumed by run(), which rebuilds the graph. Producer thread only.
    bool filters_stale_ = false;

    /// The video decoder's latest SOURCE timestamp, mirrored by the producer thread for
    /// update_state(). update_state() runs on the channel and AMCP threads, and used to walk
    /// `decoders_` -- a std::map the producer thread clears and erases from -- to read it.
    std::atomic<int64_t> video_source_time_{AV_NOPTS_VALUE};
    int64_t last_correction_  = 0;

    /// Mirror of `buffer_.size()`, published under `buffer_mutex_` and read without it.
    ///
    /// `update_state()` runs from a `CASPAR_SCOPE_EXIT` in several functions, some of which
    /// hold `buffer_mutex_`; `boost::mutex` is not recursive, so reading the deque there could
    /// deadlock depending on declaration order. An atomic sidesteps the question entirely.
    std::atomic<int64_t> buffer_size_{0};

    boost::thread thread_;

    Impl(std::shared_ptr<core::frame_factory> frame_factory,
         core::video_format_desc              format_desc,
         std::string                          name,
         std::string                          path,
         std::string                          vfilter,
         std::string                          afilter,
         std::optional<int64_t>               start,
         std::optional<int64_t>               seek,
         std::optional<int64_t>               duration,
         bool                                 loop,
         int                                  seekable,
         core::frame_geometry::scale_mode     scale_mode,
         int                                  wait_ms)
        : frame_factory_(frame_factory)
        , format_desc_(format_desc)
        , format_tb_({format_desc.duration, format_desc.time_scale * format_desc.field_count})
        , name_(name)
        , path_(path)
        , input_(path, graph_, seekable >= 0 && seekable < 2 ? std::optional<bool>(false) : std::optional<bool>())
        , start_(start ? av_rescale_q(*start, format_tb_, TIME_BASE_Q) : AV_NOPTS_VALUE)
        , duration_(duration ? av_rescale_q(*duration, format_tb_, TIME_BASE_Q) : AV_NOPTS_VALUE)
        , loop_(loop)
        , afilter_(afilter)
        , vfilter_(vfilter)
        , seekable_(seekable)
        , scale_mode_(scale_mode)
    {
        diagnostics::register_graph(graph_);
        graph_->set_color("underflow", diagnostics::color(0.6f, 0.3f, 0.9f));
        graph_->set_color("frame-time", diagnostics::color(0.0f, 1.0f, 0.0f));
        graph_->set_color("decode-time", diagnostics::color(0.0f, 1.0f, 1.0f));
        graph_->set_color("buffer", diagnostics::color(1.0f, 1.0f, 0.0f));
        graph_->set_color("drop", diagnostics::color(1.0f, 0.3f, 0.0f));
        graph_->set_color("discontinuity", diagnostics::color(1.0f, 0.0f, 1.0f));

        // Same read-at-point-of-use pattern the module already uses for `threads` and
        // `auto-deinterlace`; no plumbing, and absent config means today's behaviour exactly.
        governor_enabled_    = env::properties().get(L"configuration.ffmpeg.producer.sync.enabled", false);
        // Activada por defecto (01/12/2026, decisión del responsable de Mosaic): el vídeo manda. Para
        // volver al comportamiento anterior, <audio-follows-video>false</audio-follows-video>.
        audio_follows_video_ = env::properties().get(L"configuration.ffmpeg.producer.audio-follows-video", true);
        governor_target_ =
            std::max(1, env::properties().get(L"configuration.ffmpeg.producer.sync.target-frames", 4));
        governor_band_ =
            std::max(1, env::properties().get(L"configuration.ffmpeg.producer.sync.deadband-frames", 2));
        governor_min_gap_ =
            std::max(1, env::properties().get(L"configuration.ffmpeg.producer.sync.min-interval-frames", 25));

        // The governor needs headroom ABOVE its target or it can never see "too full" -- and
        // the producer thread parking on `buffer_cond_` is what causes packet loss on a fast
        // feed, which is the failure the governor exists to prevent.
        if (governor_enabled_) {
            buffer_capacity_ = std::max(buffer_capacity_, governor_target_ * 3 + 2);
        }

        state_["file/name"] = u8(name_);
        state_["file/path"] = u8(path_);
        state_["loop"]      = loop;
        update_state();

        CASPAR_LOG(debug) << print() << " seekable: " << seekable_;

        // Antes de arrancar el hilo: es él quien hace el primer open.
        input_.set_wait(wait_ms);

        thread_ = boost::thread([=] {
            try {
                run(seek);
            } catch (boost::thread_interrupted&) {
                // Do nothing...
            } catch (ffmpeg::ffmpeg_error_t& ex) {
                if (auto errn = boost::get_error_info<ffmpeg_errn_info>(ex)) {
                    if (*errn == AVERROR_EXIT) {
                        return;
                    }
                }
                CASPAR_LOG_CURRENT_EXCEPTION();
            } catch (...) {
                CASPAR_LOG_CURRENT_EXCEPTION();
            }
        });
    }

    ~Impl()
    {
        input_.abort();

        try {
            if (thread_.joinable()) {
                thread_.interrupt();
                thread_.join();
            }
        } catch (boost::thread_interrupted&) {
            // Do nothing...
        }

        CASPAR_LOG(debug) << print() << " Joined";
    }

    void run(std::optional<int64_t> firstSeek)
    {
        std::vector<int> audio_cadence = format_desc_.audio_cadence;

        input_.open();
        {
            core::monitor::state streams;
            const auto           ic = input_.context(); // one context for the whole loop
            for (auto n = 0UL; n < ic->nb_streams; ++n) {
                auto st                             = ic->streams[n];
                auto framerate                      = av_guess_frame_rate(nullptr, st, nullptr);
                streams[std::to_string(n) + "/fps"] = {framerate.num, framerate.den};
            }

            boost::lock_guard<boost::mutex> lock(state_mutex_);
            state_["file/streams"] = streams;
        }

        if (input_duration_ == AV_NOPTS_VALUE) {
            input_duration_ = input_->duration;
        }

        if (origin_start_time_ == AV_NOPTS_VALUE) {
            origin_start_time_ = input_->start_time != AV_NOPTS_VALUE ? input_->start_time : 0;
        }

        {
            const auto start = start_.load();
            if (duration_ == AV_NOPTS_VALUE && input_->duration > 0) {
                if (start != AV_NOPTS_VALUE) {
                    duration_ = input_->duration - start;
                } else {
                    duration_ = input_->duration;
                }
            }

            const auto firstStart = firstSeek ? av_rescale_q(*firstSeek, format_tb_, TIME_BASE_Q) : start;
            if (firstStart != AV_NOPTS_VALUE) {
                seek_internal(firstStart);
            } else {
                reset(input_->start_time != AV_NOPTS_VALUE ? input_->start_time : 0);
            }
        }

        set_thread_name(L"[ffmpeg::av_producer]");

        boost::range::rotate(audio_cadence, std::end(audio_cadence) - 1);

        Frame frame;
        timer frame_timer;
        timer decode_timer;

        int warning_debounce = 0;

        while (!thread_.interruption_requested()) {
            {
                const auto seek = seek_.exchange(AV_NOPTS_VALUE);

                if (seek != AV_NOPTS_VALUE) {
                    seek_internal(seek);
                    frame = Frame{};
                    continue;
                }
            }

            {
                // ── Recover from a source-side timeline jump ────────────────────────────
                // A wrap, an encoder restart or a reconnect leaves `vf_fps` comparing new
                // timestamps against a counter seeded from the old ones, and it never
                // re-seeds itself -- so it drops or duplicates every frame until the
                // difference is made up. At a 33-bit wrap that is 26.5 hours of frozen tile.
                //
                // Rebuilding the filters is the existing cure: `reset()` constructs both
                // `Filter`s afresh, which re-runs `vf_fps`'s `config_props` and re-seeds its
                // counter. `seek_internal` already does exactly this for seeks; a
                // discontinuity needs the same treatment without moving the read position,
                // which for a live input is not seekable anyway.
                //
                // Three more causes take the same path (2026-11), each measured with
                // tools/test/live_input_test.py before it was fixed:
                //  * a RECONNECT also rebuilds the decoders. They used to survive it, pointing into
                //    the format context the reconnect had just freed, and configured for the old
                //    stream: an SRT sender back at another resolution left the video frozen.
                //  * a decoder that failed kDecoderRebuildAfter times in a row is replaced.
                //  * a frame the filter graph refuses (`filters_stale_`: the stream changed size,
                //    pixel format or sample rate in-band) rebuilds the graph from the decoders'
                //    current parameters. That refusal used to end the producer thread.
                const bool reconnected  = input_.take_discontinuity();
                const bool filter_stale = std::exchange(filters_stale_, false);
                bool       discontinuity = reconnected || filter_stale;
                std::vector<int> broken;
                for (auto& p : decoders_) {
                    if (p.second.take_broken()) {
                        broken.push_back(p.first);
                    }
                }
                discontinuity |= !broken.empty();
                // Where the stream is NOW, for the causes that are not a time jump: seeding the
                // rebuilt graph at the PLAY's start_time is the 2026-10-05 defect below.
                int64_t current_source_time = AV_NOPTS_VALUE;
                for (auto& p : decoders_) {
                    current_source_time = std::max(current_source_time, p.second.take_source_time());
                }
                // Earliest new-timeline timestamp among the decoders that saw the jump;
                // AV_NOPTS_VALUE when only Input reported (a real reconnect, which already
                // renews input_->start_time).
                int64_t resync_time = AV_NOPTS_VALUE;
                for (auto& p : decoders_) {
                    // Every decoder is polled, not just the first to report -- `take_` clears
                    // the flag, and leaving one set would fire a second reset next tick.
                    if (p.second.take_discontinuity()) {
                        discontinuity = true;
                        const auto t  = p.second.take_discontinuity_time();
                        if (t != AV_NOPTS_VALUE && (resync_time == AV_NOPTS_VALUE || t < resync_time)) {
                            resync_time = t;
                        }
                    }
                }
                // Recorte de atraso del docker local (Input::try_pop): sin resembrar aquí, `vf_fps`
                // rellenaría el hueco tirado repitiendo frames y el atraso seguiría igual.
                int64_t trim_time = AV_NOPTS_VALUE;
                if (input_.take_trim(trim_time)) {
                    discontinuity = true;
                    resync_time   = trim_time;
                }

                if (discontinuity) {
                    discontinuities_ += 1;
                    if (discontinuities_ == 1 || discontinuities_ % 25 == 0) {
                        // Latched: a flapping encoder must not fill the log across 20 layers.
                        CASPAR_LOG(info) << print() << " timeline discontinuity; resynchronising ("
                                         << discontinuities_ << " so far)";
                    }
                    graph_->set_tag(diagnostics::tag_severity::WARNING, "discontinuity");
                    if (reconnected) {
                        decoders_.clear();
                    } else {
                        for (const auto index : broken) {
                            CASPAR_LOG(warning) << print() << " decoder for stream " << index << " failed "
                                                << kDecoderRebuildAfter << " times in a row; replacing it";
                            decoders_.erase(index);
                        }
                    }
                    if (resync_time == AV_NOPTS_VALUE && !reconnected) {
                        resync_time = current_source_time;
                    }

                    // Not `seek_internal`: a live stream cannot seek, and asking it to would
                    // fail or reopen. Only the filter graph's notion of time is stale.
                    frame_flush_ = true;
                    // NOTA DE LA FUSION: una reconexion real (no solo un wrap de PTS) cambia
                    // input_->start_time de verdad - a diferencia del guard-once de mas arriba
                    // (poblado solo en la primera conexion), aqui SI hay que refrescar el atomic
                    // sin condicion, o file/origin_start_time y sync/source-time quedarian
                    // desincronizados entre si tras reconectar. Seguro en este hilo (el mismo que
                    // posee input_).
                    origin_start_time_ = input_->start_time != AV_NOPTS_VALUE ? input_->start_time : 0;
                    // Re-seed `vf_fps`/`aresample` where the new timeline starts. Seeding at
                    // input_->start_time (the PLAY's) made them pad the whole time since PLAY:
                    // a tile frozen for hours and "aresample: Failed to compensate for
                    // timestamp delta of <seconds since PLAY>" (mosaic1/4/6, 2026-10-05).
                    reset(resync_time != AV_NOPTS_VALUE ? resync_time
                                                        : (input_->start_time != AV_NOPTS_VALUE ? input_->start_time : 0));
                    frame = Frame{};
                    continue;
                }
            }

            {
                // TODO (perf) seek as soon as input is past duration or eof.

                auto start    = start_.load();
                auto duration = duration_.load();

                start       = start != AV_NOPTS_VALUE ? start : 0;
                auto end    = duration != AV_NOPTS_VALUE ? start + duration : INT64_MAX;
                auto time   = frame.pts != AV_NOPTS_VALUE ? frame.pts + frame.duration : 0;
                buffer_eof_ = (video_filter_.eof && audio_filter_.eof) ||
                              av_rescale_q(time, TIME_BASE_Q, format_tb_) >= av_rescale_q(end, TIME_BASE_Q, format_tb_);

                if (buffer_eof_) {
                    if (loop_ && frame_count_ > 2) {
                        frame = Frame{};
                        seek_internal(start);
                    } else {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    // TODO (fix) Limit live polling due to bugs.
                    continue;
                }
            }

            bool progress = false;
            {
                progress |= schedule();

                // Mirror the video decoder's source clock for update_state(), which must not touch
                // `decoders_` (see video_source_time_).
                for (auto& p : decoders_) {
                    if (p.second.ctx && p.second.ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
                        video_source_time_ = p.second.take_source_time();
                        break;
                    }
                }

                // Filtros en el propio hilo del producer. Antes cada pasada del bucle (cada ~5 ms con
                // fuentes en directo) mandaba el filtro de vídeo y el de audio a dos executors propios
                // de la capa y esperaba sus futures: dos idas y vueltas entre hilos por iteración y dos
                // hilos más por capa (32 en un 4x4), para filtros que aquí cuestan microsegundos (null +
                // fps sobre tiles ya escalados; aresample).
                if (!video_filter_.frame) {
                    progress |= video_filter_();
                }

                if (audio_follows_video_) {
                    // Varias vueltas alimentar -> sacar audio por frame. schedule() da a cada pista como
                    // mucho un frame por llamada y solo si su entrada al filtro lo ha pedido; con varias
                    // pistas, amerge las pide de una en una. El modo anterior compensaba dando vueltas al
                    // bucle mientras faltaba audio; aquí el bucle ya no espera al audio, y con una sola
                    // vuelta las pistas se alimentaban más despacio de lo que llegan: se llenaba su cola,
                    // se perdían paquetes y amerge no sacaba nada (mosaic1, 01/12: 24 de 44 capas, todas
                    // las de 2-4 pistas, en silencio). Solo se alimenta lo que el filtro pide, así que la
                    // memoria sigue acotada; el tope de vueltas evita girar sin fin.
                    for (int round = 0; round < 16; ++round) {
                        bool step = drain_audio_into_queue();
                        step |= schedule();
                        progress |= step;
                        if (!step) {
                            break;
                        }
                    }
                } else if (!audio_filter_.frame) {
                    progress |= audio_filter_(audio_cadence[0]);
                }
            }

            // Con el audio siguiendo al vídeo, solo se espera al vídeo.
            const bool waiting_audio = !audio_follows_video_ && !audio_filter_.frame && !audio_filter_.eof;
            if ((!video_filter_.frame && !video_filter_.eof) || waiting_audio) {
                if (!progress) {
                    if (warning_debounce++ % 500 == 100) {
                        if (!video_filter_.frame && !video_filter_.eof) {
                            CASPAR_LOG(warning) << print() << " Waiting for video frame...";
                        } else if (!audio_filter_.frame && !audio_filter_.eof) {
                            CASPAR_LOG(warning) << print() << " Waiting for audio frame...";
                        } else {
                            CASPAR_LOG(warning) << print() << " Waiting for frame...";
                        }
                    }

                    // TODO (perf): Avoid live loop.
                    std::this_thread::sleep_for(std::chrono::milliseconds(warning_debounce > 25 ? 20 : 5));
                }
                continue;
            }

            warning_debounce = 0;

            // TODO (fix)
            // if (start_ != AV_NOPTS_VALUE && frame.pts < start_) {
            //    seek_internal(start_);
            //    continue;
            //}

            const auto start_time = input_->start_time != AV_NOPTS_VALUE ? input_->start_time : 0;

            if (video_filter_.frame) {
                frame.video      = std::move(video_filter_.frame);
                const auto tb    = av_buffersink_get_time_base(video_filter_.sink);
                const auto fr    = av_buffersink_get_frame_rate(video_filter_.sink);
                frame.start_time = start_time;
                frame.pts        = av_rescale_q(frame.video->pts, tb, TIME_BASE_Q) - start_time;
                frame.duration   = av_rescale_q(1, av_inv_q(fr), TIME_BASE_Q);
            }

            if (audio_follows_video_) {
                // pts y duración del frame son los del vídeo; el audio solo aporta muestras.
                frame.audio = take_audio_for_frame(audio_cadence[0]);
            } else if (audio_filter_.frame) {
                frame.audio      = std::move(audio_filter_.frame);
                const auto tb    = av_buffersink_get_time_base(audio_filter_.sink);
                const auto sr    = av_buffersink_get_sample_rate(audio_filter_.sink);
                frame.start_time = start_time;
                frame.pts        = av_rescale_q(frame.audio->pts, tb, TIME_BASE_Q) - start_time;
                frame.duration   = av_rescale_q(frame.audio->nb_samples, {1, sr}, TIME_BASE_Q);

                // ── TOPE DEL RELLENO DE ARESAMPLE (2026-11-30) ──────────────────────────────
                // aresample (async, ver Filter) rellena con silencio cualquier hueco entre el pts
                // que recibe y el que espera, sin límite: un hueco de horas son gigas reservados de
                // golpe ("Failed to compensate for timestamp delta of 14498 s" en mosaicblg4, 30/11)
                // que la capa arrastra hasta el siguiente PLAY. align_audio cierra los huecos de la
                // entrada, pero algunos se le han escapado (39 en blg4 del 20 al 30/11, por un camino
                // aún sin identificar) y, acumulados, dejaron a CasparCG sin memoria y congelado.
                // Red de seguridad que no depende de la causa: el audio que sale del filtro no puede
                // ir más de kMaxAudioPaddingS por detrás del último que entró. Si va, es relleno: se
                // reconstruye el grafo (libera ese buffer y vuelve a sembrar en el tiempo actual del
                // origen) y queda en el log con la capa y las marcas para encontrar ese camino.
                if (audio_in_end_ != AV_NOPTS_VALUE && frame.audio->pts != AV_NOPTS_VALUE) {
                    constexpr int64_t kMaxAudioPaddingS = 5;
                    const auto        out_end           = av_rescale_q(frame.audio->pts, tb, TIME_BASE_Q) +
                                           av_rescale_q(frame.audio->nb_samples, {1, sr}, TIME_BASE_Q);
                    const auto lag = audio_in_end_ - out_end;
                    if (lag > kMaxAudioPaddingS * AV_TIME_BASE) {
                        audio_padding_resets_ += 1;
                        CASPAR_LOG(warning)
                            << print() << " audio filter " << static_cast<double>(lag) / AV_TIME_BASE
                            << " s behind its input (aresample padding); rebuilding filters ("
                            << audio_padding_resets_ << " so far) | in_end="
                            << static_cast<double>(audio_in_end_) / AV_TIME_BASE
                            << " out_end=" << static_cast<double>(out_end) / AV_TIME_BASE << " seed="
                            << (audio_seed_ != AV_NOPTS_VALUE ? static_cast<double>(audio_seed_) / AV_TIME_BASE : -1.0)
                            << " start_time=" << static_cast<double>(start_time) / AV_TIME_BASE
                            << " realignments=" << audio_realignments_ << " discontinuities=" << discontinuities_;
                        filters_stale_ = true;
                        audio_in_end_  = AV_NOPTS_VALUE;
                    }
                }
            }

            frame.frame = core::draw_frame(
                make_frame(this, *frame_factory_, frame.video, frame.audio, get_color_space(frame.video), scale_mode_));
            frame.frame_count = frame_count_++;

            graph_->set_value("decode-time", decode_timer.elapsed() * format_desc_.fps * 0.5);

            {
                boost::unique_lock<boost::mutex> buffer_lock(buffer_mutex_);
                buffer_cond_.wait(buffer_lock, [&] { return buffer_.size() < buffer_capacity_; });
                if (seek_ == AV_NOPTS_VALUE) {
                    buffer_.push_back(frame);
                }
                buffer_size_ = static_cast<int64_t>(buffer_.size());
            }

            if (format_desc_.field_count != 2 || frame_count_ % 2 == 1) {
                // Update the frame-time every other frame when interlaced
                graph_->set_value("frame-time", frame_timer.elapsed() * format_desc_.hz * 0.5);
                frame_timer.restart();
            }

            decode_timer.restart();

            graph_->set_value("buffer", static_cast<double>(buffer_.size()) / static_cast<double>(buffer_capacity_));

            boost::range::rotate(audio_cadence, std::end(audio_cadence) - 1);
        }
    }

    void update_state()
    {
        graph_->set_text(u16(print()));
        boost::lock_guard<boost::mutex> lock(state_mutex_);
        state_["file/clip"] = {start().value_or(0) / format_desc_.fps, duration().value_or(0) / format_desc_.fps};
        state_["file/time"] = {time() / format_desc_.fps, file_duration().value_or(0) / format_desc_.fps};
        state_["loop"]      = loop_;
        // file/time ya resta input_->start_time (el instante en que ESTE producer concreto vio su
        // primer paquete al conectar) antes de exponerse — necesario para comparar de verdad el
        // PTS de dos producers distintos (p.ej. Main/Backup), que normalizan cada uno desde su
        // propio start_time. Exponer también ese offset permite reconstruir el PTS absoluto de
        // origen como file/time + file/origin_start_time, sin ambigüedad. Se lee del atomic
        // origin_start_time_ (cacheado en run(), hilo de decodificacion) en vez de input_->
        // directamente - ver comentario junto a la declaracion del atomic.
        const auto origin_start_time     = origin_start_time_.load();
        state_["file/origin_start_time"] = static_cast<double>(origin_start_time != AV_NOPTS_VALUE ? origin_start_time : 0) / AV_TIME_BASE;

        // ── Ship the measurement, whether or not the governor is on ─────────────────────
        // These are useful precisely when the correction is DISABLED: they say how far each
        // encoder's clock is from the channel's, so a site can be diagnosed before anything
        // is changed. Turning the governor on without this data first would be guessing.
        state_["sync/mode"]            = governor_enabled_ ? std::string("governed") : std::string("passive");
        // Published because a timestamp source that changes silently is the worst kind: every
        // sync/* number below means something different depending on it. Read here rather than
        // passed from Input, since only live inputs actually apply it -- see av_input.cpp.
        state_["sync/timestamps"] =
            env::properties().get(L"configuration.ffmpeg.producer.sync.wallclock-timestamps", false)
                ? std::string("wallclock")
                : std::string("source");
        state_["sync/repeats"]         = repeats_;
        state_["sync/drops"]           = drops_;
        state_["sync/discontinuities"] = discontinuities_;
        state_["sync/reconnects"]      = input_.reconnects();

        state_["audio/follows-video"] = audio_follows_video_;
        if (audio_follows_video_) {
            state_["audio/silence-frames"]  = audio_silence_frames_.load();
            state_["audio/dropped-samples"] = audio_dropped_samples_.load();
            state_["audio/dropped-packets"] = audio_packets_dropped_.load();
            state_["audio/queue-ms"] =
                static_cast<double>(audio_queue_samples_.load()) * 1000.0 / format_desc_.audio_sample_rate;
        }

        // **The ratchet, named.** Every repeat adds a frame of latency and every drop removes
        // one, so this is the accumulated slip in frames. Flat means governed; climbing means
        // the feed is slipping and nothing is giving the frames back. This single number is
        // what the whole exercise is about.
        state_["sync/net-slip-frames"] = repeats_ - drops_;

        // ── The source clock, and how far the presented one has drifted from it ─────────
        // `file/time` above is derived from the filter graph's output, so it counts frames
        // PRESENTED. `vf_fps` replaces the stream timestamp with its own counter
        // (`vf_fps.c:305`), which means the two agree while nothing is dropped and part company
        // silently when something is -- and there was previously no way to observe that from
        // outside. `sync/source-time` is the stream's own clock, normalised the same way as
        // `file/time` so the two are directly comparable, and `sync/graph-slip-frames` is their
        // difference in frames.
        //
        // A non-zero, growing `graph-slip-frames` means the graph is dropping or duplicating
        // against the source: the failure that presents as a frozen tile with a healthy buffer.
        // For two feeds off ONE encoder -- a main/backup pair -- `source-time` is directly
        // comparable between layers, which `file/time` is not, because each producer normalises
        // against its own `input_->start_time`.
        {
            const int64_t src = video_source_time_.load();

            // NOTA DE LA FUSION: el PR original leia esto via `input_.operator->()` (→
            // `ic_.get()` sin bloquear `ic_mutex_`, ver av_input.h/cpp) directamente aqui, en
            // update_state() - que corre en el hilo del mixer/canal (ver el CASPAR_SCOPE_EXIT en
            // next_frame()/prev_frame()), NO en el hilo de decodificacion que es el unico dueno
            // de `input_`. Es la misma carrera de datos que origin_start_time_ (arriba) ya evita
            // cacheando en un atomic poblado en run(); reutilizamos ese mismo atomic aqui en vez
            // de repetir el acceso inseguro.
            const auto start_time = origin_start_time_.load();
            if (src != AV_NOPTS_VALUE && start_time != AV_NOPTS_VALUE) {
                const auto normalised = src - start_time;
                state_["sync/source-time"] = normalised / static_cast<double>(AV_TIME_BASE);
                state_["sync/graph-slip-frames"] =
                    static_cast<int64_t>(std::llround((normalised - frame_time_) /
                                                      static_cast<double>(frame_duration_ > 0 ? frame_duration_ : 1)));
            } else {
                // Said explicitly rather than omitted: a missing field reads as a broken
                // exporter, and "this stream carries no usable timestamps" is a real answer.
                state_["sync/source-time"]       = -1.0;
                state_["sync/graph-slip-frames"] = 0;
            }
        }

        // The offset the governor is correcting for, in parts per million -- i.e. how far this
        // encoder's crystal is from the host's. Identifies WHICH encoder to fix, rather than
        // papering over all twenty.
        state_["sync/offset-ppm"] = ticks_ > 0 ? (static_cast<double>(drops_ - repeats_) / ticks_) * 1e6 : 0.0;

        state_["sync/buffer"]        = buffer_size_.load();
        state_["sync/buffer-avg"]    = occupancy_avg_;
        state_["sync/buffer-target"] = static_cast<int64_t>(governor_target_);
    }

    core::draw_frame prev_frame(const core::video_field field)
    {
        CASPAR_SCOPE_EXIT { update_state(); };

        // Don't start a new frame on the 2nd field
        if (field != core::video_field::b) {
            if (frame_flush_ || !frame_) {
                boost::lock_guard<boost::mutex> lock(buffer_mutex_);

                if (!buffer_.empty()) {
                    frame_          = buffer_[0].frame;
                    frame_time_     = buffer_[0].pts;
                    frame_duration_ = buffer_[0].duration;
                    frame_flush_    = false;
                }
            }
        }

        return core::draw_frame::still(frame_);
    }

    bool is_ready()
    {
        boost::lock_guard<boost::mutex> lock(buffer_mutex_);
        return !buffer_.empty() || frame_;
    }

    /// EWMA weight for a ~4 second time constant.
    ///
    /// Long against transport jitter, short against clock drift -- which is the whole
    /// discrimination the governor rests on. A shorter constant would chase jitter and correct
    /// constantly; a longer one would take minutes to notice a genuinely fast encoder.
    double occupancy_alpha() const { return 1.0 / std::max(1.0, format_desc_.fps * 4.0); }

    core::draw_frame next_frame(const core::video_field field)
    {
        CASPAR_SCOPE_EXIT { update_state(); };

        boost::lock_guard<boost::mutex> lock(buffer_mutex_);

        ticks_ += 1;

        // The post-flush prefill. The stock `4` is unrelated to `buffer_capacity_`, so a layer
        // resumes with 80 ms of runway inside a 240 ms ring and grazes empty on ordinary
        // jitter. Under the governor it follows the configured target instead.
        const auto prefill = governor_enabled_ ? governor_target_ : 4;

        if (buffer_.empty() || (frame_flush_ && static_cast<int>(buffer_.size()) < prefill)) {
            auto start    = start_.load();
            auto duration = duration_.load();

            start    = start != AV_NOPTS_VALUE ? start : 0;
            auto end = duration != AV_NOPTS_VALUE ? start + duration : INT64_MAX;

            if (buffer_eof_ && !frame_flush_) {
                if (frame_time_ < end && frame_duration_ != AV_NOPTS_VALUE) {
                    frame_time_ += frame_duration_;
                } else if (frame_time_ < end) {
                    frame_time_ = input_duration_;
                }
                return core::draw_frame::still(frame_);
            }
            graph_->set_tag(diagnostics::tag_severity::WARNING, "underflow");
            latency_ += 1;
            repeats_ += 1;
            // Occupancy is genuinely zero; let the average see that so the governor does not
            // decide to drop moments after a starve.
            occupancy_avg_ = occupancy_primed_ ? occupancy_avg_ * (1.0 - occupancy_alpha()) : 0.0;
            return core::draw_frame{};
        }

        // ── The governor: the one direction the pipeline is missing ─────────────────────
        // Deliberately placed AFTER the underflow branch and BEFORE the parity guard: it must
        // not run when there is nothing to serve, and a drop must not leave the wrong field at
        // the head of the buffer.
        if (governor_enabled_) {
            const auto occupancy = static_cast<double>(buffer_.size());
            const auto alpha     = occupancy_alpha();
            occupancy_avg_       = occupancy_primed_ ? occupancy_avg_ + alpha * (occupancy - occupancy_avg_) : occupancy;
            occupancy_primed_    = true;

            // Frames are dropped a whole field-pair at a time. Dropping an odd number when
            // interlaced inverts parity, and the guard below would then reject the next call
            // as an underflow -- a correction that manufactures the fault it is fixing.
            const auto step = std::max(1, format_desc_.field_count);

            const bool over      = occupancy_avg_ > (governor_target_ + governor_band_);
            const bool have_room = static_cast<int>(buffer_.size()) > governor_target_ + step;
            const bool settled   = (ticks_ - last_correction_) >= governor_min_gap_;

            if (over && have_room && settled) {
                for (int i = 0; i < step && buffer_.size() > 1; ++i) {
                    buffer_.pop_front();
                    drops_ += 1;
                }
                buffer_size_ = static_cast<int64_t>(buffer_.size());
                last_correction_ = ticks_;
                occupancy_avg_   = static_cast<double>(buffer_.size());
                buffer_cond_.notify_all();
                graph_->set_tag(diagnostics::tag_severity::INFO, "drop");
            }
        }

        if (format_desc_.field_count == 2) {
            // Check if the next frame is the correct 'field'
            auto is_field_1 = (buffer_[0].frame_count % 2) == 0;
            if ((field == core::video_field::a && !is_field_1) || (field == core::video_field::b && is_field_1)) {
                graph_->set_tag(diagnostics::tag_severity::WARNING, "underflow");
                latency_ += 1;
                return core::draw_frame{};
            }
        }

        if (latency_ != -1) {
            CASPAR_LOG(warning) << print() << " Latency: " << latency_;
            latency_ = -1;
        }

        frame_          = buffer_[0].frame;
        frame_time_     = buffer_[0].pts;
        frame_duration_ = buffer_[0].duration;
        frame_flush_    = false;

        buffer_.pop_front();
        buffer_size_ = static_cast<int64_t>(buffer_.size());
        buffer_cond_.notify_all();

        graph_->set_value("buffer", static_cast<double>(buffer_.size()) / static_cast<double>(buffer_capacity_));

        return frame_;
    }

    void seek(int64_t time)
    {
        CASPAR_SCOPE_EXIT { update_state(); };

        seek_ = av_rescale_q(time, format_tb_, TIME_BASE_Q);

        {
            boost::lock_guard<boost::mutex> lock(buffer_mutex_);
            buffer_.clear();
            buffer_size_ = 0;
            // The timeline restarts here, so the occupancy average must not carry the old
            // stream's level across -- it would make the governor correct for a condition that
            // no longer exists.
            occupancy_primed_ = false;
            occupancy_avg_    = 0.0;
            buffer_cond_.notify_all();
            graph_->set_value("buffer", static_cast<double>(buffer_.size()) / static_cast<double>(buffer_capacity_));
        }
    }

    int64_t time() const
    {
        if (frame_time_ == AV_NOPTS_VALUE) {
            // TODO (fix) How to handle NOPTS case?
            return 0;
        }

        return av_rescale_q(frame_time_, TIME_BASE_Q, format_tb_);
    }

    void loop(bool loop)
    {
        CASPAR_SCOPE_EXIT { update_state(); };

        loop_ = loop;
    }

    bool loop() const { return loop_; }

    void start(int64_t start)
    {
        CASPAR_SCOPE_EXIT { update_state(); };
        start_ = av_rescale_q(start, format_tb_, TIME_BASE_Q);
    }

    std::optional<int64_t> start() const
    {
        auto start = start_.load();
        return start != AV_NOPTS_VALUE ? av_rescale_q(start, TIME_BASE_Q, format_tb_) : std::optional<int64_t>();
    }

    void duration(int64_t duration)
    {
        CASPAR_SCOPE_EXIT { update_state(); };

        duration_ = av_rescale_q(duration, format_tb_, TIME_BASE_Q);
    }

    std::optional<int64_t> duration() const
    {
        const auto duration = duration_.load();
        if (duration == AV_NOPTS_VALUE) {
            return {};
        }
        return av_rescale_q(duration, TIME_BASE_Q, format_tb_);
    }

    std::optional<int64_t> file_duration() const
    {
        const auto input_duration = input_duration_.load();
        if (input_duration == AV_NOPTS_VALUE) {
            return {};
        }
        return av_rescale_q(input_duration, TIME_BASE_Q, format_tb_);
    }

  private:
    /// Whether `frame` has the format the buffer source `source` was configured for, read from
    /// the source's output link so there is no second copy of those parameters to drift.
    static bool matches_source(const AVFilterContext* source, const AVFrame& frame)
    {
        if (!source || source->nb_outputs < 1 || !source->outputs[0]) {
            return true;
        }
        const AVFilterLink* link = source->outputs[0];
        if (link->type == AVMEDIA_TYPE_VIDEO) {
            return frame.width == link->w && frame.height == link->h && frame.format == link->format;
        }
        if (link->type == AVMEDIA_TYPE_AUDIO) {
#if FFMPEG_NEW_CHANNEL_LAYOUT
            const bool same_channels = frame.ch_layout.nb_channels == link->ch_layout.nb_channels;
#else
            const bool same_channels = frame.channels == link->channels;
#endif
            return frame.format == link->format && frame.sample_rate == link->sample_rate && same_channels;
        }
        return true;
    }

    bool want_packet()
    {
        if (audio_follows_video_) {
            // El vídeo marca también el ritmo de lectura: el audio se vacía sin esperar y siempre
            // "pide", así que leer por él adelantaría la entrada al vídeo y acumularía paquetes de
            // vídeo sin límite en su decodificador (medido en mosaic5 el 01/12: cola de audio
            // siempre llena y un 6,6 % de audio descartado). Sin pista de vídeo, como antes.
            bool has_video = false;
            for (auto& p : decoders_) {
                if (p.second.ctx && p.second.ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
                    has_video = true;
                    if (p.second.want_packet()) {
                        return true;
                    }
                }
            }
            if (has_video) {
                return false;
            }
        }
        return std::any_of(decoders_.begin(), decoders_.end(), [](auto& p) { return p.second.want_packet(); });
    }

    bool schedule()
    {
        auto result = false;

        std::shared_ptr<AVPacket> packet;
        while (want_packet() && input_.try_pop(packet)) {
            result = true;

            if (!packet) {
                for (auto& p : decoders_) {
                    p.second.push(nullptr);
                }
            } else if (sources_.find(packet->stream_index) != sources_.end()) {
                auto it = decoders_.find(packet->stream_index);
                if (it != decoders_.end()) {
                    // TODO (fix): limit it->second.input.size()?
                    if (audio_follows_video_ && it->second.ctx && it->second.ctx->codec_type == AVMEDIA_TYPE_AUDIO &&
                        it->second.queued_packets() >= 64) {
                        // El audio es secundario: con 64 paquetes ya esperando a su decodificador, el
                        // siguiente se pierde en vez de encolarse sin límite. Normalmente no pasa: su
                        // salida se vacía sin esperar; el tope es holgado para no cortar ráfagas sanas.
                        audio_packets_dropped_ += 1;
                    } else {
                        it->second.push(std::move(packet));
                    }
                }
            }
        }

        std::vector<int> eof;

        for (auto& p : sources_) {
            auto it = decoders_.find(p.first);
            if (it == decoders_.end()) {
                continue;
            }

            auto nb_requests = 0U;
            for (auto source : p.second) {
                nb_requests = std::max(nb_requests, av_buffersrc_get_nb_failed_requests(source));
            }

            if (nb_requests == 0) {
                continue;
            }

            auto frame = it->second.pop();
            if (!frame) {
                continue;
            }

            // Con el audio siguiendo al vídeo sus pts no se usan: no hay nada que realinear.
            if (!audio_follows_video_ && frame->data[0] && frame->nb_samples > 0) {
                align_audio(p.first, it->second.time_base(), *frame);
            }

            for (auto& source : p.second) {
                if (!frame->data[0]) {
                    FF(av_buffersrc_close(source, frame->pts, 0));
                } else if (!matches_source(source, *frame)) {
                    // The stream changed size, pixel format, sample rate or channels IN-BAND (an
                    // encoder restarted on the same UDP port, a resolution switch upstream).
                    // FFmpeg 6.1's buffersrc accepts such a frame with a warning and the filter
                    // after it fails instead ("bwdif: Failed to reallocate frame"), which left the
                    // layer frozen. Drop it and let run() rebuild the graph from the decoder's
                    // current parameters.
                    filters_stale_ = true;
                    continue;
                } else {
                    // TODO (fix) Guard against overflow?
                    const auto ret = av_buffersrc_write_frame(source, frame.get());
                    if (ret == AVERROR(EINVAL)) {
                        // The graph was configured for another size, pixel format or sample rate
                        // ("Changing video frame properties on the fly is not supported"). Drop
                        // this frame and let run() rebuild the graph; throwing here ended the
                        // producer thread and froze the layer until the next PLAY.
                        filters_stale_ = true;
                        continue;
                    }
                    FF_RET(ret, "av_buffersrc_write_frame");
                    if (frame->nb_samples > 0 && frame->sample_rate > 0 && frame->pts != AV_NOPTS_VALUE) {
                        const auto end = av_rescale_q(frame->pts, it->second.time_base(), TIME_BASE_Q) +
                                         av_rescale_q(frame->nb_samples, {1, frame->sample_rate}, TIME_BASE_Q);
                        audio_in_end_ = audio_in_end_ == AV_NOPTS_VALUE ? end : std::max(audio_in_end_, end);
                    }
                }
                result = true;
            }

            // End Of File
            if (!frame->data[0]) {
                eof.push_back(p.first);
            }
        }

        for (auto index : eof) {
            sources_.erase(index);
        }

        return result;
    }

    void seek_internal(int64_t time)
    {
        time = time != AV_NOPTS_VALUE ? time : 0;
        time = time + (input_->start_time != AV_NOPTS_VALUE ? input_->start_time : 0);

        // TODO (fix) Dont seek if time is close future.
        if (seekable_) {
            input_.seek(time);
        }
        frame_flush_ = true;
        frame_count_ = 0;
        buffer_eof_  = false;

        decoders_.clear();

        // Un seek salta a otro punto del fichero: el audio en cola es de antes y ya no corresponde.
        if (audio_fifo_) {
            av_audio_fifo_reset(audio_fifo_.get());
        }

        reset(time);
    }

    int audio_frame_channels(const AVFrame& f) const
    {
#if FFMPEG_NEW_CHANNEL_LAYOUT
        return f.ch_layout.nb_channels;
#else
        return f.channels;
#endif
    }

    /// Audio que sigue al vídeo (ver audio_follows_video_): saca a `audio_fifo_` todo el audio que el
    /// filtro tenga listo, sin esperar, y recorta la cola a audio_max_queue_s_ descartando lo más
    /// antiguo. Devuelve si ha sacado algo.
    bool drain_audio_into_queue()
    {
        bool progress = false;
        // Tope de vueltas por llamada: lo que no salga ahora sale en la siguiente pasada del bucle.
        for (int i = 0; i < 64 && !audio_filter_.eof; ++i) {
            if (!audio_filter_.frame && !audio_filter_(-1)) {
                break; // EAGAIN: no hay más audio listo
            }
            progress = true;
            auto f   = std::move(audio_filter_.frame);
            if (!f || f->nb_samples <= 0) {
                continue; // fin de la pista o frame vacío
            }
            const int channels = audio_frame_channels(*f);
            if (channels <= 0) {
                continue;
            }
            if (!audio_fifo_ || audio_fifo_channels_ != channels) {
                // El sink entrega S32 entrelazado (ver Filter); un cambio de canales en la pista
                // empieza una cola nueva.
                audio_fifo_ = std::shared_ptr<AVAudioFifo>(
                    av_audio_fifo_alloc(AV_SAMPLE_FMT_S32, channels, format_desc_.audio_sample_rate),
                    [](AVAudioFifo* p) { av_audio_fifo_free(p); });
                if (!audio_fifo_) {
                    FF_RET(AVERROR(ENOMEM), "av_audio_fifo_alloc");
                }
                audio_fifo_channels_ = channels;
            }
            const auto ret =
                av_audio_fifo_write(audio_fifo_.get(), reinterpret_cast<void**>(f->data), f->nb_samples);
            FF_RET(ret, "av_audio_fifo_write");
        }

        if (audio_fifo_) {
            const int max_samples = static_cast<int>(audio_max_queue_s_ * format_desc_.audio_sample_rate);
            const int excess      = av_audio_fifo_size(audio_fifo_.get()) - max_samples;
            if (excess > 0) {
                av_audio_fifo_drain(audio_fifo_.get(), excess);
                audio_dropped_samples_ += excess;
            }
            audio_queue_samples_ = av_audio_fifo_size(audio_fifo_.get());
        }
        return progress;
    }

    /// Audio que sigue al vídeo: las `nb_samples` (cadencia de este frame) más antiguas de la cola;
    /// si no hay bastantes, el resto es silencio, solo de este frame. Sin pista de audio, sin audio
    /// (como antes).
    std::shared_ptr<AVFrame> take_audio_for_frame(int nb_samples)
    {
        if (nb_samples <= 0 || (!audio_fifo_ && audio_filter_.sources.empty())) {
            return nullptr;
        }

        const int channels = audio_fifo_ ? audio_fifo_channels_ : 2;
        auto      f        = alloc_frame();
        f->format          = AV_SAMPLE_FMT_S32;
        f->sample_rate     = format_desc_.audio_sample_rate;
        f->nb_samples      = nb_samples;
#if FFMPEG_NEW_CHANNEL_LAYOUT
        av_channel_layout_default(&f->ch_layout, channels);
#else
        f->channels       = channels;
        f->channel_layout = av_get_default_channel_layout(channels);
#endif
        FF(av_frame_get_buffer(f.get(), 0));

        int got = 0;
        if (audio_fifo_) {
            got = std::max(0, av_audio_fifo_read(audio_fifo_.get(), reinterpret_cast<void**>(f->data), nb_samples));
        }
        if (got < nb_samples) {
            av_samples_set_silence(f->data, got, nb_samples - got, channels, AV_SAMPLE_FMT_S32);
            const auto silent = ++audio_silence_frames_;
            if (silent == 1 || silent % 1500 == 0) {
                // Latched: una señal sin audio daría 25 por segundo. 1500 frames = 1 min a 25 fps.
                CASPAR_LOG(warning) << print() << " audio short for this frame (" << got << "/" << nb_samples
                                    << " samples); filled with silence, video not held (" << silent
                                    << " frames so far)";
            }
        }
        audio_queue_samples_ = audio_fifo_ ? av_audio_fifo_size(audio_fifo_.get()) : 0;
        return f;
    }

    /// Tope a la compensación de `aresample` (async=1000, ver Filter). Sin él, un hueco entre el pts
    /// de una muestra de audio y el que el filtro espera se rellena entero con silencio: con un
    /// origen cuyo audio va desfasado de su vídeo (orígenes SRT de Brasil en sportynet-mosaic,
    /// 29/10/2026: 449, 1847, 3672 y 4426 s, constantes durante horas) cada PLAY o reconexión de esa
    /// capa inyectaba ~1398 s de silencio (≈2 GB, el tope de libswresample) antes de fallar con
    /// "Failed to compensate for timestamp delta", y la capa quedaba muda mientras se vaciaba. Un
    /// desfase fijo no es un salto dentro de la pista, así que la detección del Decoder no lo ve.
    ///
    /// Por pista: si el pts se aleja más de 2 s del esperado (al principio, el start_time del filtro;
    /// después, el final de la muestra anterior), se absorbe la diferencia en un offset que se aplica
    /// a esa y a las siguientes. Por debajo de 2 s no se toca nada: los micro-cortes los sigue tapando
    /// aresample. La sincronía no depende de esto: cada frame de salida empareja vídeo y audio por
    /// orden de llegada, no por pts.
    void align_audio(int index, AVRational tb, AVFrame& frame)
    {
        if (frame.pts == AV_NOPTS_VALUE || frame.sample_rate <= 0) {
            return;
        }

        auto&      timeline = audio_timelines_[index];
        const auto expected = timeline.next != AV_NOPTS_VALUE ? timeline.next
                              : audio_seed_ != AV_NOPTS_VALUE ? av_rescale_q(audio_seed_, TIME_BASE_Q, tb)
                                                              : AV_NOPTS_VALUE;
        const auto pts      = frame.pts + timeline.offset;

        if (expected != AV_NOPTS_VALUE &&
            std::abs(pts - expected) > av_rescale_q(2 * AV_TIME_BASE, TIME_BASE_Q, tb)) {
            audio_realignments_ += 1;
            if (audio_realignments_ == 1 || audio_realignments_ % 25 == 0) {
                CASPAR_LOG(warning) << print() << " audio stream " << index << " off its timeline by "
                                    << av_q2d(tb) * static_cast<double>(pts - expected)
                                    << " s; realigning instead of padding (" << audio_realignments_ << " so far)";
            }
            timeline.offset += expected - pts;
        }

        frame.pts += timeline.offset;
        timeline.next = frame.pts + av_rescale_q(frame.nb_samples, AVRational{1, frame.sample_rate}, tb);
    }

    void reset(int64_t start_time)
    {
        // Filtros nuevos sembrados en start_time: la línea de tiempo del audio vuelve a empezar ahí.
        audio_seed_ = start_time;
        audio_timelines_.clear();
        audio_in_end_ = AV_NOPTS_VALUE;

        video_filter_ = Filter(vfilter_, input_, decoders_, start_time, AVMEDIA_TYPE_VIDEO, format_desc_);
        audio_filter_ =
            Filter(afilter_, input_, decoders_, start_time, AVMEDIA_TYPE_AUDIO, format_desc_, audio_follows_video_);

        sources_.clear();
        for (auto& p : video_filter_.sources) {
            sources_[p.first].push_back(p.second);
        }
        for (auto& p : audio_filter_.sources) {
            sources_[p.first].push_back(p.second);
        }

        std::vector<int> keys;
        // Flush unused inputs.
        for (auto& p : decoders_) {
            if (sources_.find(p.first) == sources_.end()) {
                keys.push_back(p.first);
            }
        }

        for (auto& key : keys) {
            decoders_.erase(key);
        }
    }

    std::string print() const
    {
        const int          position = std::max(static_cast<int>(time() - start().value_or(0)), 0);
        std::ostringstream str;
        str << std::fixed << std::setprecision(4) << "ffmpeg[" << name_ << "|"
            << av_q2d({position * format_tb_.num, format_tb_.den}) << "/"
            << av_q2d({static_cast<int>(duration().value_or(0LL)) * format_tb_.num, format_tb_.den}) << "]";
        return str.str();
    }
};

AVProducer::AVProducer(std::shared_ptr<core::frame_factory> frame_factory,
                       core::video_format_desc              format_desc,
                       std::string                          name,
                       std::string                          path,
                       std::optional<std::string>           vfilter,
                       std::optional<std::string>           afilter,
                       std::optional<int64_t>               start,
                       std::optional<int64_t>               seek,
                       std::optional<int64_t>               duration,
                       std::optional<bool>                  loop,
                       int                                  seekable,
                       core::frame_geometry::scale_mode     scale_mode,
                       int                                  wait_ms)
    : impl_(new Impl(std::move(frame_factory),
                     std::move(format_desc),
                     std::move(name),
                     std::move(path),
                     std::move(vfilter.value_or("")),
                     std::move(afilter.value_or("")),
                     std::move(start),
                     std::move(seek),
                     std::move(duration),
                     std::move(loop.value_or(false)),
                     seekable,
                     scale_mode,
                     wait_ms))
{
}

core::draw_frame AVProducer::next_frame(const core::video_field field)
{
    impl_->input_.mark_pulled();
    return impl_->next_frame(field);
}

core::draw_frame AVProducer::prev_frame(const core::video_field field)
{
    impl_->input_.mark_pulled();
    return impl_->prev_frame(field);
}

bool AVProducer::is_ready() { return impl_->is_ready(); }

AVProducer& AVProducer::seek(int64_t time)
{
    impl_->seek(time);
    return *this;
}

AVProducer& AVProducer::loop(bool loop)
{
    impl_->loop(loop);
    return *this;
}

bool AVProducer::loop() const { return impl_->loop(); }

AVProducer& AVProducer::start(int64_t start)
{
    impl_->start(start);
    return *this;
}

int64_t AVProducer::time() const { return impl_->time(); }

int64_t AVProducer::start() const { return impl_->start().value_or(0); }

AVProducer& AVProducer::duration(int64_t duration)
{
    impl_->duration(duration);
    return *this;
}

int64_t AVProducer::duration() const { return impl_->duration().value_or(std::numeric_limits<int64_t>::max()); }

core::monitor::state AVProducer::state() const
{
    boost::lock_guard<boost::mutex> lock(impl_->state_mutex_);
    return impl_->state_;
}

}} // namespace caspar::ffmpeg
