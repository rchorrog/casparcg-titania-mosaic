/*
 * Copyright (c) 2011 Sveriges Television AB <info@casparcg.com>
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * CasparCG is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with CasparCG. If not, see <http://www.gnu.org/licenses/>.
 *
 * Author: Robert Nagy, ronag89@gmail.com
 */

#include "ffmpeg_consumer.h"

#include "../util/av_assert.h"
#include "../util/av_util.h"

#include <common/bit_depth.h>
#include <common/diagnostics/graph.h>
#include <common/env.h>
#include <common/executor.h>
#include <common/future.h>
#include <common/memory.h>
#include <common/scope_exit.h>
#include <common/timer.h>

#include <core/consumer/channel_info.h>
#include <core/frame/frame.h>
#include <core/video_format.h>

#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>
#include <boost/format.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/regex.hpp>

#include <set>
#include <vector>

#pragma warning(push)
#pragma warning(disable : 4244)
#pragma warning(disable : 4245)
#pragma warning(disable : 4701)
#include <boost/crc.hpp>
#pragma warning(pop)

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
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <tbb/concurrent_queue.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_invoke.h>

#include <atomic>
#include <chrono>
#include <iterator>
#include <memory>
#include <optional>
#include <thread>

namespace caspar { namespace ffmpeg {

// TODO multiple output streams
// TODO multiple output files
// TODO run video filter, video encoder, audio filter, audio encoder in separate threads.
// TODO realtime with smaller buffer?

struct Stream
{
    std::shared_ptr<AVFilterGraph> graph  = nullptr;
    AVFilterContext*               sink   = nullptr;
    AVFilterContext*               source = nullptr;

    std::shared_ptr<AVCodecContext> enc = nullptr;
    AVStream*                       st  = nullptr;

