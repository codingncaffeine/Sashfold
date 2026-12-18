#include "media/FrameDecoder.h"

#include "media/H264Decoder.h"
#include "media/H264Software.h"
#include "media/Vp8.h"
#include "media/Vp9.h"
#include "media/Vp9Software.h"

#include <atomic>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::media {

namespace {

class Vp9FrameDecoder final : public FrameDecoder {
public:
    explicit Vp9FrameDecoder(std::unique_ptr<Vp9Accelerator> accelerator)
        : m_accelerator(std::move(accelerator))
    {
    }

    std::string const& device() const override { return m_accelerator->device(); }
    void share_pictures(bool share) override { m_accelerator->share_pictures(share); }

    Result decode(std::span<std::uint8_t const> block, bool wanted) override
    {
        std::optional<Result> result = decode_block(block, wanted);
        if (!result) {
            // A frame the hardware does not take (a profile past 0, or one
            // it refuses): the processor's decoder from here on, as browsers
            // fall back, given the blocks since the key frame so this one
            // decodes now.
            result = fall_back(block, wanted);
        }
        if (!m_accelerator->is_software()) {
            if (m_key_in_block)
                m_since_key.clear();
            m_since_key.emplace_back(block.begin(), block.end());
        }
        result->colour = m_colour;
        return *result;
    }

    void reset() override
    {
        m_reader.reset();
        m_accelerator->reset();
        m_since_key.clear();
    }

private:
    // One block's frames: the picture it shows is the last one it shows (a
    // superframe of spatial layers holds a frame a layer, the top one
    // shown), read back when wanted. Nothing when the hardware declines a
    // frame.
    std::optional<Result> decode_block(std::span<std::uint8_t const> block, bool wanted)
    {
        Result result;
        m_key_in_block = false;
        std::optional<int> show_slot;
        bool show_last = false;
        std::uint64_t shown = 0;
        for (auto const frame : split_vp9_superframe(block)) {
            std::optional<Vp9FrameHeader> const header = m_reader.read(frame);
            if (!header) {
                result.ok = false;
                break;
            }
            if (header->show_existing_frame) {
                show_slot = header->frame_to_show;
                show_last = false;
                shown++;
                continue;
            }
            if (header->key_frame) {
                m_key_in_block = true;
                m_colour = vp9_colour(header->color_space, header->color_range, header->height);
            }
            // The hardware paths take profile 0 (8 bits, 4:2:0) alone.
            if (!m_accelerator->is_software() && header->profile != 0)
                return std::nullopt;
            if (!m_accelerator->decode(frame, *header)) {
                if (!m_accelerator->is_software())
                    return std::nullopt;
                result.ok = false;
                break;
            }
            result.decoded++;
            if (!header->show_frame)
                continue;
            show_slot.reset();
            show_last = true;
            shown++;
        }
        if (wanted && (show_slot || show_last)) {
            result.shown = show_slot ? m_accelerator->read_slot(*show_slot) : m_accelerator->read_last();
            result.skipped = shown - 1;
        } else {
            result.skipped = shown;
        }
        return result;
    }

    Result fall_back(std::span<std::uint8_t const> block, bool wanted)
    {
        m_accelerator = open_software_vp9();
        m_reader.reset();
        for (std::vector<std::uint8_t> const& earlier : m_since_key)
            decode_block(earlier, false);
        m_since_key.clear();
        m_since_key.shrink_to_fit();
        return *decode_block(block, wanted);
    }

    std::unique_ptr<Vp9Accelerator> m_accelerator;
    Vp9HeaderReader m_reader;
    YuvColour m_colour; // a key frame's, for the frames after it
    std::vector<std::vector<std::uint8_t>> m_since_key; // on the hardware: the blocks since the key frame
    bool m_key_in_block = false;
};

// VP8 on the processor's decoder (media/Vp8.h), as every browser decodes
// it where the hardware's is not reached.
class Vp8FrameDecoder final : public FrameDecoder {
public:
    std::string const& device() const override { return m_device; }

