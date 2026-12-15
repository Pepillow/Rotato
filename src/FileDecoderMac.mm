// Decodificador de vídeo e imágenes en Mac: AVFoundation (ProRes, H.264 y HEVC por hardware, entregados en v210
// sin pasar por RGB) e ImageIO (PNG, JPG, TIFF). Los DPX los lee FileInput.cpp.
#include "FileInput.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
class MacDecoder final : public IFileDecoder {
public:
    ~MacDecoder() override {
        if (reader_) [reader_ cancelReading];
    }
    bool Open(const std::string& path, std::string& err) override {
        @autoreleasepool {
            NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
            if (IsStillImageFile(path)) return OpenImage(url, err);
            asset_ = [AVURLAsset URLAssetWithURL:url options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            NSArray<AVAssetTrack*>* tracks = [asset_ tracksWithMediaType:AVMediaTypeVideo];
#pragma clang diagnostic pop
            if (tracks.count == 0) { err = "el archivo no tiene vídeo (o el Mac no lo puede leer)"; return false; }
            track_ = tracks[0];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            fps_ = track_.nominalFrameRate;
            start_ = CMTimeGetSeconds(track_.timeRange.start);
            if (!std::isfinite(start_)) start_ = 0;
            dur_ = CMTimeGetSeconds(asset_.duration);
            const CGSize sz = track_.naturalSize;
            NSArray* fd = track_.formatDescriptions;
#pragma clang diagnostic pop
            w_ = (int)sz.width;
            h_ = (int)sz.height;
            if (fd.count > 0) {
                CMFormatDescriptionRef d = (__bridge CMFormatDescriptionRef)fd[0];
                const FourCharCode c = CMFormatDescriptionGetMediaSubType(d);
                switch (c) {
                    case 'apco': codec_ = "Apple ProRes 422 Proxy"; break;
                    case 'apcs': codec_ = "Apple ProRes 422 LT"; break;
                    case 'apcn': codec_ = "Apple ProRes 422"; break;
                    case 'apch': codec_ = "Apple ProRes 422 HQ"; break;
                    case 'ap4h': codec_ = "Apple ProRes 4444"; break;
                    case 'ap4x': codec_ = "Apple ProRes 4444 XQ"; break;
                    case 'avc1': codec_ = "H.264"; break;
                    case 'hvc1': case 'hev1': codec_ = "HEVC"; break;
                    default: {
                        char b[5] = {(char)(c >> 24), (char)(c >> 16), (char)(c >> 8), (char)c, 0};
                        codec_ = b;
                    }
                }
            }
            if (!StartReader(0, err)) return false;
            return true;
        }
    }
    bool IsStill() const override { return still_; }
    double Fps() const override { return fps_; }
    double Duration() const override { return dur_; }
    int Width() const override { return w_; }
    int Height() const override { return h_; }
    std::string Codec() const override { return codec_; }
    bool Next(DecodedFrame& f) override {
        if (still_) {
            if (stillGiven_) return false;
            f = image_;
            stillGiven_ = true;
            return true;
        }
        @autoreleasepool {
            if (!output_) return false;
            for (;;) {
                CMSampleBufferRef sb = [output_ copyNextSampleBuffer];
                if (!sb) return false;
                const double pts = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb));
                CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
                if (!pb) { CFRelease(sb); continue; }
                CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                const int w = (int)CVPixelBufferGetWidth(pb), h = (int)CVPixelBufferGetHeight(pb);
                const size_t rb = CVPixelBufferGetBytesPerRow(pb);
                const uint8_t* base = (const uint8_t*)CVPixelBufferGetBaseAddress(pb);
                f.w = w;
                f.h = h;
                f.fmt = ten_ ? 1 : 0;  // v210 o UYVY (2vuy)
                f.rowBytes = (int)rb;
                f.data.assign(base, base + rb * h);
                f.pts = pts - start_;
                CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                CFRelease(sb);
                if (f.pts < skipUntil_) continue;
                skipUntil_ = -1e9;
                return true;
            }
        }
    }
    bool Seek(double t) override {
        if (still_) { stillGiven_ = false; return true; }
        std::string err;
        if (!StartReader(t, err)) return false;
        skipUntil_ = t - (fps_ > 0 ? 0.25 / fps_ : 0.001);
        return true;
    }