    Stream(AVFormatContext*                    oc,
           std::string                         suffix,
           AVCodecID                           codec_id,
           const core::video_format_desc&      format_desc,
           bool                                realtime,
           common::bit_depth                   depth,
           std::map<std::string, std::string>& options,
           std::set<std::string>&              used_unsuffixed)
    {
        std::map<std::string, std::string> stream_options;
        std::set<std::string>              folded; // unsuffixed keys copied in; see the fold below

        {
            auto tmp = std::move(options);
            for (auto& p : tmp) {
                if (boost::algorithm::ends_with(p.first, suffix)) {
                    const auto key = p.first.substr(0, p.first.size() - suffix.size());
                    stream_options.emplace(key, std::move(p.second));
                } else {
                    options.insert(std::move(p));
                }
            }
        }

        std::string filter_spec = "";
        {
            const auto it = stream_options.find("filter");
            if (it != stream_options.end()) {
                filter_spec = std::move(it->second);
                stream_options.erase(it);
            }
        }

        auto codec = avcodec_find_encoder(codec_id);
        {
            const auto it = stream_options.find("codec");
            if (it != stream_options.end()) {
                codec = avcodec_find_encoder_by_name(it->second.c_str());
                stream_options.erase(it);
            }
        }

        if (!codec) {
            FF_RET(AVERROR(EINVAL), "avcodec_find_encoder");
        }

        // AN UNSUFFIXED CODEC OPTION GOES TO EVERY ENCODER THAT HAS IT -- the ffmpeg CLI's rule
        // (fftools/cmdutils.c, filter_codec_opts), ported from CasparVP. Only `:v`/`:a` keys used
        // to reach a stream, so `-g 10`, `-tune zerolatency`, `-crf 25` -- the spelling of the 2.5
        // CHANGELOG's own example -- fell through to the muxer and were logged as "Unused option".
        // Measured with tools/test/live_input_test.py: `-g 10` gave keyframes every 12 frames
        // (the default) instead of 10. COPIED, not moved, as the CLI does: the other stream sees it
        // too; it leaves the muxer's options only once some encoder took it. A suffixed key wins.
        {
            static const std::set<std::string> interpreted_here = {"codec", "filter", "format", "an"};
            const AVClass* generic = avcodec_get_class();
            const AVClass* priv    = codec->priv_class;
            const int      flags   = AV_OPT_FLAG_ENCODING_PARAM |
                              (codec->type == AVMEDIA_TYPE_VIDEO ? AV_OPT_FLAG_VIDEO_PARAM : AV_OPT_FLAG_AUDIO_PARAM);
            for (const auto& p : options) {
                const auto& key = p.first;
                if (p.second.empty() || key.find(':') != std::string::npos || interpreted_here.count(key) ||
                    stream_options.count(key)) {
                    continue;
                }
                if (av_opt_find(&generic, key.c_str(), nullptr, flags, AV_OPT_SEARCH_FAKE_OBJ) ||
                    (priv && av_opt_find(&priv, key.c_str(), nullptr, flags, AV_OPT_SEARCH_FAKE_OBJ))) {
                    stream_options.emplace(key, p.second);
                    folded.insert(key);
                }
            }
        }

        AVFilterInOut* outputs = nullptr;
        AVFilterInOut* inputs  = nullptr;

        CASPAR_SCOPE_EXIT
        {
            avfilter_inout_free(&inputs);
            avfilter_inout_free(&outputs);
        };

        graph = std::shared_ptr<AVFilterGraph>(avfilter_graph_alloc(),
                                               [](AVFilterGraph* ptr) { avfilter_graph_free(&ptr); });

        if (!graph) {
            FF_RET(AVERROR(ENOMEM), "avfilter_graph_alloc");
        }

        if (codec->type == AVMEDIA_TYPE_VIDEO) {
            if (filter_spec.empty()) {
                filter_spec = "null";
            }
        } else {
            if (filter_spec.empty()) {
                filter_spec = "anull";
            }
        }

        FF(avfilter_graph_parse2(graph.get(), filter_spec.c_str(), &inputs, &outputs));

        {
            auto cur = inputs;

            if (!cur || cur->next) {
                CASPAR_THROW_EXCEPTION(ffmpeg_error_t() << boost::errinfo_errno(EINVAL)
                                                        << msg_info_t("invalid filter graph input count"));
            }

            if (codec->type == AVMEDIA_TYPE_VIDEO) {
                const auto sar = boost::rational<int>(format_desc.square_width, format_desc.square_height) /
                                 boost::rational<int>(format_desc.width, format_desc.height);

                const auto pix_fmt = (depth == common::bit_depth::bit8) ? AV_PIX_FMT_BGRA : AV_PIX_FMT_BGRA64LE;

                auto args = (boost::format("video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:sar=%d/%d:frame_rate=%d/%d") %
                             format_desc.width % format_desc.height % pix_fmt % format_desc.duration %
                             (format_desc.time_scale * format_desc.field_count) % sar.numerator() % sar.denominator() %
                             (format_desc.framerate.numerator() * format_desc.field_count) %
                             format_desc.framerate.denominator())
                                .str();
                auto name = (boost::format("in_%d") % 0).str();

                FF(avfilter_graph_create_filter(
                    &source, avfilter_get_by_name("buffer"), name.c_str(), args.c_str(), nullptr, graph.get()));
                FF(avfilter_link(source, 0, cur->filter_ctx, cur->pad_idx));
            } else if (codec->type == AVMEDIA_TYPE_AUDIO) {
                auto args = (boost::format("time_base=%d/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%#x") % 1 %
                             format_desc.audio_sample_rate % format_desc.audio_sample_rate % AV_SAMPLE_FMT_S32 %
                             get_channel_layout_mask_for_channels(format_desc.audio_channels))
                                .str();
                auto name = (boost::format("in_%d") % 0).str();

                FF(avfilter_graph_create_filter(
                    &source, avfilter_get_by_name("abuffer"), name.c_str(), args.c_str(), nullptr, graph.get()));
                FF(avfilter_link(source, 0, cur->filter_ctx, cur->pad_idx));
            } else {
                CASPAR_THROW_EXCEPTION(ffmpeg_error_t() << boost::errinfo_errno(EINVAL)
                                                        << msg_info_t("invalid filter input media type"));
            }
        }

        // FFmpeg 8 removed the buffersink's list options (pix_fmts, sample_fmts, sample_rates): set
        // through av_opt_set_int_list they fail with EINVAL, so on FFmpeg 8 every PLAY and every
        // STREAM/FILE output failed at graph construction (measured: titania built against 8.1.2).
        // The sink is allocated, given the array options, then initialised -- upstream 480e9b00e
        // (#1715). Below FFmpeg 8 the code is exactly what it was.
        if (codec->type == AVMEDIA_TYPE_VIDEO) {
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
            // TODO codec->profiles
            // TODO FF(av_opt_set_int_list(sink, "framerates", codec->supported_framerates, { 0, 0 },
            // AV_OPT_SEARCH_CHILDREN));
#if LIBAVUTIL_VERSION_MAJOR >= 60
            {
                const void* pix_fmts    = nullptr;
                int         nb_pix_fmts = 0;
                FF(avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, &pix_fmts, &nb_pix_fmts));
                FF(av_opt_set_array(sink, "pixel_formats", AV_OPT_SEARCH_CHILDREN | AV_OPT_ARRAY_REPLACE, 0,
                                    static_cast<unsigned>(nb_pix_fmts), AV_OPT_TYPE_PIXEL_FMT, pix_fmts));
            }
#else
            FF(av_opt_set_int_list(sink, "pix_fmts", codec->pix_fmts, -1, AV_OPT_SEARCH_CHILDREN));
#endif
#ifdef _MSC_VER
#pragma warning(pop)
#endif
        } else if (codec->type == AVMEDIA_TYPE_AUDIO) {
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
            // TODO codec->profiles
#if LIBAVUTIL_VERSION_MAJOR >= 60
            {
                const void* sample_fmts    = nullptr;
                int         nb_sample_fmts = 0;
                FF(avcodec_get_supported_config(
                    nullptr, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, &sample_fmts, &nb_sample_fmts));
                FF(av_opt_set_array(sink, "sample_formats", AV_OPT_SEARCH_CHILDREN | AV_OPT_ARRAY_REPLACE, 0,
                                    static_cast<unsigned>(nb_sample_fmts), AV_OPT_TYPE_SAMPLE_FMT, sample_fmts));
                const void* sample_rates    = nullptr;
                int         nb_sample_rates = 0;
                FF(avcodec_get_supported_config(
                    nullptr, codec, AV_CODEC_CONFIG_SAMPLE_RATE, 0, &sample_rates, &nb_sample_rates));
                FF(av_opt_set_array(sink, "samplerates", AV_OPT_SEARCH_CHILDREN | AV_OPT_ARRAY_REPLACE, 0,
                                    static_cast<unsigned>(nb_sample_rates), AV_OPT_TYPE_INT, sample_rates));
            }
#else
            FF(av_opt_set_int_list(sink, "sample_fmts", codec->sample_fmts, -1, AV_OPT_SEARCH_CHILDREN));
            FF(av_opt_set_int_list(sink, "sample_rates", codec->supported_samplerates, 0, AV_OPT_SEARCH_CHILDREN));
#endif

#if FFMPEG_NEW_CHANNEL_LAYOUT
            // TODO: need to translate codec->ch_layouts into something that can be passed via av_opt_set_*
            // FF(av_opt_set_chlayout(sink, "ch_layouts", codec->ch_layouts, AV_OPT_SEARCH_CHILDREN));
#else
            FF(av_opt_set_int_list(sink, "channel_layouts", codec->channel_layouts, 0, AV_OPT_SEARCH_CHILDREN));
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

        {
            const auto cur = outputs;

            if (!cur || cur->next) {
                CASPAR_THROW_EXCEPTION(ffmpeg_error_t() << boost::errinfo_errno(EINVAL)
                                                        << msg_info_t("invalid filter graph output count"));
            }

            if (avfilter_pad_get_type(cur->filter_ctx->output_pads, cur->pad_idx) != codec->type) {
                CASPAR_THROW_EXCEPTION(ffmpeg_error_t() << boost::errinfo_errno(EINVAL)
                                                        << msg_info_t("invalid filter output media type"));
            }

            FF(avfilter_link(cur->filter_ctx, cur->pad_idx, sink, 0));
        }

        FF(avfilter_graph_config(graph.get(), nullptr));

        st = avformat_new_stream(oc, nullptr);
        if (!st) {
            FF_RET(AVERROR(ENOMEM), "avformat_new_stream");
        }

        enc = std::shared_ptr<AVCodecContext>(avcodec_alloc_context3(codec),
                                              [](AVCodecContext* ptr) { avcodec_free_context(&ptr); });

        if (!enc) {
            FF_RET(AVERROR(ENOMEM), "avcodec_alloc_context3")
        }

        if (codec->type == AVMEDIA_TYPE_VIDEO) {
            st->time_base = av_inv_q(av_buffersink_get_frame_rate(sink));

            // Ensure the frame_rate is set in a way that rtmp will find it
            st->avg_frame_rate = av_buffersink_get_frame_rate(sink);

            enc->width               = av_buffersink_get_w(sink);
            enc->height              = av_buffersink_get_h(sink);
            enc->framerate           = av_buffersink_get_frame_rate(sink);
            enc->sample_aspect_ratio = av_buffersink_get_sample_aspect_ratio(sink);
            enc->time_base           = st->time_base;
            enc->pix_fmt             = static_cast<AVPixelFormat>(av_buffersink_get_format(sink));
        } else if (codec->type == AVMEDIA_TYPE_AUDIO) {
            st->time_base = {1, av_buffersink_get_sample_rate(sink)};

            enc->sample_fmt  = static_cast<AVSampleFormat>(av_buffersink_get_format(sink));
            enc->sample_rate = av_buffersink_get_sample_rate(sink);
            enc->time_base   = st->time_base;

#if FFMPEG_NEW_CHANNEL_LAYOUT
            FF(av_buffersink_get_ch_layout(sink, &enc->ch_layout));
#else
            enc->channels       = av_buffersink_get_channels(sink);
            enc->channel_layout = av_buffersink_get_channel_layout(sink);

            if (!enc->channels) {
                enc->channels = av_get_channel_layout_nb_channels(enc->channel_layout);
            } else if (!enc->channel_layout) {
                enc->channel_layout = av_get_default_channel_layout(enc->channels);
            }
#endif

        } else {
            // TODO
        }

        if (realtime && codec->capabilities & AV_CODEC_CAP_SLICE_THREADS) {
            enc->thread_type = FF_THREAD_SLICE;
        }

        if (oc->oformat->flags & AVFMT_GLOBALHEADER) {
            enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }

        auto dict = to_dict(std::move(stream_options));
        CASPAR_SCOPE_EXIT { av_dict_free(&dict); };
        FF(avcodec_open2(enc.get(), codec, &dict));
        // What the encoder did not take goes back for the muxer, under its SUFFIXED key. This used
        // to append the suffix to the VALUE (`g=10:v`), so the "Unused option" line misnamed it.
        // A folded key is not handed back: its unsuffixed original is still in `options`.
        auto leftovers = to_map(&dict);
        for (const auto& key : folded) {
            if (leftovers.erase(key) == 0) {
                used_unsuffixed.insert(key);
            }
        }
        for (auto& p : leftovers) {
            options[p.first + suffix] = p.second;
        }

        FF(avcodec_parameters_from_context(st->codecpar, enc.get()));

        if (codec->type == AVMEDIA_TYPE_AUDIO && !(codec->capabilities & AV_CODEC_CAP_VARIABLE_FRAME_SIZE)) {
            av_buffersink_set_frame_size(sink, enc->frame_size);
        }
    }

