#include "ffmpegdecoder.h"

#include <climits>
#include <cstdint>

#include "makeguard.h"
#include "interlockedadd.h"
#include "subtitles.h"
#include "decoderiocontext.h"
#include "averror.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <d3d11.h>
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}
#endif

#include <boost/chrono.hpp>
#include <memory>
#include <utility>
#include <algorithm>
#include <tuple>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/log/trivial.hpp>


extern "C"
{
#include "libavutil/pixdesc.h"
#include "libavdevice/avdevice.h"
}

#ifdef _WIN32
#include <ws2tcpip.h>
#define USE_HWACCEL
#else
#include <arpa/inet.h>
#include <netdb.h>
#endif

// http://stackoverflow.com/questions/34602561
#ifdef USE_HWACCEL
#include "ffmpeg_dxva2.h"
#endif

namespace
{

std::vector<std::string> resolveHostnameToIPs(const std::string& hostname)
{
    std::vector<std::string> result;
    addrinfo hints = {};
    hints.ai_family = AF_INET; // return IPv4 only
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* res = nullptr;
    if (getaddrinfo(hostname.c_str(), nullptr, &hints, &res) != 0)
        return result;

    char ipStr[INET6_ADDRSTRLEN] = {0};
    for (addrinfo* it = res; it != nullptr; it = it->ai_next)
    {
        void* addr = nullptr;
        if (it->ai_family == AF_INET)
        {
            sockaddr_in* sa = reinterpret_cast<sockaddr_in*>(it->ai_addr);
            addr = &sa->sin_addr;
        }
        //else if (it->ai_family == AF_INET6)
        //{
        //    sockaddr_in6* sa6 = reinterpret_cast<sockaddr_in6*>(it->ai_addr);
        //    addr = &sa6->sin6_addr;
        //}
        else
        {
            continue;
        }

        if (inet_ntop(it->ai_family, addr, ipStr, sizeof(ipStr)))
        {
            result.emplace_back(ipStr);
        }
    }

    freeaddrinfo(res);
    return result;
}

void FreeVideoCodecContext(AVCodecContext*& videoCodecContext)
{
#ifdef USE_HWACCEL
    if (videoCodecContext != nullptr)
    {
        if (auto stream = videoCodecContext->opaque)
        {
            videoCodecContext->opaque = nullptr;
            avcodec_free_context(&videoCodecContext);
            dxva2_uninit(stream);
            return;
        }
    }
#endif

    // Close the codec
    avcodec_free_context(&videoCodecContext);
}


void Shutdown(const std::unique_ptr<boost::thread>& th)
{
    if (th)
    {
        th->interrupt();
        th->join();
    }
}

int ThisThreadInterruptionRequested(void* ptr)
{
    return static_cast<int>(ptr && static_cast<boost::atomic_bool*>(ptr)->load()
        || boost::this_thread::interruption_requested());
}

#define HHO_HACK 1

#if HHO_HACK
int g_lastHttpCode = 0;
std::string g_lastLocationHttpHeader;
boost::atomic_bool* g_interruptionRequestedFlag = nullptr;
#endif

void log_callback(void *ptr, int level, const char *fmt, va_list vargs)
{
    if (level <= AV_LOG_ERROR)
    {
        char buffer[4096];
        int length = vsnprintf(buffer, sizeof(buffer), fmt, vargs);
        if (length > 0)
        {
            for (; length > 0 && (isspace(static_cast<unsigned char>(buffer[length - 1])) != 0); --length) {
                ;
            }
            buffer[length] = '\0';
            CHANNEL_LOG(ffmpeg_internal) << buffer;
        }
    }
#if HHO_HACK
    else if (const auto interruptionRequestedFlag = g_interruptionRequestedFlag)
    {
        if (strcmp(fmt, "http_code=%d\n") == 0)
        {
            g_lastHttpCode = va_arg(vargs, int);
        }
        else if (g_lastHttpCode == 302 && g_lastLocationHttpHeader.empty()
            && strcmp(fmt, "header='%s'\n") == 0)
        {
            auto header = va_arg(vargs, const char*);
            if (header != nullptr && strncmp("Location: ", header, 10) == 0)
            {
                g_lastLocationHttpHeader = header + 10;
                *interruptionRequestedFlag = true;
            }
        }
    }
#endif
}

}  // namespace

namespace channel_logger
{

using boost::log::keywords::channel;

ChannelLogger
    ffmpeg_closing(channel = "ffmpeg_closing"),
    ffmpeg_opening(channel = "ffmpeg_opening"),
    ffmpeg_pause(channel = "ffmpeg_pause"),
    ffmpeg_seek(channel = "ffmpeg_seek"),
    ffmpeg_sync(channel = "ffmpeg_sync"),
    ffmpeg_threads(channel = "ffmpeg_threads"),
    ffmpeg_volume(channel = "ffmpeg_volume"),
    ffmpeg_internal(channel = "ffmpeg_internal");

} // namespace channel_logger

std::unique_ptr<IFrameDecoder> GetFrameDecoder(std::unique_ptr<IAudioPlayer> audioPlayer)
{
    return std::unique_ptr<IFrameDecoder>(new FFmpegDecoder(std::move(audioPlayer)));
}

//////////////////////////////////////////////////////////////////////////////

FFmpegDecoder::FFmpegDecoder(std::unique_ptr<IAudioPlayer> audioPlayer)
    : m_frameListener(nullptr),
      m_decoderListener(nullptr),
      m_audioSettings(48000, 2, AV_SAMPLE_FMT_S16),
      m_pixelFormat(AV_PIX_FMT_YUV420P),
      m_allowDirect3dData(false),
      m_audioPlayer(std::move(audioPlayer)),
      m_hwAccelerated(true)
{
    av_log_set_level(AV_LOG_ERROR);
    av_log_set_callback(log_callback);

    m_audioPlayer->SetCallback(this);

    resetVariables();

    // init codecs
#if ( LIBAVFORMAT_VERSION_INT <= AV_VERSION_INT(58,9,100) )
    avcodec_register_all();
    av_register_all();
#endif

    avdevice_register_all();

    avformat_network_init();
}

FFmpegDecoder::~FFmpegDecoder()
{
    close();
    av_buffer_unref(&m_d3d11HwDeviceContext);
}

