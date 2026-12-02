// AudioStreamer and AudioStream: the decode thread filling each stream's ring, the consumer reading it without locks (see
// audio_stream.cppm).
module gfx.assets.types;

import std;
import gfx.assets.enums;
import gfx.assets.errors;

namespace gfx::assets
{

struct AudioStreamer::State
{
    AudioStreamerDescription description{};
    std::mutex mutex{};
    std::condition_variable wake{};       // the decode thread waits on it (a new stream, a resume, the end)
    std::condition_variable idle{};       // a closing stream waits on it until the decode thread leaves it
    std::vector<AudioStream::State*> streams{};
    bool stop = false;
    bool woken = false;
    std::atomic<bool> paused{false};
    std::thread thread{};

    void run() noexcept;
};

struct AudioStream::State
{
    State(std::shared_ptr<AudioStreamer::State> owner,
          const AudioAsset& played,
          AudioDecoder&& opened,
          bool looping,
          std::uint64_t ring_frames,
          std::uint32_t chunk_frames)
        : streamer{std::move(owner)}
        , sound{&played}
        , decoder{std::move(opened)}
        , loop{looping}
        , capacity{ring_frames}
        , format{.channels = played.channels, .sample_rate = played.sample_rate}
        , ring(static_cast<std::size_t>(ring_frames * played.channels))
        , decode_scratch(static_cast<std::size_t>(std::uint64_t{chunk_frames} * played.channels))
        , pull_scratch(static_cast<std::size_t>(std::uint64_t{chunk_frames} * played.channels))
    {
    }

    std::shared_ptr<AudioStreamer::State> streamer{};
    const AudioAsset* sound = nullptr;
    AudioDecoder decoder;                 // the decode thread's
    bool loop = false;
    std::uint64_t capacity = 0;           // frames
    AudioStreamFormat format{};
    std::vector<float> ring{};
    std::vector<float> decode_scratch{};  // the decode thread's
    std::vector<float> pull_scratch{};    // the consumer's
    bool busy = false;                    // the decode thread works on it (under the streamer's mutex)

    alignas(64) std::atomic<std::uint64_t> written{0};             // frames written (the decode thread)
    std::atomic<AudioStreamState> producer{AudioStreamState::PLAYING}; // ENDED or DECODE_FAILED once nothing more comes
    std::atomic<std::uint64_t> frames_decoded{0};
    alignas(64) std::atomic<std::uint64_t> taken{0};               // frames read (the consumer)
    std::atomic<std::uint64_t> frames_delivered{0};
    std::atomic<std::uint64_t> silence_frames{0};
    std::atomic<std::uint64_t> underruns{0};