    void send(std::tuple<core::const_frame, std::int64_t, std::int64_t>&    data,
              const core::video_format_desc&                 format_desc,
              std::function<void(std::shared_ptr<AVPacket>)> cb)
    {
        std::shared_ptr<AVFrame>  frame;
        std::shared_ptr<AVPacket> pkt;

        const auto [in_frame, video_pts, audio_pts] = data;

        if (in_frame) {
            if (enc->codec_type == AVMEDIA_TYPE_VIDEO) {
                frame = make_av_video_frame(in_frame, format_desc);
                frame->pts = video_pts;
            } else if (enc->codec_type == AVMEDIA_TYPE_AUDIO) {
                frame      = make_av_audio_frame(in_frame, format_desc);
                frame->pts = audio_pts;
            } else {
                // TODO
            }
            FF(av_buffersrc_write_frame(source, frame.get()));
        } else {
            FF(av_buffersrc_close(source, AV_NOPTS_VALUE, 0));
        }

        while (true) {
            pkt     = alloc_packet();
            int ret = avcodec_receive_packet(enc.get(), pkt.get());

            if (ret == AVERROR(EAGAIN)) {
                frame = alloc_frame();
                ret   = av_buffersink_get_frame(sink, frame.get());
                if (ret == AVERROR(EAGAIN)) {
                    return;
                }
                if (ret == AVERROR_EOF) {
                    FF(avcodec_send_frame(enc.get(), nullptr));
                } else {
                    FF_RET(ret, "av_buffersink_get_frame");
                    FF(avcodec_send_frame(enc.get(), frame.get()));
                }
            } else if (ret == AVERROR_EOF) {
                return;
            } else {
                FF_RET(ret, "avcodec_receive_packet");
                pkt->stream_index = st->index;
                av_packet_rescale_ts(pkt.get(), enc->time_base, st->time_base);
                cb(std::move(pkt));
            }
        }
    }
};

struct ffmpeg_consumer : public core::frame_consumer
{
    core::monitor::state    state_;
    mutable std::mutex      state_mutex_;
    int                     channel_index_ = -1;
    core::video_format_desc format_desc_;
    bool                    realtime_ = false;
    std::int64_t            video_pts = 0;
    std::int64_t            audio_pts = 0;