void FFmpegDecoder::resetVariables()
{
    m_videoCodec = nullptr;
    m_formatContexts.clear();
    m_formatContextInterrupts.clear();
    m_videoCodecContext = nullptr;
    m_audioCodecContext = nullptr;
    m_audioSwrContext = nullptr;
    m_videoStream = nullptr;
    m_audioStream = nullptr;

    m_startTime = 0;
    m_currentTime = 0;
    m_duration = 0;

    m_prevTime = AV_NOPTS_VALUE;

    m_imageCovertContext = nullptr;

    m_audioPTS = 0;

    m_frameDisplayingRequested = false;

    ++m_generation;

    m_isPaused = false;

    m_seekDuration = AV_NOPTS_VALUE;
    m_videoResetDuration = AV_NOPTS_VALUE;

    m_seekRendezVous.count = 0;
    m_videoResetRendezVous.count = 0;

    m_videoResetting = false;

    m_videoStartClock = VIDEO_START_CLOCK_NOT_INITIALIZED;

    m_isVideoSeekingWhilePaused = false;

    m_isPlaying = false;

    m_audioPaused = false;
    m_audioIndices.clear();

    {
        boost::lock_guard<boost::mutex> locker(m_addIntervalMutex);
        m_subtitleItems.clear();
    }

    m_subtitleIdx = -1;
    m_addIntervalCallback = {};

    m_subtitlesCodecContext = nullptr;

    m_speedRational = { 1, 1 };

    CHANNEL_LOG(ffmpeg_closing) << "Variables reset";
}

void FFmpegDecoder::close()
{
    CHANNEL_LOG(ffmpeg_closing) << "Start file closing";

    CHANNEL_LOG(ffmpeg_closing) << "Aborting threads";
    // controls other threads, hence stop first
    for (auto& mainParseThread : m_mainParseThreads)
    {
        Shutdown(mainParseThread);
    }
    Shutdown(m_mainVideoThread);
    Shutdown(m_mainAudioThread);
    Shutdown(m_mainDisplayThread);

    m_audioPlayer->Close();

    if (m_frameListener != nullptr) {
        m_frameListener->decoderClosing();
    }

    closeProcessing();

    if (m_decoderListener != nullptr) {
        m_decoderListener->playingFinished();
    }
}

void FFmpegDecoder::closeProcessing()
{
    m_audioPacketsQueue.clear();
    m_videoPacketsQueue.clear();

    CHANNEL_LOG(ffmpeg_closing) << "Closing old vars";

    m_mainVideoThread.reset();
    m_mainAudioThread.reset();
    m_mainParseThreads.clear();
    m_mainDisplayThread.reset();

    // Free videoFrames
    {
        boost::lock_guard<boost::mutex> locker(m_videoFramesMutex);
        m_videoFramesQueue.clear();
    }

    sws_freeContext(m_imageCovertContext);

    if (m_audioSwrContext != nullptr)
    {
        swr_free(&m_audioSwrContext);
    }

    FreeVideoCodecContext(m_videoCodecContext);

    // Close the audio codec
    avcodec_free_context(&m_audioCodecContext);

    avcodec_free_context(&m_subtitlesCodecContext);

    bool isFileReallyClosed = false;

    // Close video file
    for (auto& formatContext : m_formatContexts)
        if (formatContext != nullptr)
        {
            avformat_close_input(&formatContext);
            isFileReallyClosed = true;
        }

    m_ioCtx.reset();

    CHANNEL_LOG(ffmpeg_closing) << "Old file closed";

    resetVariables();

    if (m_decoderListener != nullptr) {
        m_decoderListener->decoderClosed(isFileReallyClosed);
    }
}

const char szUserAgent[] = "User-Agent: Mozilla/5.0 (Windows NT 10.0) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36";

