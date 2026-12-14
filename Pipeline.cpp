#define GST_USE_UNSTABLE_API 1

#include "Pipeline.h"
#include "Config.h"
#include "http/WhipClient.h"
#include "Logger.h"
#include "utils/ScopedGLibMem.h"
#include "utils/ScopedGLibObject.h"
#include "utils/ScopedGstObject.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <glib-unix.h>
#include <gst/sdp/sdp.h>
#include <gst/webrtc/webrtc.h>

Pipeline::Pipeline(http::WhipClient& whipClient, const Config& config) : whipClient_(whipClient), config_(config)
{
    gst_init(nullptr, nullptr);

    pipeline_ = gst_pipeline_new("mpeg-ts-pipeline");

    makeElement(ElementLabel::VIDEO_CONVERT, "videoconvert");

    makeElement(ElementLabel::H264_PARSE, "h264parse");
    makeElement(ElementLabel::H264_DECODE, "avdec_h264");

    makeElement(ElementLabel::H265_PARSE, "h265parse");
    makeElement(ElementLabel::H265_DECODE, "avdec_h265");

    makeElement(ElementLabel::MPEG2_PARSE, "mpegvideoparse");
    makeElement(ElementLabel::MPEG2_DECODE, "avdec_mpeg2video");

    makeElement(ElementLabel::RTP_VIDEO_ENCODE, config.vp8_ ? "vp8enc" : "x264enc");
    makeElement(ElementLabel::RTP_VIDEO_ENCODE_CAPS, "capsfilter");
    makeElement(ElementLabel::RTP_VIDEO_PAYLOAD, config.vp8_ ? "rtpvp8pay" : "rtph264pay");
    makeElement(ElementLabel::RTP_VIDEO_PAYLOAD_QUEUE, "queue");
    makeElement(ElementLabel::RTP_VIDEO_FILTER, "capsfilter");

    makeElement(ElementLabel::AAC_PARSE, "aacparse");
    makeElement(ElementLabel::AAC_DECODE, "avdec_aac");

    makeElement(ElementLabel::PCM_PARSE, "rawaudioparse");

    makeElement(ElementLabel::OPUS_PARSE, "opusparse");
    makeElement(ElementLabel::OPUS_DECODE, "opusdec");

    makeElement(ElementLabel::AUDIO_CONVERT, "audioconvert");
    makeElement(ElementLabel::AUDIO_RESAMPLE, "audioresample");
    makeElement(ElementLabel::RTP_AUDIO_ENCODE, "opusenc");
    makeElement(ElementLabel::RTP_AUDIO_PAYLOAD, "rtpopuspay");
    makeElement(ElementLabel::RTP_AUDIO_PAYLOAD_QUEUE, "queue");
    makeElement(ElementLabel::RTP_AUDIO_FILTER, "capsfilter");

    makeElement(ElementLabel::WEBRTC_BIN, "webrtcbin");

    if (config.showTimer_)
    {
        makeElement(ElementLabel::CLOCK_OVERLAY, "clockoverlay");
    }

    pipelineMessageBus_ = gst_pipeline_get_bus(GST_PIPELINE(pipeline_));
    gst_bus_add_watch(pipelineMessageBus_, reinterpret_cast<GstBusFunc>(pipelineBusWatch), pipeline_);

    // Set up SIGHUP handler for pipeline debugging if GST_DEBUG_DUMP_DOT_DIR is set
    const char* dotDir = g_getenv("GST_DEBUG_DUMP_DOT_DIR");
    if (dotDir != nullptr && dotDir[0] != '\0')
    {
        g_unix_signal_add(SIGHUP, signalHandlerCallback, pipeline_);
        Logger::log("SIGHUP signal handler installed - send SIGHUP to dump pipeline state (GST_DEBUG_DUMP_DOT_DIR=%s)", dotDir);
    }

    if (!config.bypass_video_)
    {
        g_object_set(elements_[ElementLabel::H264_PARSE], "disable-passthrough", TRUE, nullptr);
    }

    if (config.vp8_)
    {
        g_object_set(elements_[ElementLabel::RTP_VIDEO_ENCODE],
            "target-bitrate",
            config.videoEncodeBitrate * 1000,
            "deadline",
            1, // realtime
            "cpu-used",
            16, // fastest
            "end-usage",
            1, // CBR
            nullptr);
    }
    else
    {
        g_object_set(elements_[ElementLabel::RTP_VIDEO_ENCODE],
            "threads",
            2,
            "bitrate",
            config.videoEncodeBitrate,
            "tune",
            1, // zerolatency
            "speed-preset",
            1, // ultrafast
            "key-int-max",
            config.h264KeyframeInterval_, // frequent IDR frames for WebRTC/SFU late-join recovery
            nullptr);

        // Pin the encoded H264 profile via caps on the encoder src, mirroring the
        // "x264enc ! video/x-h264, profile=..." pattern in the README gst-launch examples.
        // Only affects the transcode path; the --bypass-video path never touches x264enc.
        utils::ScopedGstObject encodeCaps(
            gst_caps_new_simple("video/x-h264", "profile", G_TYPE_STRING, config.h264Profile_.c_str(), nullptr));
        g_object_set(elements_[ElementLabel::RTP_VIDEO_ENCODE_CAPS], "caps", encodeCaps.get(), nullptr);
    }

    if (config.audio_)
    {
        utils::ScopedGstObject rtpAudioFilterCaps(gst_caps_new_simple("application/x-rtp",
            "media",
            G_TYPE_STRING,
            "audio",
            "payload",
            G_TYPE_INT,
            111,
            "encoding-name",
            G_TYPE_STRING,
            "OPUS",
            nullptr));

        gst_element_link_filtered(elements_[ElementLabel::RTP_AUDIO_PAYLOAD_QUEUE],
            elements_[ElementLabel::WEBRTC_BIN],
            rtpAudioFilterCaps.get());
    }

    if (config.video_)
    {
        utils::ScopedGstObject rtpVideoFilterCaps(gst_caps_new_simple("application/x-rtp",
            "media",
            G_TYPE_STRING,
            "video",
            "payload",
            G_TYPE_INT,
            96,
            "encoding-name",
            G_TYPE_STRING,
            config.vp8_ ? "VP8" : "H264",
            nullptr));

        // For H264, pin the RTP packetization-mode so it is advertised in the WHIP offer's
        // fmtp line and matches what the SFU negotiates/expects. VP8 has no packetization-mode.
        if (!config.vp8_)
        {
            gst_caps_set_simple(rtpVideoFilterCaps.get(),
                "packetization-mode",
                G_TYPE_STRING,
                std::to_string(config.h264PacketizationMode_).c_str(),
                nullptr);
        }

        gst_element_link_filtered(elements_[ElementLabel::RTP_VIDEO_PAYLOAD_QUEUE],
            elements_[ElementLabel::WEBRTC_BIN],
            rtpVideoFilterCaps.get());
    }

    g_object_set(elements_[ElementLabel::WEBRTC_BIN],
        "name",
        "send",
        "stun-server",
        "stun://stun.l.google.com:19302",
        "bundle-policy",
        GST_WEBRTC_BUNDLE_POLICY_MAX_BUNDLE,
        "latency",
        config.jitterBufferLatency_,
        nullptr);
    gst_element_sync_state_with_parent(elements_[ElementLabel::WEBRTC_BIN]);

    g_signal_connect(elements_[ElementLabel::WEBRTC_BIN],
        "on-negotiation-needed",
        G_CALLBACK(onNegotiationNeededCallback),
        this);
    g_signal_connect(elements_[ElementLabel::WEBRTC_BIN], "on-ice-candidate", G_CALLBACK(onIceCandidateCallback), this);
    // A sendonly offer does not stop an SFU from forwarding other participants' media to us (issue #68).
    // Drop anything that arrives on a webrtcbin src pad instead of letting it stop the pipeline.
    g_signal_connect(elements_[ElementLabel::WEBRTC_BIN], "pad-added", G_CALLBACK(webRtcPadAddedCallback), this);

    // Wire the GCC bandwidth estimator into the send-side webrtcbin (issue #44). webrtcbin asks
    // the application for an aux sender per send transport via "request-aux-sender"; we hand back
    // an rtpgccbwe element that consumes incoming TWCC feedback and produces an estimated
    // available bitrate. When --congestion-control is set the estimate is applied to the video
    // encoder bitrate (issue #45); otherwise it is only logged. The rtpgccbwe element lives in
    // gst-plugins-rs and may be absent from the image, so guard on its availability and degrade
    // gracefully (unchanged behaviour) when it is missing.
    //
    // Gating (issue #46): the whole estimator is wired up only when the opt-in flag is set. With
    // the flag off, behaviour is byte-for-byte the pre-existing static config.videoEncodeBitrate
    // path (no estimator, no dynamic updates). --bypass-video has no encoder on its passthrough
    // path, so dynamic bitrate has nothing to act on; the flag is a no-op there and we skip the
    // wiring entirely rather than attaching an estimator that could never re-target anything.
    if (config.congestionControl_ && config.video_ && !config.bypass_video_)
    {
        utils::ScopedGLibObject<GstElementFactory*> gccFactory(gst_element_factory_find("rtpgccbwe"));
        if (gccFactory.get() != nullptr)
        {
            Logger::log(
                "rtpgccbwe available - connecting GCC bandwidth estimator to webrtcbin (congestion control on)");
            g_signal_connect(elements_[ElementLabel::WEBRTC_BIN],
                "request-aux-sender",
                G_CALLBACK(requestAuxSenderCallback),
                this);
        }
        else
        {
            Logger::log("rtpgccbwe element not found - sender congestion control disabled");
        }
    }
    else if (config.congestionControl_ && config.bypass_video_)
    {
        Logger::log("--congestion-control has no effect with --bypass-video (no encoder to re-target) - ignoring");
    }

    makeElement(ElementLabel::UDP_QUEUE, "queue");
    makeElement(ElementLabel::TS_DEMUX, "tsdemux");
    if (!gst_element_link_many(elements_[ElementLabel::UDP_QUEUE], elements_[ElementLabel::TS_DEMUX], nullptr))
    {
        g_printerr("UDP source elements could not be linked.\n");
        return;
    }

    GstElement* srcElement;
    if (!config.srtTransport_)
    {
        makeElement(ElementLabel::UDP_SOURCE, "udpsrc");
        g_object_set(elements_[ElementLabel::UDP_SOURCE],
            "address",
            config.udpSourceAddress_.c_str(),
            "port",
            config.udpSourcePort_,
            "auto-multicast",
            true,
            "buffer-size",
            825984,
            nullptr);
        srcElement = elements_[ElementLabel::UDP_SOURCE];
    }
    else
    {
        makeElement(ElementLabel::SRT_SOURCE, "srtsrc");
        if (config.srtMode_ == 1)
        {
            // GST_SRT_CONNECTION_MODE_CALLER
            std::string srtUri = "srt://";
            srtUri.append(config.udpSourceAddress_);
            if (config.udpSourceAddress_.find(':') == std::string::npos)
            {
                srtUri.append(":");
                srtUri.append(std::to_string(config.udpSourcePort_));
            }
            Logger::log("SRT caller mode, connecting to %s", srtUri.c_str());
            g_object_set(elements_[ElementLabel::SRT_SOURCE],
                "uri",
                srtUri.c_str(),
                "mode",
                1, // GST_SRT_CONNECTION_MODE_CALLER
                "wait-for-connection",
                false,
                "latency",
                config.srtSourceLatency_,
                "keep-listening",
                true,
                nullptr);
        }
        else
        {
            // GST_SRT_CONNECTION_MODE_LISTENER (default)
            g_object_set(elements_[ElementLabel::SRT_SOURCE],
                "localaddress",
                config.udpSourceAddress_.c_str(),
                "localport",
                config.udpSourcePort_,
                "mode",
                2, // GST_SRT_CONNECTION_MODE_LISTENER,
                "wait-for-connection",
                true,
                "latency",
                config.srtSourceLatency_,
                "keep-listening",
                true,
                nullptr);
        }
        srcElement = elements_[ElementLabel::SRT_SOURCE];
    }

    if (!config.restreamAddress_.empty())
    {
        Logger::log("Restreaming (pass-through) to %s:%u srt=%s",
            config.restreamAddress_.c_str(),
            config.restreamPort_,
            config.srtTransport_ ? "true" : "false");
        makeElement(ElementLabel::TEE, "tee");
        makeElement(ElementLabel::RESTREAM_QUEUE, "queue");
        if (!gst_element_link_many(srcElement,
                elements_[ElementLabel::TEE],
                elements_[ElementLabel::RESTREAM_QUEUE],
                nullptr))
        {
            Logger::log("Failed to connect to restream tee to restream queue.");
            return;
        }

        GstElement* restreamDestElement;
        if (!config.srtTransport_)
        {
            makeElement(ElementLabel::UDP_DEST, "udpsink");
            g_object_set(elements_[ElementLabel::UDP_DEST],
                "host",
                config.restreamAddress_.c_str(),
                "port",
                config.restreamPort_,
                nullptr);

            restreamDestElement = elements_[ElementLabel::UDP_DEST];
        }
        else
        {
            makeElement(ElementLabel::SRT_DEST, "srtsink");
            std::string restreamUri = "srt://";
            restreamUri.append(config.restreamAddress_);
            restreamUri.append(":");
            restreamUri.append(std::to_string(config.restreamPort_));
            Logger::log("SRT restream=%s", restreamUri.c_str());

            g_object_set(elements_[ElementLabel::SRT_DEST],
                "uri",
                restreamUri.c_str(),
                "mode",
                1, // GST_SRT_CONNECTION_MODE_CALLER
                "wait-for-connection",
                false,
                "latency",
                config.srtSourceLatency_,
                nullptr);

            restreamDestElement = elements_[ElementLabel::SRT_DEST];
        }

        if (!gst_element_link(elements_[ElementLabel::RESTREAM_QUEUE], restreamDestElement))
        {
            Logger::log("Restream destination elements could not be linked.");
            return;
        }

        srcElement = elements_[ElementLabel::TEE];
    }

    if (!gst_element_link(srcElement, elements_[ElementLabel::UDP_QUEUE]))
    {
        Logger::log("Failed to connect source with queue.");
        return;
    }

    g_object_set(elements_[ElementLabel::TS_DEMUX], "latency", config.tsDemuxLatency_, nullptr);
    g_object_set(elements_[ElementLabel::TS_DEMUX], "ignore-pcr", config_.ignorePcr_, nullptr);
    g_signal_connect(elements_[ElementLabel::TS_DEMUX], "pad-added", G_CALLBACK(demuxPadAddedCallback), this);
    g_signal_connect(elements_[ElementLabel::TS_DEMUX], "no-more-pads", G_CALLBACK(demuxNoMorePadsCallback), this);

    g_object_set(elements_[ElementLabel::UDP_QUEUE],
        "min-threshold-time",
        std::chrono::nanoseconds(config.udpSourceQueueMinTime_).count(),
        nullptr);
}