    spl::shared_ptr<diagnostics::graph> graph_;

    std::string path_;
    std::string args_;

    std::exception_ptr exception_;
    std::mutex         exception_mutex_;

    std::int64_t dropped_frames_ = 0; // solo se toca desde send() (hilo del canal)

    tbb::concurrent_bounded_queue<std::tuple<core::const_frame, std::int64_t, std::int64_t> > frame_buffer_;
    std::thread                                      frame_thread_;
    std::atomic<bool>                                frame_thread_done_{false};

    common::bit_depth depth_;

  public:
    ffmpeg_consumer(std::string path, std::string args, bool realtime, common::bit_depth depth)
        : channel_index_([&] {
            boost::crc_16_type result;
            result.process_bytes(path.data(), path.length());
            return result.checksum();
        }())
        , realtime_(realtime)
        , path_(std::move(path))
        , args_(std::move(args))
        , depth_(depth)
    {
        state_["file/path"] = u8(path_);

        // STREAM (realtime): 3 frames en vez de 1. Con 1, cualquier frame que llegaba mientras el
        // anterior aún se codificaba (un pico puntual del encoder) se descartaba, dejando un hueco
        // de 40 ms de vídeo y audio en la salida. 3 absorbe esos picos a costa de hasta 2 frames
        // de latencia solo mientras dura el retraso.
        frame_buffer_.set_capacity(realtime_ ? 3 : 64);

        diagnostics::register_graph(graph_);
        graph_->set_color("frame-time", diagnostics::color(0.1f, 1.0f, 0.1f));
        graph_->set_color("dropped-frame", diagnostics::color(0.3f, 0.6f, 0.3f));
        graph_->set_color("input", diagnostics::color(0.7f, 0.4f, 0.4f));
    }