bool FFmpegDecoder::openUrls(std::initializer_list<std::string> urls, const std::string& inputFormat, bool useHHO)
{
    close();

    m_formatContextInterrupts = std::vector<boost::atomic_bool>(urls.size());
    for (auto& elem : m_formatContextInterrupts) {
        elem.store(false);
    }

    for (auto url : urls)
    {
        const auto interruptionRequestedFlag = &m_formatContextInterrupts.at(m_formatContexts.size());

        auto iformat = inputFormat.empty() ? nullptr : av_find_input_format(inputFormat.c_str());

#if HHO_HACK
        int redirectsLeft = 10;
        for (;;)
#else
        do
#endif
        {
            std::vector<std::string> finalUrls{ url };
            std::string hostname;

            const bool isHttps = boost::starts_with(url, "https://");
            if (isHttps)
            {
                if (useHHO)
                {
                    const auto pos = 8; // Move past "://"
                    size_t endPos = url.find_first_of(":/", pos);
                    if (endPos != std::string::npos) {
                        hostname = url.substr(pos, endPos - pos);
                        auto ips = resolveHostnameToIPs(hostname);
                        if (!ips.empty()) {
                            finalUrls.clear();
                            for (const auto& ip : ips)
                            {
                                std::string urlWithIp = url.substr(0, pos) + ip + url.substr(endPos);
                                finalUrls.push_back(urlWithIp);
                            }
                        }
                    }
                }
            }

            // Open video file
#if HHO_HACK
            g_lastLocationHttpHeader.clear();
            g_lastHttpCode = 0;
            g_interruptionRequestedFlag = interruptionRequestedFlag;
#endif
            AVFormatContext* formatContext = nullptr;
            int error = -1;
            for (const auto& finalUrl : finalUrls)
            {
                AVDictionary* streamOpts = nullptr;
                auto avOptionsGuard = MakeGuard(&streamOpts, av_dict_free);
                av_dict_set(&streamOpts, "rw_timeout", "5000000", 0); // 5 seconds I/O timeout.
                if (isHttps || boost::starts_with(url, "http://")) // seems to be a bug
                {
                    av_dict_set(&streamOpts, "timeout", "5000000", 0); // 5 seconds tcp timeout.

                    // Let FFmpeg itself recover ordinary HTTP disconnects first.
                    // The worker-level retry handles errors that still escape from av_read_frame().
                    av_dict_set(&streamOpts, "reconnect", "1", 0);
                    av_dict_set(&streamOpts, "reconnect_delay_max", "10", 0);
                    av_dict_set(&streamOpts, "respect_retry_after", "1", 0);
                    av_dict_set(&streamOpts, "reconnect_on_network_error", "1", 0);
                    av_dict_set(&streamOpts, "reconnect_on_http_error", "429,500,502,503,504", 0);
                }
#if HHO_HACK
                if (useHHO && !hostname.empty())
                {
                    CHANNEL_LOG(ffmpeg_opening) << "Opening using a HHO Host: " << hostname << " URL: " << url;
                    av_dict_set(&streamOpts, "headers", ("Host: " + hostname + "\r\n" + szUserAgent).c_str(), 0);
                    av_dict_set(&streamOpts, "tls_verify", "0", 0);
                }
                else
#endif
                {
                    av_dict_set(&streamOpts, "headers", szUserAgent, 0);
                }

                if (iformat)
                {
                    av_dict_set(&streamOpts, "rtbufsize", "15000000", 0); // https://superuser.com/questions/1158820/ffmpeg-real-time-buffer-issue-rtbufsize-parameter
                }
                if (iformat ? (iformat->name != nullptr && strcmp(iformat->name, "sdp") == 0) : boost::iends_with(url, ".sdp"))
                {
                    av_dict_set(&streamOpts, "protocol_whitelist", "file,http,https,tls,rtp,tcp,udp,crypto,httpproxy,data", 0);
                }
                av_dict_set(&streamOpts, "scan_all_pmts", "1", AV_DICT_DONT_OVERWRITE);

                formatContext = avformat_alloc_context();
                formatContext->interrupt_callback.opaque = interruptionRequestedFlag;
                formatContext->interrupt_callback.callback = ThisThreadInterruptionRequested;

                error = avformat_open_input(&formatContext, finalUrl.c_str(), iformat, &streamOpts);
                if (error == 0)
                {
                    break;
                }
            }
            auto formatContextGuard = MakeGuard(&formatContext, avformat_close_input);
#if HHO_HACK
            g_interruptionRequestedFlag = nullptr;
#endif
            *interruptionRequestedFlag = false;
            if (error == 0)
            {
                CHANNEL_LOG(ffmpeg_opening) << "Opening video/audio file...";

                // Retrieve stream information
                if (avformat_find_stream_info(formatContext, nullptr) < 0)
                {
                    CHANNEL_LOG(ffmpeg_opening) << "Couldn't find stream information";
                    return false;
                }

                m_formatContexts.push_back(formatContext);
                formatContextGuard.release();

                break;
            }
#if HHO_HACK
            if (!isHttps || !useHHO || g_lastLocationHttpHeader.empty() || --redirectsLeft < 0)
            {
#endif
                BOOST_LOG_TRIVIAL(error) 
                    << "Couldn't open video/audio file error " << AvError{ error } << " url = " << url;
                return false;
#if HHO_HACK
            }
            url = g_lastLocationHttpHeader;
            CHANNEL_LOG(ffmpeg_opening) << "Redirecting to URL: " << url;
#endif
        }
#if !(HHO_HACK)
        while (false);
#endif
    }

    return doOpen(urls);
}

bool FFmpegDecoder::openStream(std::unique_ptr<std::streambuf> stream)
{
    close();

    auto ioCtx = std::make_unique<DecoderIOContext>(std::move(stream));

    auto formatContext = avformat_alloc_context();

    auto formatContextGuard = MakeGuard(&formatContext, avformat_close_input);

    ioCtx->initAVFormatContext(formatContext);

    formatContext->interrupt_callback.callback = ThisThreadInterruptionRequested;

    AVDictionary *streamOpts = nullptr;
    auto avOptionsGuard = MakeGuard(&streamOpts, av_dict_free);

    const int error = avformat_open_input(&formatContext, nullptr, nullptr, &streamOpts);
    if (error != 0)
    {
        BOOST_LOG_TRIVIAL(error)
            << "Couldn't open video/audio stream error " << AvError{ error };
        return false;
    }
    CHANNEL_LOG(ffmpeg_opening) << "Opening video/audio file...";

    // Retrieve stream information
    if (avformat_find_stream_info(formatContext, nullptr) < 0)
    {
        CHANNEL_LOG(ffmpeg_opening) << "Couldn't find stream information";
        return false;
    }

    m_formatContexts.push_back(formatContext);
    formatContextGuard.release();
    m_ioCtx = std::move(ioCtx);

    return doOpen();
}

bool FFmpegDecoder::doOpen(const std::initializer_list<std::string>& urls)
{
    m_referenceTime = boost::chrono::high_resolution_clock::now().time_since_epoch();

    // Find the first video stream
    m_videoContextIndex = -1;
    m_videoStreamNumber = -1;
    m_audioContextIndex = -1;
    m_audioStreamNumber = -1;
    for (int contextIdx = m_formatContexts.size(); --contextIdx >= 0;)
    {
        const auto formatContext = m_formatContexts[contextIdx];
        for (int i = formatContext->nb_streams; --i >= 0;)
        {
            auto stream = formatContext->streams[i];
            switch (stream->codecpar->codec_type)
            {
            case AVMEDIA_TYPE_VIDEO:
                stream->discard = AVDISCARD_ALL;
                m_videoContextIndex = contextIdx;
                m_videoStreamNumber = i;
                break;
            case AVMEDIA_TYPE_AUDIO:
                if (m_audioContextIndex == -1 || m_audioContextIndex == contextIdx)
                {
                    m_audioIndices.push_back(i);
                    m_audioStream = stream;
                    m_audioContextIndex = contextIdx;
                    m_audioStreamNumber = i;
                }
                break;
            }
        }
    }

    const auto firstUnused = (std::max)(m_videoContextIndex, m_audioContextIndex) + 1;
    if (firstUnused == 0)
        return false;

    for (int contextIdx = m_formatContexts.size(); --contextIdx >= firstUnused;)
    {
        avformat_close_input(&m_formatContexts[contextIdx]);
    }

    m_formatContexts.resize(firstUnused);

    if (m_videoStreamNumber != -1)
    {
        m_videoStreamNumber = av_find_best_stream(
            m_formatContexts[m_videoContextIndex], AVMEDIA_TYPE_VIDEO, 
            m_videoStreamNumber, 
            -1, nullptr, 0);

        m_videoStream = m_formatContexts[m_videoContextIndex]->streams[m_videoStreamNumber];
        m_videoStream->discard = AVDISCARD_DEFAULT;
    }

    std::reverse(m_audioIndices.begin(), m_audioIndices.end());

    LoadSubtitleItems(urls);

    AVStream* timeStream = nullptr;

    if (m_videoStreamNumber == -1)
    {
        CHANNEL_LOG(ffmpeg_opening) << "Can't find video stream";
    }
    else
    {
        timeStream = m_videoStream;
    }

    int contextIdx = m_videoContextIndex;

    if (m_audioStreamNumber == -1)
    {
        CHANNEL_LOG(ffmpeg_opening) << "No audio stream";
        if (m_videoStreamNumber == -1)
        {
            return false; // no multimedia
        }
    }
    else if (!basedOnVideoStream())
    {
        // Changing video -> audio duration
        timeStream = m_audioStream;
        contextIdx = m_audioContextIndex;
    }

    m_startTime = (timeStream->start_time > 0)
        ? timeStream->start_time
        : ((m_formatContexts[contextIdx]->start_time == AV_NOPTS_VALUE)? 0 
            : int64_t((m_formatContexts[contextIdx]->start_time / av_q2d(timeStream->time_base)) / AV_TIME_BASE));
    m_duration = (timeStream->duration > 0)
        ? timeStream->duration
        : ((m_formatContexts[contextIdx]->duration == AV_NOPTS_VALUE)? 0
            : int64_t((m_formatContexts[contextIdx]->duration / av_q2d(timeStream->time_base)) / AV_TIME_BASE));

    if (!resetVideoProcessing())
    {
        return false;
    }

    if (!setupAudioProcessing())
    {
        return false;
    }

    return true;
}