    Result decode(std::span<std::uint8_t const> block, bool wanted) override
    {
        Result result;
        // VP8 is BT.601 in studio range (RFC 6386 9.2: colour space 1 is reserved).
        result.colour = YuvColour { YuvMatrix::Bt601, false };
        if (!m_decoder.decode(block)) {
            result.ok = false;
            return result;
        }
        result.decoded = 1;
        if (!m_decoder.shown())
            return result;
        if (wanted)
            result.shown = m_decoder.picture();
        else
            result.skipped = 1;
        return result;
    }

    void reset() override { m_decoder.reset(); }

private:
    std::string m_device = "software (Sashfold's own VP8 decoder)";
    Vp8Decoder m_decoder;
};

class H264FrameDecoder final : public FrameDecoder {
public:
    H264FrameDecoder(std::unique_ptr<H264Accelerator> accelerator, std::span<std::uint8_t const> avcc, bool software)
        : m_avcc(avcc.begin(), avcc.end())
        , m_software(software)
        , m_decoder(std::make_unique<H264Decoder>(std::move(accelerator)))
    {
        m_configured = m_decoder->set_configuration(avcc);
        if (std::optional<H264DecoderConfiguration> const config = parse_avcc(avcc))
            m_length_size = config->length_size;
        if (std::optional<H264DecoderConfiguration> const config = parse_avcc(avcc); config && !config->sps.empty()) {
            if (std::optional<H264Sps> const sps = parse_h264_sps(config->sps[0]))
                m_colour = h264_colour(sps->vui.present && sps->vui.colour_description_present, sps->vui.matrix_coefficients,
                    sps->vui.present && sps->vui.video_signal_type_present && sps->vui.video_full_range, sps->height());
        }
    }

    bool configured() const { return m_configured; }
    std::string const& device() const override { return m_decoder->device(); }

    Result decode(std::span<std::uint8_t const> block, bool wanted) override
    {
        Result result;
        // The units since the last IDR, for a switch to the processor's
        // decoder to pick the stream up where it is.
        if (!m_software) {
            bool idr = false;
            for (H264Nal const& nal : split_h264_length_prefixed(block, m_length_size))
                idr |= nal.type == 5;
            if (idr)
                m_since_key.clear();
            m_since_key.emplace_back(block.begin(), block.end());
        }
        // Every picture is shown: read back only when it is wanted.
        std::optional<Nv12Picture> picture = m_decoder->decode(block);
        if (!m_software && (m_decoder->counts().declined > 0 || m_decoder->counts().failed > m_failed)) {
            // Refused or kept from a driver known to get it wrong: the
            // processor's decoder from here on, as browsers fall back, given
            // the units since the key frame so this picture is decoded now.
            picture = fall_back();
            result.decoded = picture ? 1 : 0;
            m_decoded = m_decoder->counts().decoded;
            m_failed = m_decoder->counts().failed;
            if (picture && wanted)
                result.shown = std::move(picture);
            else if (picture)
                result.skipped++;
            else
                result.ok = false;
            result.colour = m_colour;
            return result;
        }
        H264Decoder::Counts const& counts = m_decoder->counts();
        if (counts.decoded > m_decoded) {
            result.decoded = counts.decoded - m_decoded;
            m_decoded = counts.decoded;
            if (wanted)
                result.shown = std::move(picture);
            else
                result.skipped++;
        } else if (counts.failed > m_failed) {
            m_failed = counts.failed;
            result.ok = false;
        }
        result.colour = m_colour;
        return result;
    }

    void reset() override { m_decoder->reset(); }
    void share_pictures(bool share) override
    {
        m_share = share;
        m_decoder->share_pictures(share);
    }

private:
    // The software decoder, fed the units since the key frame (their
    // pictures are not shown again); the last unit's picture returned.
    std::optional<Nv12Picture> fall_back()
    {
        m_software = true;
        m_decoder = std::make_unique<H264Decoder>(open_software_h264());
        m_decoder->share_pictures(m_share);
        m_configured = m_decoder->set_configuration(m_avcc);
        std::optional<Nv12Picture> last;
        for (std::vector<std::uint8_t> const& unit : m_since_key)
            last = m_decoder->decode(unit);
        m_since_key.clear();
        m_since_key.shrink_to_fit();
        return last;
    }