    ~ffmpeg_consumer()
    {
        if (frame_thread_.joinable()) {
            // Si el hilo de frames ya terminó (p. ej. no pudo abrir el destino) nadie vacía la cola:
            // un push bloqueante con la cola llena dejaba este destructor colgado para siempre,
            // con el encoder (sesión NVENC) sin liberar.
            const std::tuple<core::const_frame, std::int64_t, std::int64_t> eof{ core::const_frame{}, -1, -1 };
            while (!frame_thread_done_ && !frame_buffer_.try_push(eof)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            frame_thread_.join();
        }
    }

    // frame consumer

    void initialize(const core::video_format_desc& format_desc, const core::channel_info& channel_info, int port_index) override
    {
        if (frame_thread_.joinable()) {
            CASPAR_THROW_EXCEPTION(invalid_operation() << msg_info("Cannot reinitialize ffmpeg-consumer."));
        }

        format_desc_   = format_desc;
        channel_index_ = channel_info.index;

        graph_->set_text(print());

        frame_thread_ = std::thread([=] {
            try {
                std::map<std::string, std::string> options;
                {
                    // El valor de una opción no puede ser otra opción ("-letra..."): sin esa condición
                    // un flag sin valor como "-an" se quedaba con la opción siguiente como valor
                    // ("-an -filter:a pan=..." perdía el filtro). Los números negativos ("-1") siguen
                    // valiendo como valor.
                    static boost::regex opt_exp("-(?<NAME>[^\\s]+)(\\s+(?<VALUE>(?!-[A-Za-z])[^\\s]+))?");
                    for (auto it = boost::sregex_iterator(args_.begin(), args_.end(), opt_exp);
                         it != boost::sregex_iterator();
                         ++it) {
                        options[(*it)["NAME"].str().c_str()] =
                            (*it)["VALUE"].matched ? (*it)["VALUE"].str().c_str() : "";
                    }

                    // The ffmpeg CLI's short spellings are aliases of the ones this consumer reads.
                    // `-f mpegts` used to be ignored (measured: "Unable to choose an output format"
                    // for udp://, so the output never opened) and `-vcodec`/`-c:v` never chose the
                    // codec (measured: mpeg2video instead of libx264). A clash between two
                    // spellings of one option is left alone: the explicit long form wins.
                    for (const auto& alias : std::vector<std::pair<std::string, std::string>>{
                             {"c:v", "codec:v"}, {"vcodec", "codec:v"}, {"c:a", "codec:a"}, {"acodec", "codec:a"},
                             {"vf", "filter:v"}, {"af", "filter:a"}, {"f", "format"}}) {
                        const auto it = options.find(alias.first);
                        if (it != options.end() && options.count(alias.second) == 0) {
                            options[alias.second] = std::move(it->second);
                            options.erase(it);
                        }
                    }
                }

                boost::filesystem::path full_path = path_;

                static boost::regex prot_exp("^.+:.*");
                if (!boost::regex_match(path_, prot_exp)) {
                    if (!full_path.is_absolute()) {
                        full_path = u8(env::media_folder()) + path_;
                    }

                    // TODO -y?
                    if (boost::filesystem::exists(full_path)) {
                        boost::filesystem::remove(full_path);
                    }

                    boost::filesystem::create_directories(full_path.parent_path());
                }

                AVFormatContext* oc = nullptr;

                {
                    std::string format;
                    {
                        const auto format_it = options.find("format");
                        if (format_it != options.end()) {
                            format = std::move(format_it->second);
                            options.erase(format_it);
                        }
                    }

                    FF(avformat_alloc_output_context2(
                        &oc, nullptr, !format.empty() ? format.c_str() : nullptr, path_.c_str()));
                }

                CASPAR_SCOPE_EXIT { avformat_free_context(oc); };

                // Muxers sin códec por defecto ("segment", que trocea una grabación escribiendo en disco
                // según graba): antes se quedaban sin streams y el ADD fallaba en write_header. Con
                // -codec:v / -codec:a explícito el stream se crea (Stream elige el encoder por nombre).
                // Los formatos con códec por defecto (mpegts, flv...) siguen el mismo camino que antes.
                std::set<std::string> used_unsuffixed; // filled by the Streams; see Stream::Stream
                std::optional<Stream> video_stream;
                if (oc->oformat->video_codec != AV_CODEC_ID_NONE || options.count("codec:v") > 0) {
                    // The default preset is ours, and must not override the operator's: an
                    // unsuffixed `-preset` reaches the encoder now, and a suffixed key would win.
                    if (oc->oformat->video_codec == AV_CODEC_ID_H264 && options.find("preset:v") == options.end() &&
                        options.find("preset") == options.end()) {
                        options["preset:v"] = "veryfast";
                    }
                    video_stream.emplace(
                        oc, ":v", oc->oformat->video_codec, format_desc, realtime_, depth_, options, used_unsuffixed);

                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        state_["file/fps"] = av_q2d(av_buffersink_get_frame_rate(video_stream->sink));
                    }
                }

                // "-an": sin stream de audio. Antes no existía: el stream se creaba siempre que el
                // formato tuviera códec de audio por defecto (mp2 en mpegts), y con "-an" el ADD STREAM
                // fallaba. Para no mandar audio había que codificarlo igualmente (pan=stereo) y tirarlo
                // aguas abajo. Las opciones ":a" que queden se descartan para no avisar como no usadas.
                const bool no_audio = options.erase("an") > 0;
                if (no_audio) {
                    for (auto it = options.begin(); it != options.end();) {
                        it = boost::algorithm::ends_with(it->first, ":a") ? options.erase(it) : std::next(it);
                    }
                }

                std::optional<Stream> audio_stream;
                if (!no_audio && (oc->oformat->audio_codec != AV_CODEC_ID_NONE || options.count("codec:a") > 0)) {
                    audio_stream.emplace(
                        oc, ":a", oc->oformat->audio_codec, format_desc, realtime_, depth_, options, used_unsuffixed);
                }

                // An unsuffixed option some encoder took is done; the muxer must not report it.
                for (const auto& key : used_unsuffixed) {
                    options.erase(key);
                }

                // "service_name" / "service_provider": nombre y proveedor del servicio del SDT del MPEG-TS
                // (lo que un decodificador/DCM muestra como identificador de la señal). No son opciones del
                // muxer sino metadatos del contenedor (el equivalente a `-metadata service_name=...` del CLI
                // de ffmpeg): sin esto el muxer pone "Service01" / "FFmpeg". Los valores no pueden llevar
                // espacios (los argumentos del ADD STREAM se separan por ellos): quien llama los sanea.
                for (const char* key : {"service_name", "service_provider"}) {
                    const auto it = options.find(key);
                    if (it != options.end()) {
                        av_dict_set(&oc->metadata, key, it->second.c_str(), 0);
                        options.erase(it);
                    }
                }

                // "service_name" / "service_provider": nombre y proveedor del servicio del SDT del MPEG-TS
                // (lo que un decodificador/DCM muestra como identificador de la señal). No son opciones del
                // muxer sino metadatos del contenedor (el equivalente a `-metadata service_name=...` del CLI
                // de ffmpeg): sin esto el muxer pone "Service01" / "FFmpeg". Los valores no pueden llevar
                // espacios (los argumentos del ADD STREAM se separan por ellos): quien llama los sanea.
                for (const char* key : {"service_name", "service_provider"}) {
                    const auto it = options.find(key);
                    if (it != options.end()) {
                        av_dict_set(&oc->metadata, key, it->second.c_str(), 0);
                        options.erase(it);
                    }
                }

                if (!(oc->oformat->flags & AVFMT_NOFILE)) {
                    // TODO (fix) interrupt_cb
                    auto dict = to_dict(std::move(options));
                    CASPAR_SCOPE_EXIT { av_dict_free(&dict); };
                    FF(avio_open2(&oc->pb, full_path.string().c_str(), AVIO_FLAG_WRITE, nullptr, &dict));
                    options = to_map(&dict);
                }

                {
                    auto dict = to_dict(std::move(options));
                    CASPAR_SCOPE_EXIT { av_dict_free(&dict); };
                    FF(avformat_write_header(oc, &dict));
                    options = to_map(&dict);
                }

                {
                    for (auto& p : options) {
                        CASPAR_LOG(warning) << print() << " Unused option " << p.first << "=" << p.second;
                    }
                }

                tbb::concurrent_bounded_queue<std::shared_ptr<AVPacket>> packet_buffer;
                packet_buffer.set_capacity(realtime_ ? 1 : 128);
                auto packet_thread = std::thread([&] {
                    try {
                        CASPAR_SCOPE_EXIT
                        {
                            if (!(oc->oformat->flags & AVFMT_NOFILE)) {
                                FF(avio_closep(&oc->pb));
                            }
                        };

                        std::map<int, int64_t> count;

                        std::shared_ptr<AVPacket> pkt;
                        while (true) {
                            packet_buffer.pop(pkt);
                            if (!pkt) {
                                break;
                            }
                            count[pkt->stream_index] += 1;
                            FF(av_interleaved_write_frame(oc, pkt.get()));
                        }

                        auto video_st = video_stream ? video_stream->st : nullptr;
                        auto audio_st = audio_stream ? audio_stream->st : nullptr;

                        if ((!video_st || count[video_st->index]) && (!audio_st || count[audio_st->index])) {
                            FF(av_write_trailer(oc));
                        }

                    } catch (...) {
                        CASPAR_LOG_CURRENT_EXCEPTION();
                        // Error de escritura (p. ej. "Broken pipe" al reiniciarse el servidor RTMP).
                        // Antes solo se abortaba la cola: el hilo de frames se quedaba bloqueado en
                        // push() para siempre, send() nunca lanzaba y el consumer quedaba zombi
                        // descartando todos los frames. Ahora el error llega a send(), que lo lanza
                        // para que el canal retire el consumer, y se sigue vaciando la cola hasta el
                        // centinela para que el hilo de frames pueda terminar.
                        {
                            std::lock_guard<std::mutex> lock(exception_mutex_);
                            if (exception_ == nullptr) {
                                exception_ = std::current_exception();
                            }
                        }
                        try {
                            std::shared_ptr<AVPacket> discarded;
                            do {
                                packet_buffer.pop(discarded);
                            } while (discarded);
                        } catch (...) {
                            // abort() del cierre del hilo de frames: nada más que vaciar.
                        }
                    }
                });
                CASPAR_SCOPE_EXIT
                {
                    if (packet_thread.joinable()) {
                        // TODO Is nullptr needed?
                        packet_buffer.push(nullptr);
                        packet_buffer.abort();
                        packet_thread.join();
                    }
                };

                auto packet_cb = [&](std::shared_ptr<AVPacket>&& pkt) { packet_buffer.push(std::move(pkt)); };

                std::int64_t frame_number = 0;
                while (true) {
                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        state_["file/frame"] = frame_number++;
                    }

                    std::tuple<core::const_frame, std::int64_t, std::int64_t> data;
                    frame_buffer_.pop(data);
                    graph_->set_value("input",
                                      static_cast<double>(frame_buffer_.size() + 0.001) / frame_buffer_.capacity());

                    caspar::timer frame_timer;
                    tbb::parallel_invoke(
                        [&] {
                            if (video_stream) {
                                video_stream->send(data, format_desc, packet_cb);
                            }
                        },
                        [&] {
                            if (audio_stream) {
                                audio_stream->send(data, format_desc, packet_cb);
                            }
                        });
                    graph_->set_value("frame-time", frame_timer.elapsed() * format_desc.fps * 0.5);

                    if (!std::get<0>(data)) {
                        packet_buffer.push(nullptr);
                        break;
                    }
                }

                packet_thread.join();
            } catch (...) {
                std::lock_guard<std::mutex> lock(exception_mutex_);
                if (exception_ == nullptr) {
                    exception_ = std::current_exception();
                }
            }
            frame_thread_done_ = true;
        });
    }