void FFmpegDecoder::LoadSubtitleItems(const std::initializer_list<std::string>& urls)
{
    int lastSubtitleNr = 0;
    for (int contextIdx = 0; contextIdx < m_formatContexts.size(); ++contextIdx)
    {
        const auto formatContext = m_formatContexts[contextIdx];
        for (int i = 0; i < formatContext->nb_streams; ++i)
        {
            if (formatContext->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE)
            {
                std::string description;
                if (auto title = av_dict_get(formatContext->streams[i]->metadata, "title", nullptr, 0))
                {
                    description = title->value;
                }
                else
                {
                    description = "Track " + std::to_string(++lastSubtitleNr);
                    if (auto lang = av_dict_get(formatContext->streams[i]->metadata, "language", nullptr, 0))
                    {
                        description += " (";
                        description += lang->value;
                        description += ')';
                    }
                }
                boost::lock_guard<boost::mutex> locker(m_addIntervalMutex);
                m_subtitleItems.push_back({ contextIdx, i, std::move(description),
                    (urls.size() == 0) ? std::string() : *(urls.begin() + contextIdx) });
            }
        }
    }
}

bool FFmpegDecoder::resetVideoProcessing()
{
    FreeVideoCodecContext(m_videoCodecContext);

    // Find the decoder for the video stream
    if (m_videoStreamNumber >= 0)
    {
        CHANNEL_LOG(ffmpeg_opening) << "Video stream number: " << m_videoStreamNumber;
        m_videoCodecContext = avcodec_alloc_context3(nullptr);
        if (m_videoCodecContext == nullptr) {
            return false;
        }

        auto videoCodecContextGuard = MakeGuard(&m_videoCodecContext, avcodec_free_context);

        if (avcodec_parameters_to_context(m_videoCodecContext, m_videoStream->codecpar) < 0) {
            return false;
        }

        m_videoCodecContext->pkt_timebase = m_videoStream->time_base;

        m_videoCodec = avcodec_find_decoder(m_videoCodecContext->codec_id);
        if (m_videoCodec == nullptr)
        {
            assert(false && "No such codec found");
            return false;  // Codec not found
        }

        m_videoCodecContext->codec_id = m_videoCodec->id;

#ifdef USE_HWACCEL
        if (m_hwAccelerated)
        {
            m_videoCodecContext->coded_width = m_videoCodecContext->width;
            m_videoCodecContext->coded_height = m_videoCodecContext->height;

#ifdef _WIN32
            if (m_useD3D11Renderer)
            {
                // Prefer D3D11VA on this view. The format callback falls back
                // to a software format when D3D11VA is not offered.
                if (m_d3d11HwDeviceContext)
                    m_videoCodecContext->hw_device_ctx = av_buffer_ref(m_d3d11HwDeviceContext);
                if (m_videoCodecContext->hw_device_ctx)
                {
                    m_videoCodecContext->get_format = [](AVCodecContext* codecContext, const AVPixelFormat* formats) -> AVPixelFormat
                    {
                        for (const AVPixelFormat* p = formats; *p != AV_PIX_FMT_NONE; ++p)
                        {
                            if (*p != AV_PIX_FMT_D3D11)
                                continue;

                            // Configure the frames pool rather than the device context:
                            // BindFlags belongs to AVD3D11VAFramesContext in older FFmpeg
                            // releases, and to the device context only in newer releases.
                            AVBufferRef* framesRef = nullptr;
                            if (avcodec_get_hw_frames_parameters(codecContext,
                                    codecContext->hw_device_ctx, AV_PIX_FMT_D3D11,
                                    &framesRef) >= 0 && framesRef)
                            {
                                // AVBufferRef::data is exposed as uint8_t* by FFmpeg's
                                // public API; it points to the AVHWFramesContext here.
                                auto* framesContext = reinterpret_cast<AVHWFramesContext*>(framesRef->data);
                                auto* d3d11Frames = static_cast<AVD3D11VAFramesContext*>(framesContext->hwctx);
                                d3d11Frames->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
                                if (av_hwframe_ctx_init(framesRef) >= 0)
                                {
                                    av_buffer_unref(&codecContext->hw_frames_ctx);
                                    codecContext->hw_frames_ctx = framesRef;
                                    return AV_PIX_FMT_D3D11;
                                }
                                av_buffer_unref(&framesRef);
                            }

                            // If a shader-readable D3D11 pool cannot be created,
                            // let the codec select a software format instead.
                            break;
                        }
                        for (const AVPixelFormat* p = formats; *p != AV_PIX_FMT_NONE; ++p)
                        {
                            const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(*p);
                            if (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
                                codecContext->thread_count = 2;
                                codecContext->flags2 |= AV_CODEC_FLAG2_FAST;
                                return *p;
                            }
                        }
                        return formats[0];
                    };
                    m_videoCodecContext->thread_count = 1;
                }
                else
                {
                    m_videoCodecContext->thread_count = 2;
                    m_videoCodecContext->flags2 |= AV_CODEC_FLAG2_FAST;
                }
            }
            else
#endif
            {
                // Existing views retain the original DXVA2 behavior.
                m_videoCodecContext->thread_count = 1;
                if (dxva2_init(m_videoCodecContext, m_nativeWindowHandle) >= 0)
                {
#if LIBAVCODEC_VERSION_MAJOR < 59
                    m_videoCodecContext->thread_safe_callbacks = 1;
#endif
                }
                else
                {
                    m_videoCodecContext->thread_count = 2;
                    m_videoCodecContext->flags2 |= AV_CODEC_FLAG2_FAST;
                }
            }
        }
        else
#endif
        {
            m_videoCodecContext->thread_count = 2;
            m_videoCodecContext->flags2 |= AV_CODEC_FLAG2_FAST;
        }

        CHANNEL_LOG(ffmpeg_opening)
            << "Decoder: "
            << (m_videoCodec->name ? m_videoCodec->name : "?")
            << " / "
            << (m_videoCodec->long_name ? m_videoCodec->long_name : "?");

    // Open codec
        if (avcodec_open2(m_videoCodecContext, m_videoCodec, nullptr) < 0)
        {
#ifdef _WIN32
            // A driver may expose D3D11VA but fail to initialize a particular
            // codec/profile. Retry with a fresh software-only context.
            if (m_useD3D11Renderer)
            {
                CHANNEL_LOG(ffmpeg_opening) << "D3D11VA codec initialization failed; retrying with software decoding";
                avcodec_free_context(&m_videoCodecContext);
                m_videoCodecContext = avcodec_alloc_context3(nullptr);
                if (!m_videoCodecContext ||
                    avcodec_parameters_to_context(m_videoCodecContext, m_videoStream->codecpar) < 0)
                    return false;
                m_videoCodecContext->pkt_timebase = m_videoStream->time_base;
                m_videoCodecContext->codec_id = m_videoCodec->id;
                m_videoCodecContext->thread_count = 2;
                m_videoCodecContext->flags2 |= AV_CODEC_FLAG2_FAST;
                if (avcodec_open2(m_videoCodecContext, m_videoCodec, nullptr) >= 0)
                    goto video_codec_opened;
            }
#endif
            assert(false && "Error on codec opening");
            return false;  // Could not open codec
        }
#ifdef _WIN32
video_codec_opened:
#endif

        // this may be a valid case
        //if (m_videoCodecContext->width <= 0 || m_videoCodecContext->height <= 0)
        //{
        //    assert(false && "This file lacks resolution");
        //    return false;  // Could not open codec
        //}

        videoCodecContextGuard.release();
    }

    return true;
}