private:
    bool StartReader(double t, std::string& err) {
        if (reader_) [reader_ cancelReading];
        reader_ = nil;
        output_ = nil;
        // v210 (10 bits) y, si el decodificador no lo da, UYVY de 8 bits
        for (int pass = 0; pass < 2; ++pass) {
            NSError* e = nil;
            AVAssetReader* r = [AVAssetReader assetReaderWithAsset:asset_ error:&e];
            if (!r) { err = std::string("no se puede leer: ") + (e ? e.localizedDescription.UTF8String : "?"); return false; }
            const OSType pf = pass == 0 ? kCVPixelFormatType_422YpCbCr10 : kCVPixelFormatType_422YpCbCr8;
            AVAssetReaderTrackOutput* o =
                [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track_
                                                           outputSettings:@{(id)kCVPixelBufferPixelFormatTypeKey: @(pf)}];
            o.alwaysCopiesSampleData = NO;
            if (![r canAddOutput:o]) continue;
            [r addOutput:o];
            if (t > 0) r.timeRange = CMTimeRangeMake(CMTimeMakeWithSeconds(t + start_, 600), kCMTimePositiveInfinity);
            if (![r startReading]) {
                err = std::string("no se puede decodificar: ") + (r.error ? r.error.localizedDescription.UTF8String : "?");
                continue;
            }
            reader_ = r;
            output_ = o;
            ten_ = pass == 0;
            err.clear();
            return true;
        }
        if (err.empty()) err = "el Mac no puede decodificar este vídeo";
        return false;
    }
    bool OpenImage(NSURL* url, std::string& err) {
        still_ = true;
        CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
        if (!src) { err = "no se puede abrir la imagen"; return false; }
        CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
        CFRelease(src);
        if (!img) { err = "no se puede leer la imagen"; return false; }
        w_ = (int)CGImageGetWidth(img);
        h_ = (int)CGImageGetHeight(img);
        // Los valores tal cual, en RGB de 16 bits (sin gestión de color: el espacio de la imagen se mantiene)
        CGColorSpaceRef cs = CGImageGetColorSpace(img);
        const bool rgbSpace = cs && CGColorSpaceGetModel(cs) == kCGColorSpaceModelRGB;
        CGColorSpaceRef use = rgbSpace ? (CGColorSpaceRef)CFRetain(cs) : CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        std::vector<uint16_t> px((size_t)w_ * h_ * 4);
        CGContextRef ctx = CGBitmapContextCreate(px.data(), w_, h_, 16, (size_t)w_ * 8, use,
                                                 kCGImageAlphaNoneSkipLast | kCGBitmapByteOrder16Little);
        CGColorSpaceRelease(use);
        if (!ctx) { CGImageRelease(img); err = "no se puede convertir la imagen"; return false; }
        CGContextDrawImage(ctx, CGRectMake(0, 0, w_, h_), img);
        CGContextRelease(ctx);
        CGImageRelease(img);
        image_.w = w_;
        image_.h = h_;
        image_.fmt = 2;
        image_.rowBytes = ((w_ + 63) / 64) * 256;
        image_.data.assign((size_t)image_.rowBytes * h_, 0);
        for (int y = 0; y < h_; ++y) PackR210VideoLine(&px[(size_t)y * w_ * 4], w_, 4, &image_.data[(size_t)y * image_.rowBytes]);
        NSString* ext = url.pathExtension.lowercaseString;
        codec_ = [ext isEqualToString:@"png"] ? "PNG" : [ext hasPrefix:@"tif"] ? "TIFF" : [ext isEqualToString:@"exr"] ? "OpenEXR" : "JPEG";
        return true;
    }

    AVURLAsset* asset_ = nil;
    AVAssetTrack* track_ = nil;
    AVAssetReader* reader_ = nil;
    AVAssetReaderTrackOutput* output_ = nil;
    bool ten_ = true, still_ = false, stillGiven_ = false;
    int w_ = 0, h_ = 0;
    double fps_ = 0, dur_ = 0, start_ = 0, skipUntil_ = -1e9;
    std::string codec_;
    DecodedFrame image_;
};
}  // namespace

std::unique_ptr<IFileDecoder> CreatePlatformDecoder() { return std::make_unique<MacDecoder>(); }
