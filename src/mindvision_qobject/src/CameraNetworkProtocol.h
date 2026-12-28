#ifndef CAMERANETWORKPROTOCOL_H
#define CAMERANETWORKPROTOCOL_H

#include <QByteArray>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtEndian>
#include <QtGlobal>
#include <algorithm>
#include <cstring>

namespace CameraNet {

constexpr quint16 kDefaultServerPort = 8766;

// Packet types framed with a 5-byte header: [uint8 type][uint32 payloadLenBigEndian]
constexpr quint8 kPacketTypeJson  = 0x01;
constexpr quint8 kPacketTypeFrame = 0x02;
constexpr int kPacketHeaderSize   = 5;

// Frame payload header (31 bytes) preceding the encoded image bytes:
//   [0..7]   qint64  timestampMs (big-endian)
//   [8..11]  quint32 width       (big-endian)
//   [12..15] quint32 height      (big-endian)
//   [16]     quint8  encoding    (1 = JPEG, 2 = Raw RGB888)
//   [17..24] quint64 exposureMsBits (IEEE-754 double bits, big-endian)
//   [25..28] qint32  analogGain  (big-endian)
//   [29]     quint8  flags       (bit 0 = autoExposure, bit 1 = remoteRecording)
//   [30]     quint8  aeTarget
constexpr int kFrameHeaderSize = 31;

constexpr quint8 kFrameEncodingJpeg       = 1;
constexpr quint8 kFrameEncodingRawRgb     = 2;
constexpr quint8 kFrameEncodingRawBayerGR = 3; // 2x2: G R / B G (CAMERA_MEDIA_TYPE_BAYGR8)
constexpr quint8 kFrameEncodingRawBayerRG = 4; // 2x2: R G / G B (CAMERA_MEDIA_TYPE_BAYRG8)
constexpr quint8 kFrameEncodingRawBayerGB = 5; // 2x2: G B / R G (CAMERA_MEDIA_TYPE_BAYGB8)
constexpr quint8 kFrameEncodingRawBayerBG = 6; // 2x2: B G / G R (CAMERA_MEDIA_TYPE_BAYBG8)
constexpr quint8 kFrameEncodingRawMono8   = 7; // 8-bit grayscale (CAMERA_MEDIA_TYPE_MONO8)

// Stream quality sentinel values shared by set_stream_config, UI, and CLI:
//   -1     = Raw Bayer8 (lossless 1 byte/px, debayered on client; falls back to Raw RGB888 if non-Bayer)
//    0     = Raw RGB888 (lossless 3 bytes/px)
//   1..100 = JPEG quality
constexpr int kStreamQualityRawBayer8 = -1;
constexpr int kStreamQualityRawRgb888 = 0;

inline bool isRawBayerOrMonoEncoding(quint8 encoding)
{
    return encoding >= kFrameEncodingRawBayerGR && encoding <= kFrameEncodingRawMono8;
}

constexpr quint8 kFrameFlagAutoExposure    = 0x01;
constexpr quint8 kFrameFlagRemoteRecording = 0x02;

struct FramePacketHeader {
    qint64 timestampMs = 0;
    quint32 width = 0;
    quint32 height = 0;
    quint8 encoding = kFrameEncodingJpeg;
    double exposureTimeMs = 0.0;
    qint32 analogGain = 1;
    bool autoExposure = false;
    bool remoteRecording = false;
    quint8 aeTarget = 120;
};

inline QByteArray packPacket(quint8 packetType, const QByteArray &payload)
{
    QByteArray packet;
    packet.resize(kPacketHeaderSize + payload.size());
    uchar *dst = reinterpret_cast<uchar *>(packet.data());
    dst[0] = packetType;
    qToBigEndian<quint32>(static_cast<quint32>(payload.size()), dst + 1);
    if (!payload.isEmpty()) {
        std::memcpy(dst + kPacketHeaderSize, payload.constData(), static_cast<std::size_t>(payload.size()));
    }
    return packet;
}

inline QByteArray packJsonPacket(const QJsonObject &obj)
{
    const QByteArray jsonBytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    return packPacket(kPacketTypeJson, jsonBytes);
}

inline QByteArray packFramePacket(const FramePacketHeader &hdr, const QByteArray &imageBytes)
{
    const quint32 totalPayloadSize = static_cast<quint32>(kFrameHeaderSize + imageBytes.size());
    QByteArray packet;
    packet.resize(kPacketHeaderSize + static_cast<int>(totalPayloadSize));
    uchar *dst = reinterpret_cast<uchar *>(packet.data());

    // 5-byte outer packet header
    dst[0] = kPacketTypeFrame;
    qToBigEndian<quint32>(totalPayloadSize, dst + 1);

    // 31-byte frame metadata header
    uchar *fh = dst + kPacketHeaderSize;
    qToBigEndian<qint64>(hdr.timestampMs, fh + 0);
    qToBigEndian<quint32>(hdr.width, fh + 8);
    qToBigEndian<quint32>(hdr.height, fh + 12);
    fh[16] = hdr.encoding;

    quint64 expBits = 0;
    std::memcpy(&expBits, &hdr.exposureTimeMs, sizeof(double));
    qToBigEndian<quint64>(expBits, fh + 17);

    qToBigEndian<qint32>(hdr.analogGain, fh + 25);

    quint8 flags = 0;
    if (hdr.autoExposure) flags |= kFrameFlagAutoExposure;
    if (hdr.remoteRecording) flags |= kFrameFlagRemoteRecording;
    fh[29] = flags;
    fh[30] = hdr.aeTarget;

    if (!imageBytes.isEmpty()) {
        std::memcpy(fh + kFrameHeaderSize, imageBytes.constData(), static_cast<std::size_t>(imageBytes.size()));
    }
    return packet;
}

inline bool unpackFrameHeader(const uchar *payload, int payloadSize, FramePacketHeader &hdrOut)
{
    if (payloadSize < kFrameHeaderSize) {
        return false;
    }
    hdrOut.timestampMs = qFromBigEndian<qint64>(payload + 0);
    hdrOut.width = qFromBigEndian<quint32>(payload + 8);
    hdrOut.height = qFromBigEndian<quint32>(payload + 12);
    hdrOut.encoding = payload[16];

    const quint64 expBits = qFromBigEndian<quint64>(payload + 17);
    std::memcpy(&hdrOut.exposureTimeMs, &expBits, sizeof(double));

    hdrOut.analogGain = qFromBigEndian<qint32>(payload + 25);
    const quint8 flags = payload[29];
    hdrOut.autoExposure = (flags & kFrameFlagAutoExposure) != 0;
    hdrOut.remoteRecording = (flags & kFrameFlagRemoteRecording) != 0;
    hdrOut.aeTarget = payload[30];
    return true;
}

// Fast, clean same-channel Bilinear 3x3 Bayer8 -> RGB888 demosaicer
// (plus Mono8 -> RGB888 expansion). Pure C++, zero external dependencies.
// Uses same-color neighbor interpolation only so high-gain white-balance channels
// (e.g. 4x R gain on blue-heavy LED illumination) never suffer cross-channel noise
// injection from high-pass sharpening taps.
inline QImage debayer8ToRgb888(const uchar *src, int width, int height, quint8 encoding)
{
    if (!src || width <= 0 || height <= 0) {
        return QImage();
    }

    QImage out(width, height, QImage::Format_RGB888);
    if (out.isNull()) {
        return QImage();
    }

    if (encoding == kFrameEncodingRawMono8 || width < 3 || height < 3) {
        for (int y = 0; y < height; ++y) {
            const uchar *srow = src + static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
            uchar *drow = out.scanLine(y);
            for (int x = 0; x < width; ++x) {
                const uchar v = srow[x];
                drow[x * 3 + 0] = v;
                drow[x * 3 + 1] = v;
                drow[x * 3 + 2] = v;
            }
        }
        return out;
    }

    int rRowParity = 0;
    int rColParity = 0;
    switch (encoding) {
    case kFrameEncodingRawBayerGR: rRowParity = 0; rColParity = 1; break;
    case kFrameEncodingRawBayerRG: rRowParity = 0; rColParity = 0; break;
    case kFrameEncodingRawBayerGB: rRowParity = 1; rColParity = 0; break;
    case kFrameEncodingRawBayerBG: rRowParity = 1; rColParity = 1; break;
    default: return QImage();
    }

    auto reflectIdx = [](int idx, int limit) -> int {
        if (idx < 0) return -idx;
        if (idx >= limit) return 2 * (limit - 1) - idx;
        return idx;
    };

    auto demosaicBorderPixel = [&](int y, int x, uchar *dst) {
        const int ym1 = reflectIdx(y - 1, height);
        const int yp1 = reflectIdx(y + 1, height);
        const int xm1 = reflectIdx(x - 1, width);
        const int xp1 = reflectIdx(x + 1, width);

        const uchar *rm1 = src + static_cast<std::size_t>(ym1) * static_cast<std::size_t>(width);
        const uchar *r0  = src + static_cast<std::size_t>(y)   * static_cast<std::size_t>(width);
        const uchar *rp1 = src + static_cast<std::size_t>(yp1) * static_cast<std::size_t>(width);

        const uchar c = r0[x];
        const bool isRedRow = (y & 1) == rRowParity;
        const bool isRedCol = (x & 1) == rColParity;
        const int h1 = r0[xm1] + r0[xp1];
        const int v1 = rm1[x] + rp1[x];
        const int diag = rm1[xm1] + rm1[xp1] + rp1[xm1] + rp1[xp1];

        if (isRedRow && isRedCol) {
            dst[0] = c;
            dst[1] = static_cast<uchar>((h1 + v1 + 2) >> 2);
            dst[2] = static_cast<uchar>((diag + 2) >> 2);
        } else if (!isRedRow && !isRedCol) {
            dst[0] = static_cast<uchar>((diag + 2) >> 2);
            dst[1] = static_cast<uchar>((h1 + v1 + 2) >> 2);
            dst[2] = c;
        } else if (isRedRow) {
            dst[0] = static_cast<uchar>((h1 + 1) >> 1);
            dst[1] = c;
            dst[2] = static_cast<uchar>((v1 + 1) >> 1);
        } else {
            dst[0] = static_cast<uchar>((v1 + 1) >> 1);
            dst[1] = c;
            dst[2] = static_cast<uchar>((h1 + 1) >> 1);
        }
    };

    // Top border row
    {
        uchar *drow = out.scanLine(0);
        for (int x = 0; x < width; ++x) {
            demosaicBorderPixel(0, x, drow + x * 3);
        }
    }

    // Fast interior rows (1 .. height - 2)
    for (int y = 1; y < height - 1; ++y) {
        const uchar *rm1 = src + static_cast<std::size_t>(y - 1) * static_cast<std::size_t>(width);
        const uchar *r0  = src + static_cast<std::size_t>(y)     * static_cast<std::size_t>(width);
        const uchar *rp1 = src + static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(width);
        uchar *drow = out.scanLine(y);

        demosaicBorderPixel(y, 0, drow);

        const bool isRedRow = (y & 1) == rRowParity;
        if (isRedRow) {
            for (int x = 1; x < width - 1; ++x) {
                uchar *dst = drow + x * 3;
                if ((x & 1) == rColParity) {
                    dst[0] = r0[x];
                    dst[1] = static_cast<uchar>((r0[x - 1] + r0[x + 1] + rm1[x] + rp1[x] + 2) >> 2);
                    dst[2] = static_cast<uchar>((rm1[x - 1] + rm1[x + 1] + rp1[x - 1] + rp1[x + 1] + 2) >> 2);
                } else {
                    dst[0] = static_cast<uchar>((r0[x - 1] + r0[x + 1] + 1) >> 1);
                    dst[1] = r0[x];
                    dst[2] = static_cast<uchar>((rm1[x] + rp1[x] + 1) >> 1);
                }
            }
        } else {
            for (int x = 1; x < width - 1; ++x) {
                uchar *dst = drow + x * 3;
                if ((x & 1) == rColParity) {
                    dst[0] = static_cast<uchar>((rm1[x] + rp1[x] + 1) >> 1);
                    dst[1] = r0[x];
                    dst[2] = static_cast<uchar>((r0[x - 1] + r0[x + 1] + 1) >> 1);
                } else {
                    dst[0] = static_cast<uchar>((rm1[x - 1] + rm1[x + 1] + rp1[x - 1] + rp1[x + 1] + 2) >> 2);
                    dst[1] = static_cast<uchar>((r0[x - 1] + r0[x + 1] + rm1[x] + rp1[x] + 2) >> 2);
                    dst[2] = r0[x];
                }
            }
        }

        demosaicBorderPixel(y, width - 1, drow + (width - 1) * 3);
    }

    // Bottom border row
    {
        const int y = height - 1;
        uchar *drow = out.scanLine(y);
        for (int x = 0; x < width; ++x) {
            demosaicBorderPixel(y, x, drow + x * 3);
        }
    }

    return out;
}

} // namespace CameraNet

#endif // CAMERANETWORKPROTOCOL_H