Pipeline::~Pipeline()
{
    gst_element_set_state(pipeline_, GST_STATE_NULL);

    if (pipelineMessageBus_)
    {
        gst_bus_remove_watch(pipelineMessageBus_);
        gst_object_unref(pipelineMessageBus_);
    }

    if (pipeline_)
    {
        gst_object_unref(pipeline_);
    }

    gst_deinit();
}

void Pipeline::onDemuxPadAdded(GstPad* newPad)
{
    utils::ScopedGstObject newPadCaps(gst_pad_get_current_caps(newPad));
    auto newPadStruct = gst_caps_get_structure(newPadCaps.get(), 0);
    auto newPadType = gst_structure_get_name(newPadStruct);

    Logger::log("Dynamic pad created, type %s", newPadType);

    if (g_str_has_prefix(newPadType, "video/x-h264"))
    {
        onH264SinkPadAdded(newPad);
    }
    else if (g_str_has_prefix(newPadType, "video/x-h265"))
    {
        onH265SinkPadAdded(newPad);
    }
    else if (g_str_has_prefix(newPadType, "video/mpeg"))
    {
        onMpeg2SinkPadAdded(newPad);
    }
    else if (g_str_has_prefix(newPadType, "audio/mpeg"))
    {
        onAacSinkPadAdded(newPad);
    }
    else if (g_str_has_prefix(newPadType, "audio/x-opus"))
    {
        onOpusSinkPadAdded(newPad);
    }
    else if (g_str_has_prefix(newPadType, "audio/x-raw"))
    {
        onPcmSinkPadAdded(newPad);
    }
    else
    {
        Logger::log("Unsupported MPEG-TS demux pad type %s", newPadType);
    }
}