bool FFmpegDecoder::setupAudioProcessing()
{
    m_audioCurrentPref = m_audioSettings;

    const auto audioStreamNumber = m_audioStreamNumber.load();
    if (audioStreamNumber >= 0)
    {
        CHANNEL_LOG(ffmpeg_opening) << "Audio stream number: " << audioStreamNumber;
        m_audioCodecContext = avcodec_alloc_context3(nullptr);
        if (m_audioCodecContext == nullptr) {
            return false;
        }

        auto audioCodecContextGuard = MakeGuard(&m_audioCodecContext, avcodec_free_context);

        if (!setupAudioCodec()) {
            return false;
        }

        if (!initAudioOutput()) {
            return false;
        }

        audioCodecContextGuard.release();
    }

    return true;
}

bool FFmpegDecoder::setupAudioCodec()
{
    if (avcodec_parameters_to_context(m_audioCodecContext, m_audioStream->codecpar) < 0) {
        return false;
    }

    // Find audio codec
    m_audioCodec = avcodec_find_decoder(m_audioCodecContext->codec_id);
    if (m_audioCodec == nullptr)
    {
        assert(false && "No such codec found");
        return false;  // Codec not found
    }

    // Open audio codec
    if (avcodec_open2(m_audioCodecContext, m_audioCodec, nullptr) < 0)
    {
        assert(false && "Error on codec opening");
        return false;  // Could not open codec
    }

    return true;
}

bool FFmpegDecoder::initAudioOutput()
{
    return m_audioPlayer->Open(av_get_bytes_per_sample(m_audioSettings.format),
        m_audioSettings.num_channels(), &m_audioSettings.frequency);
}

void FFmpegDecoder::play(bool isPaused)
{
    CHANNEL_LOG(ffmpeg_opening) << "Starting playing";

    m_isPaused = isPaused;

    if (isPaused)
    {
        boost::lock_guard<boost::mutex> locker(m_isPausedMutex);
        m_pauseTimer = GetHiResTime();
    }

    if (m_mainParseThreads.empty())
    {
        m_isPlaying = true;
        for (int i = 0; i < m_formatContexts.size(); ++i)
        {
            m_mainParseThreads.push_back(std::make_unique<boost::thread>(&FFmpegDecoder::parseRunnable, this, i));
        }
        m_mainDisplayThread = std::make_unique<boost::thread>(&FFmpegDecoder::displayRunnable, this);
        CHANNEL_LOG(ffmpeg_opening) << "Playing";
    }
}

void FFmpegDecoder::AppendFrameClock(double frame_clock)
{
    if (!basedOnVideoStream() && m_decoderListener != nullptr && m_seekDuration == AV_NOPTS_VALUE)
    {
        m_decoderListener->changedFramePosition(
            m_startTime,
            int64_t((m_audioPTS + frame_clock) / av_q2d(m_audioStream->time_base)), 
            m_duration + m_startTime);
    }

    const auto speed = getSpeedRational();
    InterLockedAdd(m_audioPTS, frame_clock * speed.numerator / speed.denominator);
}

void FFmpegDecoder::setVolume(double volume)
{
    if (volume < 0 || volume > 1.)
    {
        return;
    }

    CHANNEL_LOG(ffmpeg_volume) << "Volume: " << volume;

    m_audioPlayer->SetVolume(volume);

    if (m_decoderListener != nullptr) {
        m_decoderListener->volumeChanged(volume);
    }
}

double FFmpegDecoder::volume() const { return m_audioPlayer->GetVolume(); }

