#include "video_decoder.hpp"

#import <Foundation/Foundation.h>

namespace dv::render {

namespace {

// The picture stays the caller's until it is decoded, which only reads it.
Retained<CMSampleBufferRef> sample_of(VideoDecoder::Bytes picture, CMVideoFormatDescriptionRef format) {
    CMBlockBufferRef block = nullptr;
    const size_t size = picture.size();
    if (CMBlockBufferCreateWithMemoryBlock(nullptr, const_cast<std::byte*>(picture.data()), size, kCFAllocatorNull, nullptr, 0, size, 0, &block) != noErr) return nullptr;
    const Retained<CMBlockBufferRef> bytes(block);
    CMSampleBufferRef sample = nullptr;
    CMSampleBufferCreateReady(nullptr, block, format, 1, 0, nullptr, 1, &size, &sample);
    return Retained<CMSampleBufferRef>(sample);
}

} // namespace

bool hardware_decodes_hevc(bool alpha) { return VTIsHardwareDecodeSupported(alpha ? kCMVideoCodecType_HEVCWithAlpha : kCMVideoCodecType_HEVC); }

bool VideoDecoder::is_hdr() const {
    const CFPropertyListRef light = format_ ? CMFormatDescriptionGetExtension(format_.get(), kCMFormatDescriptionExtension_TransferFunction) : nullptr;
    return light && (CFEqual(light, kCMFormatDescriptionTransferFunction_ITU_R_2100_HLG) || CFEqual(light, kCMFormatDescriptionTransferFunction_SMPTE_ST_2084_PQ));
}

void VideoDecoder::close() {
    if (session_) VTDecompressionSessionInvalidate(session_.get());
    session_.reset();
    format_.reset();
    sets_.clear();
}

OSStatus VideoDecoder::open(video::Codec codec, std::span<const Bytes> sets, uint32_t length_bytes) {
    std::vector<std::byte> all;
    std::vector<const uint8_t*> at;
    std::vector<size_t> sizes;
    for (const Bytes set : sets) {
        const uint32_t size = uint32_t(set.size());
        const auto length = std::as_bytes(std::span(&size, 1));
        all.insert(all.end(), length.begin(), length.end());
        all.insert(all.end(), set.begin(), set.end());
        at.push_back(reinterpret_cast<const uint8_t*>(set.data()));
        sizes.push_back(set.size());
    }
    if (session_ && all == sets_) return noErr;
    close();
    CMVideoFormatDescriptionRef format = nullptr;
    const OSStatus known = codec == video::Codec::Hevc
        ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(nullptr, at.size(), at.data(), sizes.data(), int(length_bytes), nullptr, &format)
        : CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, at.size(), at.data(), sizes.data(), int(length_bytes), &format);
    if (known != noErr) return known;
    format_.reset(format);
    const bool alpha = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_ContainsAlphaChannel) == kCFBooleanTrue;
    const OSType pixels = alpha ? kCVPixelFormatType_420YpCbCr8VideoRange_8A_TriPlanar : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSDictionary* wanted = @{
        (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey: @(pixels),
        (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey: @YES,
        (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    VTDecompressionSessionRef session = nullptr;
    const OSStatus opened = VTDecompressionSessionCreate(nullptr, format, nullptr, (__bridge CFDictionaryRef)wanted, nullptr, &session);
    if (opened != noErr) return opened;
    session_.reset(session);
    VTSessionSetProperty(session, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
    sets_ = std::move(all);
    return noErr;
}

Retained<CVPixelBufferRef> VideoDecoder::decode(Bytes picture, bool wanted) {
    __block CVPixelBufferRef decoded = nullptr;
    @autoreleasepool {
        const Retained<CMSampleBufferRef> sample = session_ ? sample_of(picture, format_.get()) : nullptr;
        const VTDecodeFrameFlags flags = wanted ? 0 : kVTDecodeFrame_DoNotOutputFrame;
        // Without the flag for asynchronous decoding the handler runs before the call returns.
        if (sample) VTDecompressionSessionDecodeFrameWithOutputHandler(session_.get(), sample.get(), flags, nullptr,
            ^(OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime) {
                if (status == noErr && image) decoded = CVPixelBufferRetain(image);
            });
    }
    if (!decoded && wanted) close();
    return Retained<CVPixelBufferRef>(decoded);
}

} // namespace dv::render