void Pipeline::onDemuxNoMorePads()
{
    Logger::log("All pads created");
    GST_DEBUG_BIN_TO_DOT_FILE(GST_BIN(pipeline_), GST_DEBUG_GRAPH_SHOW_ALL, "pipeline");
}

GstElement* Pipeline::addClockOverlay(GstElement* lastElement)
{
    if (config_.showTimer_ && !config_.bypass_video_)
    {
        if (!gst_element_link_many(lastElement, elements_[ElementLabel::CLOCK_OVERLAY], nullptr))
        {
            Logger::log("Video elements could not be linked.");
            return lastElement;
        }
        lastElement = elements_[ElementLabel::CLOCK_OVERLAY];
    }
    return lastElement;
}

void Pipeline::onH264SinkPadAdded(GstPad* newPad)
{
    const auto& findResult = elements_.find(ElementLabel::H264_PARSE);
    if (findResult == elements_.cend())
    {
        return;
    }

    if (config_.bypass_video_)
    {
        if (!gst_element_link_many(elements_[ElementLabel::H264_PARSE],
                elements_[ElementLabel::RTP_VIDEO_PAYLOAD],
                elements_[ElementLabel::RTP_VIDEO_PAYLOAD_QUEUE],
                nullptr))
        {
            Logger::log("Video elements could not be linked.");
            return;
        }
    }
    else
    {
        if (!gst_element_link_many(elements_[ElementLabel::H264_PARSE], elements_[ElementLabel::H264_DECODE], nullptr))
        {
            Logger::log("Video elements could not be linked.");
            return;
        }

        auto lastElement = elements_[ElementLabel::H264_DECODE];
        lastElement = addClockOverlay(lastElement);

        if (!gst_element_link_many(lastElement,
                elements_[ElementLabel::VIDEO_CONVERT],
                elements_[ElementLabel::RTP_VIDEO_ENCODE],
                elements_[ElementLabel::RTP_VIDEO_ENCODE_CAPS],
                elements_[ElementLabel::RTP_VIDEO_PAYLOAD],
                elements_[ElementLabel::RTP_VIDEO_PAYLOAD_QUEUE],
                nullptr))
        {
            Logger::log("Video elements could not be linked.");
            return;
        }
    }

    utils::ScopedGLibObject sinkPad(gst_element_get_static_pad(findResult->second, "sink"));
    if (gst_pad_is_linked(sinkPad.get()))
    {
        return;
    }

    gst_pad_link(newPad, sinkPad.get());
}

