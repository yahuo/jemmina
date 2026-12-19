#include "audioplayer.h"

#include <QByteArray>
#include <cmath>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include "log.h"

namespace {

// Core Audio's name for AAC-ELD, 'aace'.
constexpr quint32 aacEld = 0x61616365;
// Below this, a sample is silence.
constexpr float audible = 1e-5f;
// How long a desktop may be quiet, or send nothing, before the stream sleeps.
constexpr qint64 quietMs = 3000;
constexpr qint64 absentMs = 1000;

// The AudioSpecificConfig in a Core Audio magic cookie, which wraps it in
// MPEG-4 descriptors: ES (3) holds DecoderConfig (4) holds DecoderSpecific
// (5), each a tag and a length before its fields. A cookie that is none of
// those is taken to be the configuration itself.
QByteArray audioSpecificConfig(const uchar *cookie, int size) {
    int at = 0;
    while (at < size) {
        const int tag = cookie[at++];
        int length = 0;
        for (int i = 0; i < 4 && at < size; ++i) {
            const int byte = cookie[at++];
            length = (length << 7) | (byte & 0x7f);
            if (!(byte & 0x80))
                break;
        }
        if (tag == 5)
            return QByteArray(reinterpret_cast<const char *>(cookie + at), qBound(0, length, size - at));
        if (tag == 3)
            at += 3;
        else if (tag == 4)
            at += 13;
        else
            break;
    }
    return QByteArray(reinterpret_cast<const char *>(cookie), size);
}

} // namespace

AudioPlayer::Ring::Ring(int sampleRate)
    : m_capacity(sampleRate / 4), m_high(sampleRate * 80 / 1000), m_low(sampleRate * 30 / 1000),
      m_samples(size_t(m_capacity) * 2) {}

void AudioPlayer::Ring::write(const float *frames, int count) {
    const quint32 written = m_written.load(std::memory_order_relaxed);
    if (written - m_read.load(std::memory_order_acquire) + quint32(count) > m_capacity)
        return;
    for (int i = 0; i < count; ++i) {
        const size_t at = size_t((written + quint32(i)) % m_capacity) * 2;
        m_samples[at] = frames[i * 2];
        m_samples[at + 1] = frames[i * 2 + 1];
    }
    m_written.store(written + quint32(count), std::memory_order_release);
}

void AudioPlayer::Ring::read(float *frames, int count) {
    quint32 read = m_read.load(std::memory_order_relaxed);
    quint32 waiting = m_written.load(std::memory_order_acquire) - read;
    if (waiting > m_high) {
        read += waiting - m_low;
        waiting = m_low;
    }
    if (m_gathering.load(std::memory_order_relaxed) && waiting < m_low)
        waiting = 0;
    const int taken = int(qMin(waiting, quint32(count)));
    m_gathering.store(taken < count, std::memory_order_relaxed);
    for (int i = 0; i < taken; ++i) {
        const size_t at = size_t((read + quint32(i)) % m_capacity) * 2;
        frames[i * 2] = m_samples[at];
        frames[i * 2 + 1] = m_samples[at + 1];
    }
    std::memset(frames + taken * 2, 0, size_t(count - taken) * 2 * sizeof(float));
    m_read.store(read + quint32(taken), std::memory_order_release);
}

void AudioPlayer::Ring::clear() {
    m_gathering.store(true, std::memory_order_relaxed);
    m_read.store(m_written.load(std::memory_order_acquire), std::memory_order_release);
}

AudioPlayer::AudioPlayer() {
    m_clock.start();
}

AudioPlayer::~AudioPlayer() {
    close();
}

void AudioPlayer::close() {
    if (m_loop)
        pw_thread_loop_stop(m_loop);
    if (m_stream)
        pw_stream_destroy(m_stream);
    if (m_timer)
        pw_loop_destroy_source(pw_thread_loop_get_loop(m_loop), m_timer);
    if (m_loop)
        pw_thread_loop_destroy(m_loop);
    if (m_pipewire)
        pw_deinit();
    m_stream = nullptr;
    m_timer = nullptr;
    m_loop = nullptr;
    m_pipewire = false;
    m_active = false;
    m_ring.reset();
    av_packet_free(&m_packet);
    av_frame_free(&m_decoded);
    avcodec_free_context(&m_decoder);
}

void AudioPlayer::setFormat(quint32 formatId, int sampleRate, const uchar *cookie, int cookieSize) {
    close();
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    if (formatId != aacEld || sampleRate <= 0 || !cookie || cookieSize <= 0 || !codec) {
        qCWarning(lcSession) << "the Mac's sound is in a format that is not played, id" << Qt::hex << formatId;
        return;
    }
    const QByteArray config = audioSpecificConfig(cookie, cookieSize);
    m_decoder = avcodec_alloc_context3(codec);
    m_decoder->extradata = static_cast<uint8_t *>(av_mallocz(size_t(config.size()) + AV_INPUT_BUFFER_PADDING_SIZE));
    std::memcpy(m_decoder->extradata, config.constData(), size_t(config.size()));
    m_decoder->extradata_size = int(config.size());
    m_decoder->sample_rate = sampleRate;
    m_decoded = av_frame_alloc();
    m_packet = av_packet_alloc();
    if (avcodec_open2(m_decoder, codec, nullptr) < 0 || !openStream(sampleRate)) {
        close();
        return;
    }
    qCInfo(lcSession) << "playing the Mac's sound, AAC-ELD at" << sampleRate << "Hz";
}