void FFmpegDecoder::SetD3D11Device(void* device)
{
#ifdef _WIN32
    av_buffer_unref(&m_d3d11HwDeviceContext);
    m_useD3D11Renderer = device != nullptr;
    if (!device)
        return;

    AVBufferRef* hwDevice = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!hwDevice)
        return;

    auto* hwDeviceContext = reinterpret_cast<AVHWDeviceContext*>(hwDevice->data);
    auto* d3d11Context = static_cast<AVD3D11VADeviceContext*>(hwDeviceContext->hwctx);
    d3d11Context->device = static_cast<ID3D11Device*>(device);
    d3d11Context->device->AddRef(); // AVHWDeviceContext releases this reference.

    if (av_hwdevice_ctx_init(hwDevice) < 0)
    {
        av_buffer_unref(&hwDevice);
        return;
    }
    m_d3d11HwDeviceContext = hwDevice;
#else
    (void)device;
#endif
}

void FFmpegDecoder::releaseFrameLease(void* lease)
{
#ifdef _WIN32
    AVFrame* frame = static_cast<AVFrame*>(lease);
    av_frame_free(&frame);
#else
    (void)lease;
#endif
}

void FFmpegDecoder::SetFrameFormat(FrameFormat format, bool allowDirect3dData)
{ 
    static_assert(PIX_FMT_YUV420P == AV_PIX_FMT_YUV420P, "FrameFormat and AVPixelFormat values must coincide.");
    static_assert(PIX_FMT_YUYV422 == AV_PIX_FMT_YUYV422, "FrameFormat and AVPixelFormat values must coincide.");
    static_assert(PIX_FMT_RGB24 == AV_PIX_FMT_RGB24,     "FrameFormat and AVPixelFormat values must coincide.");
    static_assert(PIX_FMT_BGR24 == AV_PIX_FMT_BGR24,     "FrameFormat and AVPixelFormat values must coincide.");

    m_pixelFormat = static_cast<AVPixelFormat>(format);
    m_allowDirect3dData = allowDirect3dData;
}

void FFmpegDecoder::doOnFinishedDisplayingFrame(unsigned int generation, FinishedDisplayingMode mode)
{
    {
        boost::lock_guard<boost::mutex> locker(m_videoFramesMutex);
        if (!m_frameDisplayingRequested || generation != m_generation)
        {
            return;
        }

        if (mode != FINALIZE_DISPLAY && m_videoFramesQueue.canPop())
        {
            VideoFrame &current_frame = m_videoFramesQueue.front();
            if (current_frame.m_image->format == AV_PIX_FMT_DXVA2_VLD)
            {
                av_frame_unref(current_frame.m_image.get());
            }

            m_videoFramesQueue.popFront();
        }

        if (mode != RELEASE_FRAME)
        {
            m_frameDisplayingRequested = false;
        }
    }
    m_videoFramesCV.notify_all();
}

bool FFmpegDecoder::seekDuration(int64_t duration)
{
    if (m_isPaused && duration == m_currentTime)
    {
        return true; // previous frame special case
    }

    if (!m_mainParseThreads.empty() && m_seekDuration.exchange(duration) == AV_NOPTS_VALUE)
    {
        m_videoPacketsQueue.notify();
        m_audioPacketsQueue.notify();
    }

    return true;
}

void FFmpegDecoder::videoReset()
{
    m_videoResetting = true;
    if (!m_mainParseThreads.empty() && m_videoResetDuration.exchange(m_currentTime) == AV_NOPTS_VALUE)
    {
        m_videoPacketsQueue.notify();
        m_audioPacketsQueue.notify();
    }
}

void FFmpegDecoder::seekWhilePaused()
{
    boost::lock_guard<boost::mutex> locker(m_isPausedMutex);

    const bool paused = m_isPaused;
    if (paused)
    {
        if (m_videoStartClock != VIDEO_START_CLOCK_NOT_INITIALIZED) {
            InterLockedAdd(m_videoStartClock, GetHiResTime() - m_pauseTimer);
        }
        m_pauseTimer = GetHiResTime();
    }

    m_isVideoSeekingWhilePaused = paused;
}

bool FFmpegDecoder::seekByPercent(double percent)
{
    return seekDuration(m_startTime + int64_t(m_duration * percent));
}

bool FFmpegDecoder::getFrameRenderingData(FrameRenderingData *data)
{
    if (!data) return false;
    *data = {};
    if (!m_frameDisplayingRequested || m_mainParseThreads.empty() || m_videoResetting)
    {
        return false;
    }

    VideoFrame &current_frame = m_videoFramesQueue.front();
    if (current_frame.m_image == nullptr)
    {
        return false;
    }
#ifdef USE_HWACCEL
    if (current_frame.m_image->format == AV_PIX_FMT_DXVA2_VLD)
    {
        data->d3d9device = get_device(m_videoCodecContext);
        auto surface = static_cast<IDirect3DSurface9*>(static_cast<void*>(current_frame.m_image->data[3]));
        if (surface == nullptr) return false;
        data->surface = surface;
    }
#ifdef _WIN32
    else if (current_frame.m_image->format == AV_PIX_FMT_D3D11)
    {
        data->d3d11Texture = reinterpret_cast<ID3D11Texture2D*>(current_frame.m_image->data[0]);
        data->d3d11Subresource = static_cast<unsigned int>(reinterpret_cast<intptr_t>(current_frame.m_image->data[1]));
        if (!data->d3d11Texture) return false;
        D3D11_TEXTURE2D_DESC desc{};
        data->d3d11Texture->GetDesc(&desc);
        data->d3d11Format = static_cast<int>(desc.Format);
        data->frameLease = av_frame_clone(current_frame.m_image.get());
        if (!data->frameLease) return false;
    }
#endif
#endif

    data->image = current_frame.m_image->data;
    data->pitch = current_frame.m_image->linesize;
    data->width = current_frame.m_image->width;
    data->height = current_frame.m_image->height;
    if (current_frame.m_image->sample_aspect_ratio.num != 0
        && current_frame.m_image->sample_aspect_ratio.den != 0)
    {
        data->aspectNum = current_frame.m_image->sample_aspect_ratio.num;
        data->aspectDen = current_frame.m_image->sample_aspect_ratio.den;
    }
    else if (m_videoStream && m_videoStream->sample_aspect_ratio.num != 0
        && m_videoStream->sample_aspect_ratio.den != 0)
    {
        data->aspectNum = m_videoStream->sample_aspect_ratio.num;
        data->aspectDen = m_videoStream->sample_aspect_ratio.den;
    }
    else
    {
        data->aspectNum = 1;
        data->aspectDen = 1;
    }

    return true;
}