void Pipeline::onH265SinkPadAdded(GstPad* newPad)
{
    const auto& findResult = elements_.find(ElementLabel::H265_PARSE);
    if (findResult == elements_.cend())
    {
        return;
    }

    if (!gst_element_link_many(elements_[ElementLabel::H265_PARSE], elements_[ElementLabel::H265_DECODE], nullptr))
    {
        Logger::log("Video elements could not be linked.");
        return;
    }

    auto lastElement = elements_[ElementLabel::H265_DECODE];
    lastElement = addClockOverlay(lastElement);

    if (!gst_element_link_many(lastElement,
            elements_[ElementLabel::VIDEO_CONVERT],
            elements_[ElementLabel::RTP_VIDEO_ENCODE],
            elements_[ElementLabel::RTP_VIDEO_ENCODE_CAPS],
            elements_[ElementLabel::RTP_VIDEO_PAYLOAD],
            elements_[ElementLabel::RTP_VIDEO_PAYLOAD_QUEUE],
            nullptr))
    {
        Logger::log("Video elements could not be linked.");
        return;
    }

    utils::ScopedGLibObject sinkPad(gst_element_get_static_pad(findResult->second, "sink"));
    if (gst_pad_is_linked(sinkPad.get()))
    {
        return;
    }

    gst_pad_link(newPad, sinkPad.get());
}