    std::vector<std::uint8_t> m_avcc;
    int m_length_size = 4;
    std::vector<std::vector<std::uint8_t>> m_since_key;
    bool m_software;
    std::unique_ptr<H264Decoder> m_decoder;
    bool m_configured = false;
    bool m_share = false;
    std::uint64_t m_decoded = 0;
    std::uint64_t m_failed = 0;
    YuvColour m_colour;
};

} // namespace

namespace {
std::atomic<bool> g_hardware_decoding { true };
}

void set_hardware_video_decoding(bool on) { g_hardware_decoding.store(on); }
bool hardware_video_decoding() { return g_hardware_decoding.load(); }

std::unique_ptr<FrameDecoder> vp9_frame_decoder(std::unique_ptr<Vp9Accelerator> accelerator)
{
    return std::make_unique<Vp9FrameDecoder>(std::move(accelerator));
}

std::unique_ptr<FrameDecoder> open_frame_decoder(std::string const& codec_id, std::span<std::uint8_t const> codec_private, std::string& error)
{
    if (codec_id == "V_VP8")
        return std::make_unique<Vp8FrameDecoder>();
    if (codec_id == "V_VP9") {
        // SASHFOLD_VIDEO_DECODE=software, vulkan or vaapi picks the way
        // (unset: the best there is, the processor's last).
        VideoApi api = hardware_video_decoding() ? VideoApi::Any : VideoApi::Software;
        if (char const* const way = std::getenv("SASHFOLD_VIDEO_DECODE")) {
            std::string_view const w = way;
            api = w == "software" ? VideoApi::Software : (w == "vulkan" ? VideoApi::Vulkan : (w == "vaapi" ? VideoApi::Vaapi : api));
        }
        std::unique_ptr<Vp9Accelerator> accelerator = Vp9Accelerator::open(error, api);
        return accelerator ? vp9_frame_decoder(std::move(accelerator)) : nullptr;
    }
    if (codec_id == "V_H264") {
        // SASHFOLD_VIDEO_DECODE=software, vulkan or vaapi picks the way
        // (unset: the best there is, the processor's last).
        VideoApi api = VideoApi::Any;
        // Baseline that is not Constrained Baseline (no constraint_set1_flag)
        // may use tools hardware decoders do not implement: the processor's
        // decoder takes it, as ffmpeg keeps such streams off VA-API. So does
        // an interlaced stream (frame_mbs_only_flag 0: field pictures or
        // MBAFF frames), and one deeper than 8 bits or not 4:2:0 (the High
        // 10, High 4:2:2 and High 4:4:4 profiles), which the hardware paths
        // are not handed; one whose sets come in-band only falls back to it
        // at its first picture.
        if (std::optional<H264DecoderConfiguration> const config = parse_avcc(codec_private); config && !config->sps.empty()) {
            if (std::optional<H264Sps> const sps = parse_h264_sps(config->sps[0]);
                sps
                && ((sps->profile_idc == 66 && !(sps->constraint_set_flags & 0x40)) || !sps->frame_mbs_only || sps->chroma_format_idc != 1
                    || sps->bit_depth_luma != 8 || sps->bit_depth_chroma != 8))
                api = VideoApi::Software;
        }
        if (!hardware_video_decoding())
            api = VideoApi::Software;
        if (char const* const way = std::getenv("SASHFOLD_VIDEO_DECODE")) {
            std::string_view const w = way;
            api = w == "software" ? VideoApi::Software : (w == "vulkan" ? VideoApi::Vulkan : (w == "vaapi" ? VideoApi::Vaapi : api));
        }
        std::unique_ptr<H264Accelerator> accelerator = H264Accelerator::open(error, api);
        if (!accelerator)
            return nullptr;
        bool const software = accelerator->is_software();
        auto decoder = std::make_unique<H264FrameDecoder>(std::move(accelerator), codec_private, software);
        if (!decoder->configured()) {
            error = "the track's H.264 configuration record could not be read";
            return nullptr;
        }
        return decoder;
    }
    error = "no decoder for " + codec_id;
    return nullptr;
}

}