double FFmpegDecoder::getDurationSecs(int64_t duration) const
{
    return av_q2d(basedOnVideoStream()
                      ? m_videoStream->time_base
                      : m_audioStream->time_base) *
           duration;
}

bool FFmpegDecoder::pauseResume()
{
    if (m_mainParseThreads.empty())
    {
        return false;
    }

    if (!m_isPaused)
    {
        CHANNEL_LOG(ffmpeg_pause) << "Pause";
        {
            boost::lock_guard<boost::mutex> locker(m_isPausedMutex);
            m_isPaused = true;
            m_pauseTimer = GetHiResTime();
        }
        m_videoFramesCV.notify_all();
        m_videoPacketsQueue.notify();
        m_audioPacketsQueue.notify();

        return true;
    }

    CHANNEL_LOG(ffmpeg_pause) << "Resume";
    {
        boost::lock_guard<boost::mutex> locker(m_isPausedMutex);
        if (m_videoStartClock != VIDEO_START_CLOCK_NOT_INITIALIZED) {
            InterLockedAdd(m_videoStartClock, GetHiResTime() - m_pauseTimer);
        }
        m_isVideoSeekingWhilePaused = false;
        m_isPaused = false;
        m_prevTime = AV_NOPTS_VALUE;
    }
    m_isPausedCV.notify_all();

    return true;
}

bool FFmpegDecoder::nextFrame()
{
    if (m_mainParseThreads.empty())
    {
        return false;
    }

    if (m_videoPacketsQueue.empty())
    {
        return false;
    }

    if (m_prevTime != AV_NOPTS_VALUE)
    {
        return false;
    }

    CHANNEL_LOG(ffmpeg_pause) << "Next frame";
    {
        boost::lock_guard<boost::mutex> locker(m_isPausedMutex);

        if (!m_isPaused || m_isVideoSeekingWhilePaused)
        {
            return false;
        }
 
        const auto currentTime = GetHiResTime();
        if (m_videoStartClock != VIDEO_START_CLOCK_NOT_INITIALIZED) {
            InterLockedAdd(m_videoStartClock, currentTime - m_pauseTimer);
        }
        m_pauseTimer = currentTime;

        m_isVideoSeekingWhilePaused = true;
    }
    m_isPausedCV.notify_all();
    m_videoPacketsQueue.notify();
    return true;
}

bool FFmpegDecoder::prevFrame()
{
    if (m_mainParseThreads.empty())
    {
        return false;
    }

    if (!m_videoStream || m_videoStream->r_frame_rate.den <= 0 || m_videoStream->time_base.den <= 0
        || m_videoStream->r_frame_rate.num <= 0 || m_videoStream->time_base.num <= 0)
    {
        return false;
    }

    if (m_prevTime != AV_NOPTS_VALUE)
    {
        return false;
    }

    CHANNEL_LOG(ffmpeg_pause) << "Previous frame";
    {
        boost::lock_guard<boost::mutex> locker(m_isPausedMutex);

        if (!m_isPaused || m_isVideoSeekingWhilePaused)
        {
            return false;
        }
        int64_t expected = AV_NOPTS_VALUE;
        if (!m_seekDuration.compare_exchange_strong(expected, m_currentTime))
        {
            return false;
        }
    }
    m_videoPacketsQueue.notify();
    m_audioPacketsQueue.notify();
    return true;
}


int FFmpegDecoder::getNumAudioTracks() const
{
    return m_audioIndices.size();
}

int FFmpegDecoder::getAudioTrack() const
{
    const auto audioStreamNumber = m_audioStreamNumber.load();
    return (audioStreamNumber < 0)
        ? -1
        : std::find(m_audioIndices.begin(), m_audioIndices.end(), audioStreamNumber) - m_audioIndices.begin();
}

void FFmpegDecoder::setAudioTrack(int idx)
{
    if (idx >= 0 && idx < m_audioIndices.size()) {
        m_audioStreamNumber = m_audioIndices[idx];
    }
}

RationalNumber FFmpegDecoder::getSpeedRational() const
{
    return m_speedRational;
}

void FFmpegDecoder::setSpeedRational(const RationalNumber& speed)
{
    boost::lock_guard<boost::mutex> locker(m_isPausedMutex);

    const auto time = GetHiResTime();
    m_speedRational = speed;

    m_referenceTime = (boost::chrono::high_resolution_clock::now()
            - boost::chrono::microseconds(int64_t(time * speed.denominator / speed.numerator * 1000000.)))
        .time_since_epoch();
}

std::vector<std::string> FFmpegDecoder::getProperties() const
{
    std::vector<std::string> result;

    for (auto formatContext : m_formatContexts)
    {
        if (formatContext && formatContext->iformat && formatContext->iformat->long_name)
            result.emplace_back(formatContext->iformat->long_name);
    }

    if (m_videoCodec && m_videoCodec->long_name)
        result.emplace_back(m_videoCodec->long_name);

    if (m_videoStream && m_videoCodecContext)
    {
        const auto eps_zero = 0.000025;

        double fps = 0;
        if (m_videoStream->r_frame_rate.den)
            fps = av_q2d(m_videoStream->r_frame_rate);

        if (fps < eps_zero && m_videoStream->avg_frame_rate.den)
            fps = av_q2d(m_videoStream->avg_frame_rate);

        if (fps < eps_zero && m_videoStream->time_base.num && m_videoStream->time_base.den)
            fps = 1.0 / av_q2d(m_videoStream->time_base);

        int bpp = 0;
        int depth = 0;
        if (auto av_pix_fmt_desc = av_pix_fmt_desc_get(
            (m_videoCodecContext->sw_pix_fmt == AV_PIX_FMT_NONE)
                ? m_videoCodecContext->pix_fmt : m_videoCodecContext->sw_pix_fmt))
        {
            bpp = av_get_bits_per_pixel(av_pix_fmt_desc);
            for (int i = 0; i < av_pix_fmt_desc->nb_components; ++i)
                if (av_pix_fmt_desc->comp[i].depth > depth)
                    depth = av_pix_fmt_desc->comp[i].depth;
        }

        char buffer[1000];
        snprintf(buffer, sizeof(buffer) / sizeof(buffer[0]),
            "%d / %d @ %.2f FPS %d BPP %d bits", 
            m_videoCodecContext->width, m_videoCodecContext->height, fps, bpp, depth);
        result.emplace_back(buffer);
    }

    if (m_audioCodec && m_audioCodec->long_name)
        result.emplace_back(m_audioCodec->long_name);

    return result;
}