void Pipeline::onMpeg2SinkPadAdded(GstPad* newPad)
{
    const auto& findResult = elements_.find(ElementLabel::MPEG2_PARSE);
    if (findResult == elements_.cend())
    {
        return;
    }

    if (!gst_element_link_many(elements_[ElementLabel::MPEG2_PARSE],
            elements_[ElementLabel::MPEG2_DECODE],
            elements_[ElementLabel::VIDEO_CONVERT],
            elements_[ElementLabel::RTP_VIDEO_ENCODE],
            elements_[ElementLabel::RTP_VIDEO_ENCODE_CAPS],
            elements_[ElementLabel::RTP_VIDEO_PAYLOAD],
            elements_[ElementLabel::RTP_VIDEO_PAYLOAD_QUEUE],
            nullptr))
    {
        Logger::log("Video elements could not be linked.");
        return;
    }

    utils::ScopedGLibObject sinkPad(gst_element_get_static_pad(findResult->second, "sink"));
    if (gst_pad_is_linked(sinkPad.get()))
    {
        return;
    }

    gst_pad_link(newPad, sinkPad.get());
}

void Pipeline::onAacSinkPadAdded(GstPad* newPad)
{
    const auto& findResult = elements_.find(ElementLabel::AAC_PARSE);
    if (findResult == elements_.cend())
    {
        return;
    }

    if (!gst_element_link_many(elements_[ElementLabel::AAC_PARSE],
            elements_[ElementLabel::AAC_DECODE],
            elements_[ElementLabel::AUDIO_CONVERT],
            elements_[ElementLabel::AUDIO_RESAMPLE],
            elements_[ElementLabel::RTP_AUDIO_ENCODE],
            elements_[ElementLabel::RTP_AUDIO_PAYLOAD],
            elements_[ElementLabel::RTP_AUDIO_PAYLOAD_QUEUE],
            nullptr))
    {
        Logger::log("Audio elements could not be linked.");
        return;
    }

    utils::ScopedGLibObject sinkPad(gst_element_get_static_pad(findResult->second, "sink"));
    if (gst_pad_is_linked(sinkPad.get()))
    {
        return;
    }

    gst_pad_link(newPad, sinkPad.get());
}

void Pipeline::onPcmSinkPadAdded(GstPad* newPad)
{
    const auto& findResult = elements_.find(ElementLabel::PCM_PARSE);
    if (findResult == elements_.cend())
    {
        return;
    }

    if (!gst_element_link_many(elements_[ElementLabel::PCM_PARSE],
            elements_[ElementLabel::AUDIO_CONVERT],
            elements_[ElementLabel::AUDIO_RESAMPLE],
            elements_[ElementLabel::RTP_AUDIO_ENCODE],
            elements_[ElementLabel::RTP_AUDIO_PAYLOAD],
            elements_[ElementLabel::RTP_AUDIO_PAYLOAD_QUEUE],
            nullptr))
    {
        Logger::log("Audio elements could not be linked.");
        return;
    }

    utils::ScopedGLibObject sinkPad(gst_element_get_static_pad(findResult->second, "sink"));
    if (gst_pad_is_linked(sinkPad.get()))
    {
        return;
    }

    gst_pad_link(newPad, sinkPad.get());
}

void Pipeline::onOpusSinkPadAdded(GstPad* newPad)
{
    const auto& findResult = elements_.find(ElementLabel::OPUS_PARSE);
    if (findResult == elements_.cend())
    {
        return;
    }

    if (config_.bypass_audio_)
    {
        if (!gst_element_link_many(elements_[ElementLabel::OPUS_PARSE],
                elements_[ElementLabel::RTP_AUDIO_PAYLOAD],
                elements_[ElementLabel::RTP_AUDIO_PAYLOAD_QUEUE],
                nullptr))
        {
            Logger::log("Audio elements could not be linked.");
            return;
        }
    }
    else
    {
        if (!gst_element_link_many(elements_[ElementLabel::OPUS_PARSE],
                elements_[ElementLabel::OPUS_DECODE],
                elements_[ElementLabel::AUDIO_CONVERT],
                elements_[ElementLabel::AUDIO_RESAMPLE],
                elements_[ElementLabel::RTP_AUDIO_ENCODE],
                elements_[ElementLabel::RTP_AUDIO_PAYLOAD],
                elements_[ElementLabel::RTP_AUDIO_PAYLOAD_QUEUE],
                nullptr))
        {
            Logger::log("Audio elements could not be linked.");
            return;
        }
    }

    utils::ScopedGLibObject sinkPad(gst_element_get_static_pad(findResult->second, "sink"));
    if (gst_pad_is_linked(sinkPad.get()))
    {
        return;
    }

    gst_pad_link(newPad, sinkPad.get());
}

