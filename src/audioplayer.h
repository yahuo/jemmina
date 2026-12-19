#pragma once

#include <QElapsedTimer>
#include <atomic>
#include <memory>
#include <vector>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct pw_stream;
struct pw_thread_loop;
struct spa_source;

// Plays a Mac's sound: AAC-ELD packets, decoded by FFmpeg into a short ring
// of samples that a PipeWire stream plays from. Made and fed on one thread,
// the bridge's for sound. Without PipeWire it stays silent, and says so once.
class AudioPlayer {
public:
    // Stereo samples on their way from the thread that decodes to the one
    // that plays, without a lock. It is kept short, as the sound is of a
    // desktop being worked on: playing starts once 30 ms wait, so that packets
    // arriving unevenly leave no gaps, starts over when it runs dry, and when
    // more than 80 ms wait, as after a stall, the oldest are dropped until
    // 30 ms do.
    class Ring {
    public:
        explicit Ring(int sampleRate);
        // From the decoding thread. Frames that find no room are dropped.
        void write(const float *frames, int count);
        // From the playing thread: `count` frames, silent while too few wait.
        void read(float *frames, int count);
        void clear();
        int waiting() const { return int(m_written.load() - m_read.load()); }

    private:
        const quint32 m_capacity, m_high, m_low;
        std::vector<float> m_samples;
        std::atomic<quint32> m_written{0};
        std::atomic<quint32> m_read{0};
        // Whether `read` is waiting for 30 ms to gather before playing.
        std::atomic<bool> m_gathering{true};
    };

    AudioPlayer();
    ~AudioPlayer();
    Q_DISABLE_COPY(AudioPlayer)

    // The format, before the first packet: Core Audio's id for it, and the
    // decoder's configuration.
    void setFormat(quint32 formatId, int sampleRate, const uchar *cookie, int cookieSize);
    void play(const uchar *packet, int size);

private:
    void close();
    bool openStream(int sampleRate);
    void sleepWhenQuiet();

    AVCodecContext *m_decoder = nullptr;
    AVFrame *m_decoded = nullptr;
    AVPacket *m_packet = nullptr;
    std::vector<float> m_frames;

    bool m_pipewire = false;
    pw_thread_loop *m_loop = nullptr;
    pw_stream *m_stream = nullptr;
    spa_source *m_timer = nullptr;
    std::unique_ptr<Ring> m_ring;
    // The stream runs only while there is something to hear, so the sound
    // card sleeps through a quiet desktop. Changed with the loop locked.
    std::atomic<bool> m_active{false};
    QElapsedTimer m_clock;
    std::atomic<qint64> m_lastPacket{0};
    std::atomic<qint64> m_lastSound{0};
};