    /// Decodes into the ring until it is full or nothing more comes (the decode thread): whether it wrote frames.
    auto fill() noexcept -> bool;
};

namespace
{

/// Copies @p count frames of @p channels between @p source (at frame @p first of a ring of @p capacity frames) and
/// @p destination, across the ring's end.
void
copy_from_ring(std::span<const float> ring,
               std::uint64_t capacity,
               std::uint32_t channels,
               std::uint64_t first,
               std::uint64_t count,
               std::span<float> destination) noexcept
{
    const std::uint64_t start = first % capacity;
    const std::uint64_t head = std::min(count, capacity - start);
    std::ranges::copy(ring.subspan(static_cast<std::size_t>(start * channels), static_cast<std::size_t>(head * channels)), destination.begin());
    std::ranges::copy(ring.first(static_cast<std::size_t>((count - head) * channels)), destination.begin() + static_cast<std::ptrdiff_t>(head * channels));
}

void
copy_to_ring(std::span<const float> source,
             std::span<float> ring,
             std::uint64_t capacity,
             std::uint32_t channels,
             std::uint64_t first,
             std::uint64_t count) noexcept
{
    const std::uint64_t start = first % capacity;
    const std::uint64_t head = std::min(count, capacity - start);
    std::ranges::copy(source.first(static_cast<std::size_t>(head * channels)), ring.begin() + static_cast<std::ptrdiff_t>(start * channels));
    std::ranges::copy(source.subspan(static_cast<std::size_t>(head * channels), static_cast<std::size_t>((count - head) * channels)), ring.begin());
}

} // namespace

// ================================================================================================= The decode thread

auto
AudioStream::State::fill() noexcept -> bool
{
    if (producer.load(std::memory_order_relaxed) != AudioStreamState::PLAYING)
    {
        return false;
    }
    // The region it plays: the loop region when it loops over one, else the whole sound.
    const bool region = loop && sound->has_loop();
    const std::uint64_t limit = region ? sound->loop_end : sound->frames;
    const std::uint64_t restart = region ? sound->loop_start : 0;
    const std::uint32_t channels = format.channels;
    const auto chunk_frames = static_cast<std::uint64_t>(decode_scratch.size() / channels);
    bool wrote = false;
    for (;;)
    {
        // The end first (even with the ring full: the consumer must learn that nothing more comes), then the room.
        if (decoder.position() >= limit)
        {
            // The end: again from the region's start when it loops (and has frames), else nothing more comes.
            if (!loop || limit <= restart)
            {
                producer.store(AudioStreamState::ENDED, std::memory_order_release);
                return wrote;
            }
            if (!decoder.seek(restart))
            {
                producer.store(AudioStreamState::DECODE_FAILED, std::memory_order_release);
                return wrote;
            }
            continue;
        }
        const std::uint64_t done = written.load(std::memory_order_relaxed);
        const std::uint64_t room = capacity - (done - taken.load(std::memory_order_acquire));
        if (room == 0)
        {
            return wrote;
        }
        const std::uint64_t chunk = std::min({room, chunk_frames, limit - decoder.position()});
        const std::expected<std::uint64_t, AssetError> read = decoder.read(std::span{decode_scratch}.first(static_cast<std::size_t>(chunk * channels)));
        if (!read || *read == 0)
        {
            producer.store(AudioStreamState::DECODE_FAILED, std::memory_order_release);
            return wrote;
        }
        copy_to_ring(decode_scratch, ring, capacity, channels, done, *read);
        written.store(done + *read, std::memory_order_release);
        frames_decoded.fetch_add(*read, std::memory_order_relaxed);
        wrote = true;
    }
}

void
AudioStreamer::State::run() noexcept
{
    std::unique_lock lock{mutex};
    while (!stop)
    {
        // A pass over the streams, each marked busy while it is filled without the lock (a closing stream waits).
        bool wrote = false;
        for (std::size_t index = 0; index < streams.size() && !paused.load(std::memory_order_relaxed); ++index)
        {
            AudioStream::State* stream = streams[index];
            stream->busy = true;
            lock.unlock();
            wrote = stream->fill() || wrote;
            lock.lock();
            stream->busy = false;
            idle.notify_all();
        }
        if (!wrote)
        {
            wake.wait_for(lock, std::chrono::milliseconds{description.poll_milliseconds}, [this] { return stop || woken; });
            woken = false;
        }
    }
}

// ================================================================================================= AudioStreamer

AudioStreamer::AudioStreamer(AudioStreamerDescription description)
    : m_state{std::make_shared<State>()}
{
    // At least the default ring, chunks of at least 64 frames, a poll of at least a millisecond.
    description.ring_milliseconds = std::max(description.ring_milliseconds, AUDIO_STREAM_RING_MILLISECONDS);
    description.decode_frames = std::max(description.decode_frames, 64U);
    description.poll_milliseconds = std::max(description.poll_milliseconds, 1U);
    m_state->description = description;
    m_state->thread = std::thread{[state = m_state.get()] { state->run(); }};
}

AudioStreamer::~AudioStreamer()
{
    {
        const std::scoped_lock lock{m_state->mutex};
        m_state->stop = true;
    }
    m_state->wake.notify_all();
    m_state->thread.join();
}

auto
AudioStreamer::open(const AudioAsset& sound,
                    AudioStreamDescription description) -> std::expected<std::unique_ptr<AudioStream>, AssetError>
{
    if (description.start_frame > sound.frames)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::LIMIT_EXCEEDED, .message = "a stream that starts past its sound's end"});
    }
    std::expected<AudioDecoder, AssetError> decoder = AudioDecoder::open(sound);
    if (!decoder)
    {
        return std::unexpected(decoder.error());
    }
    if (description.start_frame > 0)
    {
        if (const std::expected<void, AssetError> moved = decoder->seek(description.start_frame); !moved)
        {
            return std::unexpected(moved.error());
        }
    }
    // The ring: the description's milliseconds at the sound's rate, and at least two decode chunks.
    const AudioStreamerDescription& settings = m_state->description;
    const std::uint64_t capacity = std::max<std::uint64_t>((std::uint64_t{sound.sample_rate} * settings.ring_milliseconds + 999) / 1000,
                                                           std::uint64_t{settings.decode_frames} * 2);
    auto state = std::make_unique<AudioStream::State>(m_state, sound, std::move(*decoder), description.loop, capacity, settings.decode_frames);
    AudioStream::State* registered = state.get();
    auto stream = std::unique_ptr<AudioStream>(new AudioStream{std::move(state)});
    {
        const std::scoped_lock lock{m_state->mutex};
        m_state->streams.push_back(registered);
        m_state->woken = true;
    }
    m_state->wake.notify_all();
    return stream;
}