void Pipeline::onNegotiationNeeded()
{
    Logger::log("onNegotiationNeeded");

    GArray* transceivers;
    g_signal_emit_by_name(elements_[ElementLabel::WEBRTC_BIN], "get-transceivers", &transceivers);

    for (uint32_t i = 0; i < transceivers->len; ++i)
    {
        auto transceiver = g_array_index(transceivers, GstWebRTCRTPTransceiver*, i);
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(transceiver), "direction") != nullptr)
        {
            g_object_set(transceiver, "direction", GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY, nullptr);
        }
        g_object_set(transceiver, "fec-type", GST_WEBRTC_FEC_TYPE_NONE, nullptr);
        g_object_set(transceiver, "do-nack", TRUE, nullptr);
    }

    auto promise = gst_promise_new_with_change_func(onOfferCreatedCallback, this, nullptr);
    g_signal_emit_by_name(elements_[ElementLabel::WEBRTC_BIN], "create-offer", nullptr, promise);
}

void Pipeline::onWebRtcPadAdded(GstPad* newPad)
{
    if (GST_PAD_DIRECTION(newPad) != GST_PAD_SRC || gst_pad_is_linked(newPad))
    {
        return;
    }

    GstElement* sink = gst_element_factory_make("fakesink", nullptr);
    if (sink == nullptr)
    {
        Logger::log("Unable to make fakesink for an incoming webrtcbin pad - incoming media will stop the pipeline");
        return;
    }
    g_object_set(sink, "sync", FALSE, "async", FALSE, nullptr);
    gst_bin_add(GST_BIN(pipeline_), sink);

    utils::ScopedGLibObject sinkPad(gst_element_get_static_pad(sink, "sink"));
    const auto result = gst_pad_link(newPad, sinkPad.get());
    gst_element_sync_state_with_parent(sink);

    utils::ScopedGLibMem padName(gst_pad_get_name(newPad));
    Logger::log("Discarding media received on webrtcbin pad %s (%s)",
        padName.get(),
        result == GST_PAD_LINK_OK ? "linked to fakesink" : "link FAILED");
}