    std::future<bool> send(core::video_field field, core::const_frame frame) override
    {
        // TODO - field alignment

        {
            std::lock_guard<std::mutex> lock(exception_mutex_);
            if (exception_ != nullptr) {
                std::rethrow_exception(exception_);
            }
        }

        if (!frame_buffer_.try_push({ frame, video_pts, audio_pts })) {
            graph_->set_tag(diagnostics::tag_severity::WARNING, "dropped-frame");

            // Antes el descarte solo quedaba en el grafo de diagnóstico: invisible en el log y en
            // INFO/OSC. Ahora se cuenta en el estado (file/dropped-frames) y se registra el primero y
            // luego uno de cada 250, para no inundar el log si el encoder no da abasto.
            const auto dropped = ++dropped_frames_;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                state_["file/dropped-frames"] = dropped;
            }
            if (dropped == 1 || dropped % 250 == 0) {
                CASPAR_LOG(warning) << print() << L" frames descartados por encoder lento: " << dropped;
            }
        }

        video_pts += 1;
        audio_pts += frame.audio_data().size() / format_desc_.audio_channels;

        graph_->set_value("input", static_cast<double>(frame_buffer_.size() + 0.001) / frame_buffer_.capacity());

        return make_ready_future(true);
    }

    std::wstring print() const override { return L"ffmpeg[" + u16(path_) + L"]"; }

