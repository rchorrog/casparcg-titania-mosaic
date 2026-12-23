#include "av_input.h"

#include "../util/av_assert.h"
#include "../util/av_util.h"

#include <common/env.h>
#include <common/except.h>
#include <common/os/thread.h>
#include <common/param.h>
#include <common/scope_exit.h>

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem.hpp>
#include <boost/property_tree/ptree.hpp>

#include <algorithm>
#include <chrono>
#include <set>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244)
#endif
extern "C" {
#include <libavformat/avformat.h>
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace caspar { namespace ffmpeg {

Input::Input(const std::string& filename, std::shared_ptr<diagnostics::graph> graph, std::optional<bool> seekable)
    : filename_(filename)
    , graph_(graph)
    , seekable_(seekable)
{
    graph_->set_color("seek", diagnostics::color(1.0f, 0.5f, 0.0f));
    graph_->set_color("input", diagnostics::color(0.7f, 0.4f, 0.4f));

    buffer_.set_capacity(256);
    local_tcp_ = is_local_tcp();
    for (auto& n : newest_us_) {
        n = AV_NOPTS_VALUE;
    }
    last_pulled_ms_ = now_ms(); // recién creada cuenta como pedida: aún no está en la capa
    thread_         = boost::thread([=] { run_read_loop(); });
}

int64_t Input::now_ms() const
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void Input::mark_pulled() { last_pulled_ms_ = now_ms(); }

bool Input::pulled_recently() const
{
    // A 25 fps la capa pide un frame cada 40 ms; 300 ms (7 frames) sin pedir = ya no está en la capa.
    // Tiene que quedarse corto frente a lo que tarda un docker reiniciado en escuchar (~1 s o más).
    return now_ms() - last_pulled_ms_ < 300;
}

bool Input::is_live() const
{
    // Protocols with no end and no seek: losing one is a network event, not a fault, and the
    // only useful response is to open it again. A file behaves oppositely -- a read error there
    // is real, and reopening in a loop would spin forever on a bad disk.
    static const std::set<std::wstring> LIVE_PROTOCOLS = {
        L"srt", L"udp", L"rtp", L"rtsp", L"rtmp", L"rtmps", L"http", L"https", L"tcp"};

    const auto scheme = caspar::protocol_split(u16(filename_)).first;
    return LIVE_PROTOCOLS.find(boost::to_lower_copy(scheme)) != LIVE_PROTOCOLS.end();
}

bool Input::is_local_tcp() const
{
    // El docker de cada casilla del mosaico escucha en TCP local (ffmpeg -f nut tcp://127.0.0.1:N?listen=1).
    // Un intento rechazado en local no cuesta nada, y cada milisegundo entre intentos es atraso: mientras
    // CasparCG no conecta, el docker sigue recibiendo la señal y la acumula, y como luego se consume a la
    // cadencia del canal ese atraso no se recupera nunca. Por eso aquí el reintento es de 100 ms fijos y no
    // la espera creciente hasta 5 s, pensada para no saturar un origen remoto caído.
    return boost::istarts_with(filename_, "tcp://127.") || boost::istarts_with(filename_, "tcp://localhost") ||
           boost::istarts_with(filename_, "tcp://[::1]");
}

void Input::run_read_loop()
{
    set_thread_name(L"[ffmpeg::av_producer::Input]");

    // ── The try/catch is INSIDE the loop, and that is the entire point ──────────────────
    // It used to wrap the whole `while (true)`, so `FF_RET(ret, "av_read_frame")` throwing --
    // which it does for ANY read error, including a transient one -- unwound past the loop and
    // ended the thread. There is no supervisor above it, so the input was then dead for the
    // process's lifetime: no packets, no EOF, no error after the first. The producer simply
    // logged "Waiting for frame..." forever and the layer froze on its last picture.
    //
    // On a 24/7 wall fed by SRT that is not an edge case. `rw_timeout` is 60 s, so a minute of
    // silence from one encoder retires that tile permanently.
    int  backoff_ms   = 0;
    bool was_reopened = false;

    while (!abort_request_) {
        try {
            auto packet = alloc_packet();

            {
                std::unique_lock<std::mutex> lock(ic_mutex_);
                ic_cond_.wait(lock, [&] { return ic_ || abort_request_; });

                if (abort_request_) {
                    break;
                }

                if (was_reopened) {
                    // Announced only once the reopen has actually produced a context, so a
                    // stream that reconnects but never delivers does not claim it recovered.
                    was_reopened   = false;
                    discontinuity_ = true;
                }

                // TODO (perf) Non blocking av_read_frame when possible.
                auto ret = av_read_frame(ic_.get(), packet.get());

                if (ret == AVERROR_EXIT) {
                    break;
                } else if (ret == AVERROR(EAGAIN)) {
                    boost::this_thread::yield();
                } else if (ret == AVERROR_EOF && is_live()) {
                    // A live input has no end: EOF is the sender closing the connection (the
                    // mosaic's docker exiting and being restarted, e.g. its SRT timeout). As
                    // `eof_` it left the producer sleeping on its last frame for good; as a
                    // read failure it goes through the reopen path below, like any other drop.
                    FF_RET(ret, "av_read_frame");
                } else if (ret == AVERROR_EOF) {
                    eof_   = true;
                    packet = nullptr;
                } else {
                    FF_RET(ret, "av_read_frame");
                }

                // Recorte de atraso (ver try_pop): se apunta el PTS del último paquete llegado de
                // cada stream. Se asigna, no se toma el máximo: tras una vuelta de 33 bits o un salto
                // hacia atrás del origen, el máximo dejaría todo lo nuevo por "viejo".
                if (local_tcp_ && ret >= 0 && packet && packet->pts != AV_NOPTS_VALUE &&
                    packet->stream_index >= 0 && packet->stream_index < static_cast<int>(newest_us_.size())) {
                    packet->time_base = ic_->streams[packet->stream_index]->time_base;
                    newest_us_[packet->stream_index] =
                        av_rescale_q(packet->pts, packet->time_base, AVRational{1, AV_TIME_BASE});
                }
            }

            backoff_ms = 0; // a good read clears the penalty
            buffer_.push(std::move(packet));
            graph_->set_value("input", (static_cast<double>(buffer_.size()) / buffer_.capacity()));
        } catch (...) {
            if (abort_request_) {
                break;
            }

            if (!is_live()) {
                // A file read error is a real error. Preserve the old behaviour exactly:
                // report it and stop, rather than reopening a broken file forever.
                CASPAR_LOG_CURRENT_EXCEPTION();
                break;
            }

            // Exponential backoff to 5 s. Twenty tiles all retrying a dead switch at frame rate
            // would be its own outage.
            // TCP local (docker del mosaico): 100 ms fijos, ver is_local_tcp().
            const bool local = is_local_tcp();
            backoff_ms       = local ? 100 : (backoff_ms == 0 ? 100 : std::min(backoff_ms * 2, 5000));

            const auto attempt = reconnects_.fetch_add(1) + 1;
            if (attempt == 1 || attempt % (local ? 600 : 20) == 0) {
                // Latched: once when it starts, then rarely. A per-attempt log across twenty
                // layers buries everything else in the file.
                CASPAR_LOG(warning) << "av_input[" + filename_ + "] read failed; reopening (attempt "
                                    << attempt << ", backoff " << backoff_ms << " ms)";
            }

            boost::this_thread::sleep_for(boost::chrono::milliseconds(backoff_ms));
            if (abort_request_) {
                break;
            }

            // Se suelta primero la conexión vieja: una entrada UDP unicast no puede volver a
            // enlazar su puerto mientras el socket viejo lo tiene ("bind failed: Address already
            // in use"), así que tras un desbordamiento del búfer UDP cada reapertura fallaba y el
            // tile quedaba congelado para siempre. El contexto sigue vivo para los decodificadores
            // que lo retienen, pero ya no se lee de él: si la reapertura falla se reintenta aquí,
            // sin volver a av_read_frame sobre un contexto sin `pb`.
            std::unique_lock<std::mutex> lock(ic_mutex_);
            if (ic_ && ic_->pb && !(ic_->iformat->flags & AVFMT_NOFILE)) {
                avio_closep(&ic_->pb);
            }
            bool parked_logged = false;
            while (!abort_request_) {
                // Un PLAY nuevo en la capa no destruye esta entrada en el acto: la destrucción va a
                // un hilo aparte y puede tardar segundos. Si mientras tanto Titania ha reiniciado el
                // docker, esta entrada vieja reconectaba cada 100 ms y le ganaba al productor nuevo
                // la única conexión que acepta el docker (listen=1): la casilla nueva se quedaba en
                // negro hasta abandonar el WAIT (mosaic7, 22/12). Sin capa que la pida, no reconecta.
                if (local && !pulled_recently()) {
                    if (!parked_logged) {
                        CASPAR_LOG(warning) << "av_input[" + filename_
                                                   + "] no layer pulling from this input; not reconnecting";
                        parked_logged = true;
                    }
                    lock.unlock();
                    boost::this_thread::sleep_for(boost::chrono::milliseconds(100));
                    lock.lock();
                    continue;
                }
                try {
                    eof_ = false;
                    internal_reset();
                    was_reopened = true;
                    break;
                } catch (...) {
                    // Sigue caída. Sin log aquí: el contador de arriba ya lo cuenta.
                    backoff_ms = local ? 100 : std::min(backoff_ms * 2, 5000);
                    lock.unlock();
                    boost::this_thread::sleep_for(boost::chrono::milliseconds(backoff_ms));
                    lock.lock();
                }
            }
        }
    }
}

Input::~Input()
{
    // `graph_` is NOT reset here any more (upstream #1748): the read thread calls
    // graph_->set_value() until it is joined below, and reassigning a shared_ptr another thread
    // is reading is a data race. It is released with the object, after the join.
    request_abort();

    std::shared_ptr<AVPacket> packet;
    while (buffer_.try_pop(packet))
        ;

    thread_.join();
}

int Input::interrupt_cb(void* ctx)
{
    auto input = reinterpret_cast<Input*>(ctx);
    return input->abort_request_ ? 1 : 0;
}

bool Input::try_pop(std::shared_ptr<AVPacket>& packet)
{
    auto result = buffer_.try_pop(packet);

    // Recorte de atraso en el docker de la casilla (tcp://127.*). Al conectar, el docker suelta de
    // golpe lo que leyó mientras sondeaba (~1 s o más) y eso se quedaba en este búfer como atraso
    // permanente: se consume a la cadencia del canal (mosaic7, 22/12: 1,6 s del multicast a la
    // capa). El docker manda rawvideo y PCM, cada paquete es independiente, así que se tiran los
    // que van más de 200 ms por detrás del último llegado de su stream. Tirar solo no basta: el
    // `fps` del filtro rellenaría el hueco repitiendo frames. Por eso take_trim() avisa al
    // productor para que resiembre los filtros en el primer paquete que se conserva.
    if (local_tcp_) {
        int64_t dropped   = 0;
        int64_t last_drop = 0;
        while (result && packet && packet->pts != AV_NOPTS_VALUE && packet->time_base.den > 0 &&
               packet->stream_index >= 0 && packet->stream_index < static_cast<int>(newest_us_.size())) {
            const auto us     = av_rescale_q(packet->pts, packet->time_base, AVRational{1, AV_TIME_BASE});
            const auto newest = newest_us_[packet->stream_index].load();
            if (newest == AV_NOPTS_VALUE || newest - us <= 200000) {
                if (dropped > 0) {
                    trim_time_ = us;
                    trimmed_   = true;
                    trim_drops_ += 1;
                    if (trim_drops_ == 1 || trim_drops_ % 25 == 0) {
                        CASPAR_LOG(warning) << "av_input[" + filename_ + "] dropped " << dropped
                                            << " stale packets; timeline resynchronised (" << trim_drops_
                                            << " so far)";
                    }
                }
                break;
            }
            dropped += 1;
            last_drop = us;
            result    = buffer_.try_pop(packet);
        }
        if (dropped > 0 && !result) {
            // Se ha vaciado el búfer tirando: el siguiente paquete ya será reciente; se resiembra
            // en el último tirado, que es lo más cerca que hay de él.
            trim_time_ = last_drop;
            trimmed_   = true;
        }
    }

    graph_->set_value("input", (static_cast<double>(buffer_.size()) / buffer_.capacity()));
    return result;
}

bool Input::take_trim(int64_t& time)
{
    if (trimmed_.exchange(false)) {
        time = trim_time_;
        return true;
    }
    return false;
}

std::shared_ptr<AVFormatContext> Input::context() const
{
    std::lock_guard<std::mutex> lock(published_mutex_);
    return published_;
}

void Input::request_abort()
{
    // The flag goes first: interrupt_cb reads it without the lock, so a read or open that holds the
    // lock returns promptly. The lock is taken before notifying so that the read thread cannot test
    // the flag, miss this notification and then wait for good -- which hung the join below.
    abort_request_ = true;
    {
        std::lock_guard<std::mutex> lock(ic_mutex_);
    }
    ic_cond_.notify_all();
}

void Input::abort()
{
    request_abort();

    std::shared_ptr<AVPacket> packet;
    while (buffer_.try_pop(packet))
        ;
}

void Input::reset()
{
    std::unique_lock<std::mutex> lock(ic_mutex_);
    internal_reset();
}

void Input::open()
{
    // ── The first open of a live input is retried too ───────────────────────────────────
    // `run_read_loop` survives a live input that drops, but only after the first open has
    // succeeded: until then it waits on `ic_cond_` for a context nobody will provide. A first
    // open that failed threw out of the producer thread, and the layer stayed on "Waiting for
    // video frame..." for the life of the producer. That is the normal case for a mosaic tile
    // whose docker is not yet listening on its TCP port when the PLAY arrives (the SRT origin
    // rejects the first call while it still holds the previous session, docker restarts the
    // container, and the 4 s warm-up is gone): `Connection refused`, never retried, the docker
    // then listens forever and stops reading SRT, and the tile freezes for good.
    //
    // Same backoff and latched log as the read loop. A file still fails at once, as before.
    // Destroying the producer ends it: `abort()` makes the open return AVERROR_EXIT, which is
    // rethrown, and the sleep is an interruption point for `thread_.interrupt()`.
    //
    // PLAY ... WAIT (`wait_timeout_ms_` > 0): Titania manda el PLAY justo después de arrancar el docker,
    // sin espera fija, y la casilla conecta en cuanto el docker abre su puerto, es decir, en cuanto
    // tiene señal. Reintento de 100 ms fijos y abandono al tope: la capa queda vacía y el vigilante de
    // Titania actúa. Medido en mosaic7 el 22/12/2026 (TQL MLC 12, 23,6 Mbps): el docker abre el puerto a
    // los 1,37 s y con la espera fija de 4 s la casilla arrastraba ~2,6 s de atraso permanente.
    const bool fixed_backoff = wait_timeout_ms_ > 0 || is_local_tcp();
    const auto started       = std::chrono::steady_clock::now();
    const auto elapsed_ms    = [&] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
            .count();
    };

    int backoff_ms = 0;
    for (int64_t attempt = 1;; ++attempt) {
        try {
            reset();
            if (wait_timeout_ms_ > 0) {
                // warning y no info: el log de los nodos se queda en warning y esta es la medida que interesa.
                CASPAR_LOG(warning) << "av_input[" + filename_ + "] WAIT: connected after " << elapsed_ms()
                                    << " ms (attempt " << attempt << ", stream probe " << last_probe_ms_.load()
                                    << " ms)";
            }
            return;
        } catch (...) {
            if (!is_live() || abort_request_) {
                throw;
            }

            if (wait_timeout_ms_ > 0 && elapsed_ms() >= wait_timeout_ms_) {
                CASPAR_LOG(warning) << "av_input[" + filename_ + "] WAIT: no signal after " << elapsed_ms()
                                    << " ms; giving up (attempt " << attempt << ")";
                throw;
            }

            backoff_ms = fixed_backoff ? 100 : (backoff_ms == 0 ? 100 : std::min(backoff_ms * 2, 5000));
            if (attempt == 1 || attempt % (fixed_backoff ? 600 : 20) == 0) {
                CASPAR_LOG(warning) << "av_input[" + filename_ + "] open failed; retrying (attempt " << attempt
                                    << ", backoff " << backoff_ms << " ms)";
            }

            boost::this_thread::sleep_for(boost::chrono::milliseconds(backoff_ms));
        }
    }
}

void Input::internal_reset()
{
    AVDictionary* options = nullptr;
    CASPAR_SCOPE_EXIT { av_dict_free(&options); };

    static const std::set<std::wstring> PROTOCOLS_TREATED_AS_FORMATS = {L"dshow", L"v4l2", L"iec61883"};

#if LIBAVFORMAT_VERSION_MAJOR >= 59
    const AVInputFormat* input_format = nullptr;
#else
    AVInputFormat* input_format = nullptr;
#endif
    auto url_parts = caspar::protocol_split(u16(filename_));
    if (url_parts.first == L"http" || url_parts.first == L"https") {
        FF(av_dict_set(&options, "multiple_requests", "1", 0)); // NOTE https://trac.ffmpeg.org/ticket/7034#comment:3
        FF(av_dict_set(&options, "reconnect", "1", 0));
        FF(av_dict_set(&options, "reconnect_streamed", "1", 0));
        FF(av_dict_set(&options, "reconnect_delay_max", "120", 0));
        FF(av_dict_set(&options, "referer", filename_.c_str(), 0)); // HTTP referer header
    } else if (url_parts.first == L"rtmp" || url_parts.first == L"rtmps") {
        FF(av_dict_set(&options, "rtmp_live", "live", 0));
    } else if (PROTOCOLS_TREATED_AS_FORMATS.find(url_parts.first) != PROTOCOLS_TREATED_AS_FORMATS.end()) {
        input_format = av_find_input_format(u8(url_parts.first).c_str());
        filename_    = u8(url_parts.second);
    }

    if (is_local_tcp()) {
        // El docker de la casilla entrega NUT con rawvideo y PCM: todos los parámetros van en la cabecera y
        // no hace falta sondear. Con los valores por defecto (5 MB / 5 s) avformat_find_stream_info leía
        // ~2 s de frames (medido en mosaic5 el 22/12/2026) y esos paquetes se reproducen después desde el
        // principio: atraso permanente de toda la casilla. No se usa fflags=nobuffer: descartaría esos
        // paquetes pero dejaría start_time en el primero, y el fps=...:start_time del filtro rellenaría el
        // hueco repitiendo frames (el mismo atraso por otro lado).
        FF(av_dict_set(&options, "probesize", "32", 0));
        FF(av_dict_set(&options, "analyzeduration", "100000", 0));
    }

    if (seekable_) {
        CASPAR_LOG(debug) << "av_input[" + filename_ + "] Disabled seeking";
        FF(av_dict_set(&options, "seekable", *seekable_ ? "1" : "0", 0));
    }

    if (input_format == nullptr) {
        // TODO (fix) timeout?
        FF(av_dict_set(&options, "rw_timeout", "60000000", 0)); // 60 second IO timeout
    }

    // ── A common epoch for feeds that have none ─────────────────────────────────────────
    // Twenty encoders that are not PTP-locked produce twenty unrelated PTS epochs, so a
    // timestamp cannot say two feeds were captured at the same instant -- only that one feed is
    // consistent with itself. `use_wallclock_as_timestamps` replaces the PTS with this machine's
    // clock at the moment the packet arrives (`demux.c:565`), which gives every feed one epoch
    // and, incidentally, makes PTS wraparound irrelevant.
    //
    // What it costs is worth stating plainly: it measures ARRIVAL, not capture. Network jitter
    // becomes timing jitter, and a feed that traverses a worse path reads as permanently later.
    // For a monitoring wall whose requirement is "no feed accumulates error" that is a good
    // trade; for anything where absolute capture time matters it is the wrong tool.
    //
    // Live only, and off by default. On a file it would stamp at read speed rather than playback
    // rate, which is meaningless -- so the guard is correctness, not caution.
    if (is_live() && env::properties().get(L"configuration.ffmpeg.producer.sync.wallclock-timestamps", false)) {
        FF(av_dict_set(&options, "use_wallclock_as_timestamps", "1", 0));
    }

    AVFormatContext* ic             = avformat_alloc_context();
    ic->interrupt_callback.callback = Input::interrupt_cb;
    ic->interrupt_callback.opaque   = this;

    FF(avformat_open_input(&ic, filename_.c_str(), input_format, &options));
    auto ic2 = std::shared_ptr<AVFormatContext>(ic, [](AVFormatContext* ctx) { avformat_close_input(&ctx); });

    for (auto& p : to_map(&options)) {
        CASPAR_LOG(warning) << "av_input[" + filename_ + "]" << " Unused option " << p.first << "=" << p.second;
    }

    const auto probe_start = std::chrono::steady_clock::now();
    FF(avformat_find_stream_info(ic2.get(), nullptr));
    last_probe_ms_ = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - probe_start).count());
    ic_ = std::move(ic2);
    {
        std::lock_guard<std::mutex> lock(published_mutex_);
        published_ = ic_;
    }
    ic_cond_.notify_all();
}

bool Input::eof() const { return eof_; }

void Input::seek(int64_t ts, bool flush)
{
    std::unique_lock<std::mutex> lock(ic_mutex_);

    if (ic_ && ts != ic_->start_time && ts != AV_NOPTS_VALUE) {
        FF(avformat_seek_file(ic_.get(), -1, INT64_MIN, ts, ts, 0));
    } else {
        internal_reset();
    }

    if (flush) {
        std::shared_ptr<AVPacket> packet;
        while (buffer_.try_pop(packet))
            ;
    }
    eof_ = false;

    graph_->set_tag(diagnostics::tag_severity::INFO, "seek");
}

}} // namespace caspar::ffmpeg