void Pipeline::onOfferCreated(GstPromise* promise)
{
    Logger::log("onOfferCreated");

    utils::ScopedGstObject<GstWebRTCSessionDescription> offer;
    {
        GstWebRTCSessionDescription* offerPointer = nullptr;
        const auto reply = gst_promise_get_reply(promise);
        gst_structure_get(reply, "offer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &offerPointer, nullptr);
        offer.set(offerPointer);
    }
    gst_promise_unref(promise);

    utils::ScopedGLibMem offerGChar(gst_sdp_message_as_text(offer.get()->sdp));
    const auto offerString = std::string(offerGChar.get());

    auto sendOfferReply = whipClient_.sendOffer(offerString);
    if (sendOfferReply.resource_.empty())
    {
        Logger::log("Server did not respond with resource");
        return;
    }

    whipResource_ = std::move(sendOfferReply.resource_);
    etag_ = std::move((sendOfferReply.etag_));
    Logger::log("Server responded with resource %s, etag %s", whipResource_.c_str(), etag_.c_str());

    Logger::log("Setting local SDP");
    g_signal_emit_by_name(elements_[ElementLabel::WEBRTC_BIN], "set-local-description", offer.get(), nullptr);

    {
        GstSDPMessage* answerMessage = nullptr;

        // Implicitly deallocated by answer object below
        if (gst_sdp_message_new_from_text(sendOfferReply.sdpAnswer_.c_str(), &answerMessage) != GST_SDP_OK)
        {
            Logger::log("Unable to create SDP object from answer");
            return;
        }

        utils::ScopedGstObject answer(gst_webrtc_session_description_new(GST_WEBRTC_SDP_TYPE_ANSWER, answerMessage));
        if (!answer.get())
        {
            Logger::log("Unable to create SDP object from answer");
            return;
        }

        Logger::log("Setting remote SDP");
        g_signal_emit_by_name(elements_[ElementLabel::WEBRTC_BIN], "set-remote-description", answer.get(), nullptr);
    }
}

void Pipeline::onIceCandidate(guint /*mLineIndex*/, gchar* candidate)
{
    if (whipResource_.empty())
    {
        Logger::log("Resource string empty");
        return;
    }

    std::array<char, 256> candidateString{};
    snprintf(candidateString.data(), candidateString.size(), "m=audio 9 RTP/AVP 0\r\na=mid:0\r\na=%s\r\n", candidate);
    whipClient_.updateIce(whipResource_, etag_, candidateString.data());
}

void Pipeline::makeElement(const ElementLabel elementLabel, const char* element)
{
    const auto& result = elements_.emplace(elementLabel, gst_element_factory_make(element, nullptr));
    if (!result.first->second)
    {
        Logger::log("Unable to make gst element %s", element);
        return;
    }

    if (strncmp(element, "queue", 5) == 0)
    {
        g_object_set(result.first->second, "max-size-buffers", 0, nullptr);
        g_object_set(result.first->second, "max-size-bytes", 0, nullptr);
        g_object_set(result.first->second, "max-size-time", 0, nullptr);
    }

    if (!gst_bin_add(GST_BIN(pipeline_), result.first->second))
    {
        Logger::log("Unable to add gst element %s", element);
        return;
    }
}

void Pipeline::run()
{
    if (gst_element_set_state(pipeline_, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
    {
        Logger::log("Unable to set the pipeline to the playing state.");
        return;
    }
}

void Pipeline::stop()
{
    Logger::log("Stopping pipeline...");

    if (pipeline_)
    {
        // Send EOS to pipeline for graceful shutdown
        gboolean eosResult = gst_element_send_event(pipeline_, gst_event_new_eos());
        if (!eosResult)
        {
            Logger::log("Failed to send EOS event to pipeline");
        }

        // Set pipeline to NULL state
        GstStateChangeReturn ret = gst_element_set_state(pipeline_, GST_STATE_NULL);
        if (ret == GST_STATE_CHANGE_FAILURE)
        {
            Logger::log("Failed to stop pipeline");
        }
        else
        {
            Logger::log("Pipeline stopped successfully");
        }
    }
}

gboolean Pipeline::pipelineBusWatch(GstBus* /*bus*/, GstMessage* message, gpointer userData)
{
    auto pipeline = reinterpret_cast<GstElement*>(userData);

    switch (GST_MESSAGE_TYPE(message))
    {
    case GST_MESSAGE_STATE_CHANGED:
        if (GST_ELEMENT(message->src) == pipeline)
        {
            GstState oldState;
            GstState newState;
            GstState pendingState;

            gst_message_parse_state_changed(message, &oldState, &newState, &pendingState);

            {
                auto dumpName = g_strconcat("state_changed-",
                    gst_element_state_get_name(oldState),
                    "_",
                    gst_element_state_get_name(newState),
                    nullptr);
                Logger::log("%s", dumpName);
                g_free(dumpName);
            }
        }
        break;

    case GST_MESSAGE_ERROR:
    {
        GError* err = nullptr;
        gchar* dbgInfo = nullptr;

        gst_message_parse_error(message, &err, &dbgInfo);
        Logger::log("ERROR from element %s: %s", GST_OBJECT_NAME(message->src), err->message);
        Logger::log("Debugging info: %s", dbgInfo ? dbgInfo : "none");
        g_error_free(err);
        g_free(dbgInfo);
    }
    break;

    case GST_MESSAGE_EOS:
    {
        Logger::log("EOS received");
    }
    break;

    case GST_MESSAGE_NEW_CLOCK:
    {
        Logger::log("New pipeline clock");
    }
    break;

    case GST_MESSAGE_CLOCK_LOST:
        Logger::log("Clock lost, restarting pipeline");
        if (gst_element_set_state(pipeline, GST_STATE_PAUSED) == GST_STATE_CHANGE_FAILURE ||
            gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
        {
            Logger::log("Unable to restart the pipeline.");
        }
        break;

    default:
        break;
    }
    return TRUE;
}

void Pipeline::demuxPadAddedCallback(GstElement* /*src*/, GstPad* newPad, gpointer userData)
{
    auto impl = reinterpret_cast<Pipeline*>(userData);
    impl->onDemuxPadAdded(newPad);
}

void Pipeline::webRtcPadAddedCallback(GstElement* /*webRtcBin*/, GstPad* newPad, gpointer userData)
{
    auto pipelineImpl = reinterpret_cast<Pipeline*>(userData);
    pipelineImpl->onWebRtcPadAdded(newPad);
}

void Pipeline::demuxNoMorePadsCallback(GstElement* /*src*/, gpointer userData)
{
    auto impl = reinterpret_cast<Pipeline*>(userData);
    impl->onDemuxNoMorePads();
}

void Pipeline::onOfferCreatedCallback(GstPromise* promise, gpointer userData)
{
    auto pipelineImpl = reinterpret_cast<Pipeline*>(userData);
    pipelineImpl->onOfferCreated(promise);
}

void Pipeline::onNegotiationNeededCallback(GstElement* /*webRtcBin*/, gpointer userData)
{
    auto pipelineImpl = reinterpret_cast<Pipeline*>(userData);
    pipelineImpl->onNegotiationNeeded();
}

void Pipeline::onIceCandidateCallback(GstElement* /*webrtc*/, guint mLineIndex, gchar* candidate, gpointer userData)
{
    auto pipelineImpl = reinterpret_cast<Pipeline*>(userData);
    pipelineImpl->onIceCandidate(mLineIndex, candidate);
}

gboolean Pipeline::signalHandlerCallback(gpointer userData)
{
    auto pipeline = reinterpret_cast<GstElement*>(userData);
    Logger::log("SIGHUP received - dumping pipeline state to .dot file");
    GST_DEBUG_BIN_TO_DOT_FILE(GST_BIN(pipeline), GST_DEBUG_GRAPH_SHOW_ALL, "pipeline-sighup");
    Logger::log("Pipeline .dot file dumped: pipeline-sighup.dot");
    return G_SOURCE_CONTINUE; // Keep the signal handler active
}

GstElement* Pipeline::requestAuxSenderCallback(GstElement* /*webRtcBin*/, guint sessionId, gpointer userData)
{
    auto pipelineImpl = reinterpret_cast<Pipeline*>(userData);
    return pipelineImpl->onRequestAuxSender(sessionId);
}

GstElement* Pipeline::onRequestAuxSender(guint sessionId)
{
    // Create the GCC estimator. Availability was already checked before connecting the signal,
    // but guard again in case the element cannot be instantiated for some reason.
    GstElement* gccBwe = gst_element_factory_make("rtpgccbwe", nullptr);
    if (gccBwe == nullptr)
    {
        Logger::log("Unable to make rtpgccbwe element for session %u - no bandwidth estimation", sessionId);
        return nullptr;
    }

    // Seed the estimator from the configured video bitrate. rtpgccbwe bitrate properties are in
    // bits per second, while config.videoEncodeBitrate is in kb/s (mirroring the VP8
    // target-bitrate conversion above): min = 10% of target, start = target, max = target.
    const guint targetBps = config_.videoEncodeBitrate * 1000;
    const guint minBps = targetBps / 10;
    g_object_set(gccBwe, "min-bitrate", minBps, "estimated-bitrate", targetBps, "max-bitrate", targetBps, nullptr);

    Logger::log("Created rtpgccbwe for session %u (min=%u start=%u max=%u bps)",
        sessionId,
        minBps,
        targetBps,
        targetBps);

    // Remember the clamp bounds (bits per second) so estimates applied to the encoder never fall
    // below 10% of the configured target or exceed it (issue #45). Seed lastAppliedBitrate_ with
    // the configured target because that is what the encoder was statically configured with.
    minEncoderBitrateBps_ = minBps;
    maxEncoderBitrateBps_ = targetBps;
    lastAppliedBitrateBps_ = targetBps;
    lastBitrateApply_ = std::chrono::steady_clock::time_point{};

    lastEstimateLog_ = std::chrono::steady_clock::time_point{};
    g_signal_connect(gccBwe, "notify::estimated-bitrate", G_CALLBACK(estimatedBitrateNotifyCallback), this);

    return gccBwe;
}

void Pipeline::estimatedBitrateNotifyCallback(GstObject* gccBwe, GParamSpec* /*pspec*/, gpointer userData)
{
    auto pipelineImpl = reinterpret_cast<Pipeline*>(userData);
    pipelineImpl->onEstimatedBitrate(gccBwe);
}

void Pipeline::onEstimatedBitrate(GstObject* gccBwe)
{
    // Fires on the estimator's own streaming thread. Read the current estimate first.
    guint estimatedBps = 0;
    g_object_get(gccBwe, "estimated-bitrate", &estimatedBps, nullptr);

    const auto now = std::chrono::steady_clock::now();

    // Throttle the log to at most once per second so the estimation loop is observable without
    // flooding the log.
    if (lastEstimateLog_ == std::chrono::steady_clock::time_point{} ||
        (now - lastEstimateLog_) >= std::chrono::seconds(1))
    {
        lastEstimateLog_ = now;
        Logger::log("GCC estimated available bitrate: %u bps (%u kb/s)", estimatedBps, estimatedBps / 1000);
    }

    // The estimator is only wired up when congestion control is enabled (issue #46 gates the
    // signal connection in the constructor), so reaching here already implies the flag is on and
    // an encoder exists (never the --bypass-video path). Apply the estimate to the encoder.
    //
    // Clamp to [min, max] (bits per second) so we never starve or overshoot the configured
    // target, then rate-limit to at most once per second and skip sub-2% changes so we do not
    // thrash the encoder with churn from the continuously updating estimate (issue #45).
    guint targetBps = std::max(minEncoderBitrateBps_, std::min(estimatedBps, maxEncoderBitrateBps_));

    if (lastBitrateApply_ != std::chrono::steady_clock::time_point{} &&
        (now - lastBitrateApply_) < std::chrono::seconds(1))
    {
        return;
    }

    const guint delta =
        targetBps > lastAppliedBitrateBps_ ? targetBps - lastAppliedBitrateBps_ : lastAppliedBitrateBps_ - targetBps;
    if (lastAppliedBitrateBps_ != 0 && delta < (lastAppliedBitrateBps_ / 50))
    {
        return;
    }

    // Setting the encoder bitrate directly from this streaming-thread handler is safe: GObject
    // property setters take the instance lock, and both x264enc "bitrate" and vp8enc
    // "target-bitrate" are GST_PARAM_MUTABLE_PLAYING, i.e. defined to be changeable at runtime
    // while the element is PLAYING. So no marshalling to the main loop is required.
    //
    // Respect the unit difference already present in Pipeline.cpp: x264enc "bitrate" is in kb/s,
    // vp8enc "target-bitrate" is in bits per second.
    if (config_.vp8_)
    {
        g_object_set(elements_[ElementLabel::RTP_VIDEO_ENCODE], "target-bitrate", targetBps, nullptr);
    }
    else
    {
        g_object_set(elements_[ElementLabel::RTP_VIDEO_ENCODE], "bitrate", targetBps / 1000, nullptr);
    }

    lastAppliedBitrateBps_ = targetBps;
    lastBitrateApply_ = now;
    Logger::log("Applied congestion-controlled encoder bitrate: %u bps (%u kb/s)", targetBps, targetBps / 1000);
}