bool AudioPlayer::openStream(int sampleRate) {
    static const pw_stream_events events = [] {
        pw_stream_events events = {};
        events.version = PW_VERSION_STREAM_EVENTS;
        // PipeWire asks for the next samples: whatever waits in the ring.
        events.process = [](void *data) {
            auto *self = static_cast<AudioPlayer *>(data);
            pw_buffer *buffer = pw_stream_dequeue_buffer(self->m_stream);
            if (!buffer)
                return;
            spa_data &out = buffer->buffer->datas[0];
            if (out.data) {
                const quint32 stride = 2 * sizeof(float);
                quint32 frames = out.maxsize / stride;
                if (buffer->requested)
                    frames = quint32(qMin<quint64>(buffer->requested, frames));
                self->m_ring->read(static_cast<float *>(out.data), int(frames));
                out.chunk->offset = 0;
                out.chunk->stride = int(stride);
                out.chunk->size = frames * stride;
            }
            pw_stream_queue_buffer(self->m_stream, buffer);
        };
        return events;
    }();

    pw_init(nullptr, nullptr);
    m_pipewire = true;
    m_ring = std::make_unique<Ring>(sampleRate);
    m_loop = pw_thread_loop_new("jemmina-audio", nullptr);
    if (m_loop) {
        const QByteArray latency = QByteArray::number(sampleRate / 100) + '/' + QByteArray::number(sampleRate);
        m_stream = pw_stream_new_simple(pw_thread_loop_get_loop(m_loop), "Jemmina",
                                        pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback",
                                                          PW_KEY_MEDIA_ROLE, "Music", PW_KEY_APP_NAME, "Jemmina",
                                                          PW_KEY_NODE_LATENCY, latency.constData(), nullptr),
                                        &events, this);
    }
    if (m_stream) {
        uint8_t buffer[1024];
        spa_pod_builder builder;
        spa_pod_builder_init(&builder, buffer, sizeof(buffer));
        spa_audio_info_raw info = {};
        info.format = SPA_AUDIO_FORMAT_F32;
        info.rate = uint32_t(sampleRate);
        info.channels = 2;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod *parameters[1] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};
        // Asleep until there is something to hear.
        const auto flags = pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS
                                           | PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_INACTIVE);
        m_timer = pw_loop_add_timer(pw_thread_loop_get_loop(m_loop), [](void *data, uint64_t) {
            static_cast<AudioPlayer *>(data)->sleepWhenQuiet();
        }, this);
        timespec every = {0, 250 * 1000 * 1000};
        if (m_timer && pw_stream_connect(m_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, parameters, 1) == 0
            && pw_loop_update_timer(pw_thread_loop_get_loop(m_loop), m_timer, &every, &every, false) == 0
            && pw_thread_loop_start(m_loop) == 0)
            return true;
    }
    qCWarning(lcSession) << "PipeWire could not be reached, so the Mac's sound is not played";
    return false;
}

// On PipeWire's thread, which holds the loop's lock.
void AudioPlayer::sleepWhenQuiet() {
    const qint64 now = m_clock.elapsed();
    if (m_active && (now - m_lastPacket > absentMs || now - m_lastSound > quietMs)) {
        pw_stream_set_active(m_stream, false);
        m_active = false;
    }
}

void AudioPlayer::play(const uchar *packet, int size) {
    if (!m_stream || size <= 0)
        return;
    if (av_new_packet(m_packet, size) < 0)
        return;
    std::memcpy(m_packet->data, packet, size_t(size));
    const int sent = avcodec_send_packet(m_decoder, m_packet);
    av_packet_unref(m_packet);
    if (sent < 0)
        return;

    while (avcodec_receive_frame(m_decoder, m_decoded) == 0) {
        const int count = m_decoded->nb_samples, channels = m_decoded->ch_layout.nb_channels;
        const bool planar = m_decoded->format == AV_SAMPLE_FMT_FLTP;
        if ((!planar && m_decoded->format != AV_SAMPLE_FMT_FLT) || channels < 1)
            continue;
        // Two channels, side by side; one channel is heard on both sides.
        m_frames.resize(size_t(count) * 2);
        float peak = 0;
        for (int i = 0; i < count; ++i) {
            for (int side = 0; side < 2; ++side) {
                const int channel = qMin(side, channels - 1);
                const float sample = planar ? reinterpret_cast<const float *>(m_decoded->extended_data[channel])[i]
                                            : reinterpret_cast<const float *>(m_decoded->extended_data[0])[i * channels + channel];
                m_frames[size_t(i) * 2 + size_t(side)] = sample;
                peak = qMax(peak, std::fabs(sample));
            }
        }

        const qint64 now = m_clock.elapsed();
        m_lastPacket = now;
        if (peak >= audible)
            m_lastSound = now;
        else if (!m_active)
            continue;
        if (!m_active) {
            pw_thread_loop_lock(m_loop);
            if (!m_active) {
                m_ring->clear();
                pw_stream_set_active(m_stream, true);
                m_active = true;
            }
            pw_thread_loop_unlock(m_loop);
        }
        m_ring->write(m_frames.data(), count);
    }
}