std::pair<int, int> FFmpegDecoder::getVideoSize() const
{
    return m_videoCodecContext
        ? std::pair<int, int>(m_videoCodecContext->width, m_videoCodecContext->height)
        : std::pair<int, int>();
}

std::pair<bool, bool> FFmpegDecoder::isVideoAudioCompatible() const
{
    auto videoLam = [this]
    {
        if (!m_videoCodec || !m_videoCodecContext)
        {
            return false;
        }

        if (m_videoCodecContext->color_trc == AVCOL_TRC_BT709)
        {
            return false;
        }

        if (m_videoCodec->id != AV_CODEC_ID_H264 && m_videoCodec->id != AV_CODEC_ID_MPEG2VIDEO &&
            m_videoCodec->id != AV_CODEC_ID_MPEG4)
        {
            return false;
        }

        if (auto d = av_pix_fmt_desc_get((m_videoCodecContext->sw_pix_fmt == AV_PIX_FMT_NONE)
                                             ? m_videoCodecContext->pix_fmt
                                             : m_videoCodecContext->sw_pix_fmt))
        {
            for (int i = 0; i < d->nb_components; ++i)
                if (d->comp[i].depth > 8)
                    return false;
        }
        else
        {
            return false;
        }

        return true;
    };

    return {videoLam(), m_audioCodec && m_audioCodecContext &&
                            (m_audioCodec->id == AV_CODEC_ID_MP3 ||
                             m_audioCodec->id == AV_CODEC_ID_AAC &&
                                 (m_audioCodecContext->profile == AV_PROFILE_AAC_LOW ||
                                  m_audioCodecContext->profile == AV_PROFILE_AAC_HE)) &&
                            m_audioCurrentPref.num_channels() == 2};
}


void FFmpegDecoder::handleDirect3dData(AVFrame* videoFrame, bool forceConversion)
{
#ifdef USE_HWACCEL
    if ((forceConversion || !m_allowDirect3dData) && videoFrame->format == AV_PIX_FMT_DXVA2_VLD)
    {
        dxva2_retrieve_data(m_videoCodecContext, videoFrame);
        assert(videoFrame->format != AV_PIX_FMT_DXVA2_VLD);
    }
#ifdef _WIN32
    if ((forceConversion || !m_allowDirect3dData) && videoFrame->format == AV_PIX_FMT_D3D11)
    {
        AVFrame* transferred = av_frame_alloc();
        if (!transferred) return;
        const int ret = av_hwframe_transfer_data(transferred, videoFrame, 0);
        if (ret >= 0)
        {
            av_frame_copy_props(transferred, videoFrame);
            av_frame_unref(videoFrame);
            av_frame_move_ref(videoFrame, transferred);
        }
        av_frame_free(&transferred);
    }
#endif
#endif
}

double FFmpegDecoder::GetHiResTime() const
{
    const auto speed = getSpeedRational();
    return boost::chrono::duration_cast<boost::chrono::microseconds>(
        boost::chrono::high_resolution_clock::now() - boost::chrono::high_resolution_clock::time_point(m_referenceTime)).count()
            / 1000000. * speed.numerator / speed.denominator;
}

bool FFmpegDecoder::basedOnVideoStream() const 
{ 
    return m_videoStream != nullptr &&
           (m_audioStream == nullptr ||
            (m_videoStream->disposition & AV_DISPOSITION_ATTACHED_PIC) == 0);
}

bool FFmpegDecoder::getHwAccelerated() const
{
    return m_hwAccelerated;
}

void FFmpegDecoder::setHwAccelerated(bool hwAccelerated)
{
    m_hwAccelerated = hwAccelerated;
}

std::vector<std::string> FFmpegDecoder::listSubtitles() const
{
    std::vector<std::string> result;
    boost::lock_guard<boost::mutex> locker(m_addIntervalMutex);
    for (const auto& item : m_subtitleItems)
    {
        result.push_back(item.description);
    }

    return result;
}

bool FFmpegDecoder::getSubtitles(int idx, std::function<bool(double, double, const std::string&)> addIntervalCallback)
{
    int streamNumber;
    std::string url;

    {
        boost::lock_guard<boost::mutex> locker(m_addIntervalMutex);

        if (idx < 0 || idx >= m_subtitleItems.size())
            return false;

        m_subtitleIdx = idx;
        m_addIntervalCallback = addIntervalCallback;

        avcodec_free_context(&m_subtitlesCodecContext);

        const auto& subtitleItem = m_subtitleItems.at(idx);
        if (subtitleItem.url.empty())
        {
            return true;
        }

        streamNumber = subtitleItem.streamIdx;
        url = subtitleItem.url;
    }


    auto formatContext = avformat_alloc_context();
    if (formatContext == nullptr) {
        return false;
    }

    auto formatContextGuard = MakeGuard(&formatContext, avformat_close_input);

    int error = avformat_open_input(&formatContext, url.c_str(), nullptr, nullptr);
    if (error != 0)
    {
        return false;
    }

    auto codecContext = MakeSubtitlesCodecContext(formatContext->streams[streamNumber]->codecpar);
    if (codecContext == nullptr) {
        return false;
    }

    auto codecContextGuard = MakeGuard(&codecContext, avcodec_free_context);

    bool ok = false;
    AVPacket packet;
    while (av_read_frame(formatContext, &packet) >= 0)
    {
        if (packet.stream_index == streamNumber)
        {
            std::string text = GetSubtitle(codecContext, packet);
            if (!text.empty())
            {
                if (!addIntervalCallback(packet.pts / 1000., (packet.pts + packet.duration) / 1000., text))
                {
                    av_packet_unref(&packet);
                    return false;
                }
                ok = true;
            }
        }
        av_packet_unref(&packet);
    }

    return ok;
}

void FFmpegDecoder::setImageConversionFunc(ImageConversionFunc func)
{
    m_imageConversionFunc = boost::make_shared<ImageConversionFunc>(std::move(func));
}