void
AudioStreamer::set_paused(bool paused) noexcept
{
    {
        const std::scoped_lock lock{m_state->mutex};
        m_state->paused.store(paused, std::memory_order_relaxed);
        m_state->woken = true;
    }
    m_state->wake.notify_all();
}

auto
AudioStreamer::stream_count() const noexcept -> std::size_t
{
    const std::scoped_lock lock{m_state->mutex};
    return m_state->streams.size();
}

// ================================================================================================= AudioStream

AudioStream::AudioStream(std::unique_ptr<State> state) noexcept
    : m_state{std::move(state)}
{
}

AudioStream::~AudioStream()
{
    // Unregistered once the decode thread is not working on it.
    AudioStreamer::State& streamer = *m_state->streamer;
    std::unique_lock lock{streamer.mutex};
    streamer.idle.wait(lock, [this] { return !m_state->busy; });
    std::erase(streamer.streams, m_state.get());
}

auto
AudioStream::format() const noexcept -> AudioStreamFormat
{
    return m_state->format;
}

auto
AudioStream::read(std::span<float> output) noexcept -> AudioPullResult
{
    const AudioPullResult result = take(output);
    if (result.underrun)
    {
        m_state->underruns.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

auto
AudioStream::take(std::span<float> output) noexcept -> AudioPullResult
{
    State& state = *m_state;
    const std::uint32_t channels = state.format.channels;
    const std::uint64_t wanted = output.size() / channels;
    // The producer's state before what it wrote: once it says nothing more comes, `written` is final.
    const AudioStreamState producer = state.producer.load(std::memory_order_acquire);
    const std::uint64_t written = state.written.load(std::memory_order_acquire);
    const std::uint64_t taken = state.taken.load(std::memory_order_relaxed);
    const std::uint64_t frames = std::min(written - taken, wanted);
    copy_from_ring(state.ring, state.capacity, channels, taken, frames, output);
    state.taken.store(taken + frames, std::memory_order_release);
    AudioPullResult result{.frames = frames, .silence = wanted - frames};
    if (result.silence > 0)
    {
        std::ranges::fill(output.subspan(static_cast<std::size_t>(frames * channels), static_cast<std::size_t>(result.silence * channels)), 0.0F);
        result.underrun = producer == AudioStreamState::PLAYING;
        state.silence_frames.fetch_add(result.silence, std::memory_order_relaxed);
    }
    state.frames_delivered.fetch_add(frames, std::memory_order_relaxed);
    return result;
}

auto
AudioStream::pull(AudioStreamConsumer& consumer,
                  std::uint64_t frames) noexcept -> AudioPullResult
{
    State& state = *m_state;
    const std::uint32_t channels = state.format.channels;
    const auto piece_frames = static_cast<std::uint64_t>(state.pull_scratch.size() / channels);
    AudioPullResult total{};
    while (frames > 0)
    {
        const std::uint64_t piece = std::min(frames, piece_frames);
        const std::span<float> scratch = std::span{state.pull_scratch}.first(static_cast<std::size_t>(piece * channels));
        const AudioPullResult result = take(scratch);
        consumer.consume(scratch, state.format);
        total.frames += result.frames;
        total.silence += result.silence;
        total.underrun = total.underrun || result.underrun;
        frames -= piece;
    }
    // One underrun a pull, however many pieces it took.
    if (total.underrun)
    {
        state.underruns.fetch_add(1, std::memory_order_relaxed);
    }
    return total;
}

auto
AudioStream::state() const noexcept -> AudioStreamState
{
    const AudioStreamState producer = m_state->producer.load(std::memory_order_acquire);
    if (producer == AudioStreamState::PLAYING || m_state->written.load(std::memory_order_acquire) > m_state->taken.load(std::memory_order_acquire))
    {
        return AudioStreamState::PLAYING;
    }
    return producer;
}

auto
AudioStream::buffered_frames() const noexcept -> std::uint64_t
{
    return m_state->written.load(std::memory_order_acquire) - m_state->taken.load(std::memory_order_acquire);
}

auto
AudioStream::capacity_frames() const noexcept -> std::uint64_t
{
    return m_state->capacity;
}

auto
AudioStream::statistics() const noexcept -> AudioStreamStatistics
{
    return AudioStreamStatistics{.frames_decoded = m_state->frames_decoded.load(std::memory_order_relaxed),
                                 .frames_delivered = m_state->frames_delivered.load(std::memory_order_relaxed),
                                 .silence_frames = m_state->silence_frames.load(std::memory_order_relaxed),
                                 .underruns = m_state->underruns.load(std::memory_order_relaxed)};
}

} // namespace gfx::assets
