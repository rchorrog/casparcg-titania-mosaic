#pragma once

#include <common/diagnostics/graph.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>

#include <tbb/concurrent_queue.h>

#include <boost/thread.hpp>

struct AVPacket;
struct AVFormatContext;

namespace caspar { namespace ffmpeg {

class Input
{
  public:
    Input(const std::string& filename, std::shared_ptr<diagnostics::graph> graph, std::optional<bool> seekable);
    ~Input();

    static int interrupt_cb(void* ctx);

    bool try_pop(std::shared_ptr<AVPacket>& packet);

    /// The current format context, OWNED by the caller for as long as it holds the pointer.
    ///
    /// A live input's read thread replaces the context on every reconnect (`internal_reset`),
    /// and the old one is freed when its last owner lets go. Until 2026-11 these returned
    /// `ic_.get()` with no lock, so the producer thread could read a context the read thread was
    /// freeing. `input->field` still works: the returned shared_ptr lives until the end of the
    /// full expression. Anything that keeps a pointer INTO the context (an AVStream*) must keep
    /// the shared_ptr too -- see `context()` and `Decoder::owner`.
    ///
    /// Never takes `ic_mutex_`: the read thread holds that across a blocking av_read_frame (up
    /// to rw_timeout), and the producer thread must not wait on the network.
    std::shared_ptr<AVFormatContext> operator->() const { return context(); }
    std::shared_ptr<AVFormatContext> context() const;

    void reset();
    /// First open, from the producer thread. Like `reset`, but a live input that fails to open
    /// is retried until it opens or the producer is destroyed. See `Input::open`.
    void open();
    /// PLAY ... WAIT: el primer open se reintenta cada 100 ms fijos y se abandona a los
    /// `timeout_ms`. Llamar antes de `open()`. 0 (por defecto) = comportamiento de siempre.
    void set_wait(int timeout_ms) { wait_timeout_ms_ = timeout_ms; }
    /// La capa ha pedido un frame. Una entrada TCP local que deja de recibir estas llamadas ya no
    /// está en ninguna capa (la ha sustituido otro PLAY) y no debe reconectar: ver run_read_loop.
    void mark_pulled();
    /// Recorte de atraso en tcp://127.*: true (una vez) si try_pop ha tirado paquetes viejos; `time`
    /// (AV_TIME_BASE) es donde empieza la parte que se conserva, para resembrar ahí los filtros.
    bool take_trim(int64_t& time);
    void abort();
    bool eof() const;
    void seek(int64_t ts, bool flush = true);

    /// How many times the read thread has reopened this input after a failure.
    ///
    /// Live only: a file that fails to read is a real error, and reconnecting to one would
    /// loop forever on a bad disk. See `is_live_` and `run_read_loop`.
    int64_t reconnects() const { return reconnects_.load(); }

    /// True once since the last call: the stream restarted, so anything downstream that
    /// assumes a continuous timeline -- the filter graph in particular -- has to be rebuilt.
    /// `vf_fps` never re-seeds its output counter on its own, so without this a reconnected
    /// stream makes it drop or duplicate every frame indefinitely.
    bool take_discontinuity() { return discontinuity_.exchange(false); }

  private:
    void internal_reset();
    void run_read_loop();
    bool is_live() const;
    bool is_local_tcp() const;
    void request_abort();
    int64_t now_ms() const;
    bool    pulled_recently() const;

    std::atomic<int64_t> last_pulled_ms_{0};

    // Recorte de atraso (solo tcp://127.*): PTS más nuevo recibido por stream, en AV_TIME_BASE.
    bool                              local_tcp_ = false;
    std::array<std::atomic<int64_t>, 8> newest_us_{};
    std::atomic<bool>                 trimmed_{false};
    std::atomic<int64_t>              trim_time_{0};
    int64_t                           trim_drops_ = 0;
    int              wait_timeout_ms_ = 0;
    std::atomic<int> last_probe_ms_{0}; // duración del último avformat_find_stream_info, para el log del WAIT

    std::atomic<int64_t> reconnects_{0};
    std::atomic<bool>    discontinuity_{false};

    std::optional<bool> seekable_;

    std::string                         filename_;
    std::shared_ptr<diagnostics::graph> graph_;

    mutable std::mutex               ic_mutex_;
    std::shared_ptr<AVFormatContext> ic_;

    /// `ic_` as published to other threads, under a lock held only to copy the pointer.
    mutable std::mutex               published_mutex_;
    std::shared_ptr<AVFormatContext> published_;
    std::condition_variable          ic_cond_;

    tbb::concurrent_bounded_queue<std::shared_ptr<AVPacket>> buffer_;

    std::atomic<bool> eof_{false};

    std::atomic<bool> abort_request_{false};
    boost::thread     thread_;
};

}} // namespace caspar::ffmpeg