    std::wstring name() const override { return L"ffmpeg"; }

    bool has_synchronization_clock() const override { return false; }

    int index() const override { return 100000 + channel_index_; }

    core::monitor::state state() const override
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return state_;
    }
};

spl::shared_ptr<core::frame_consumer> create_consumer(const std::vector<std::wstring>&     params,
                                                      const core::video_format_repository& format_repository,
                                                      const std::vector<spl::shared_ptr<core::video_channel>>& channels,
                                                      const core::channel_info& channel_info)
{
    if (params.size() < 2 || (!boost::iequals(params.at(0), L"STREAM") && !boost::iequals(params.at(0), L"FILE")))
        return core::frame_consumer::empty();

    auto                     path = u8(params.at(1));
    std::vector<std::string> args;
    for (auto n = 2; n < params.size(); ++n) {
        args.emplace_back(u8(params[n]));
    }
    return spl::make_shared<ffmpeg_consumer>(
        path, boost::join(args, " "), boost::iequals(params.at(0), L"STREAM"), channel_info.depth);
}

spl::shared_ptr<core::frame_consumer>
create_preconfigured_consumer(const boost::property_tree::wptree&                      ptree,
                              const core::video_format_repository&                     format_repository,
                              const std::vector<spl::shared_ptr<core::video_channel>>& channels,
                              const core::channel_info&                                channel_info)
{
    return spl::make_shared<ffmpeg_consumer>(u8(ptree.get<std::wstring>(L"path", L"")),
                                             u8(ptree.get<std::wstring>(L"args", L"")),
                                             ptree.get(L"realtime", false),
                                             channel_info.depth);
}
}} // namespace caspar::ffmpeg
