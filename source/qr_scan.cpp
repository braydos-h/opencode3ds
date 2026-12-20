#include "qr_scan.hpp"

#include <quirc/quirc.h>

#include <algorithm>
#include <array>
#include <limits>
#include <new>

namespace oc3ds {
namespace {

constexpr int frameWidth = 320;
constexpr int frameHeight = 240;
constexpr int previewWidth = frameWidth / 2;
constexpr int previewHeight = frameHeight / 2;
constexpr std::size_t frameBytes = frameWidth * frameHeight * sizeof(u16);
constexpr int maximumPayload = 2048;
constexpr u64 receiveTimeoutMs = 2500;
constexpr u64 decodeIntervalMs = 100;
constexpr u32 camera = SELECT_OUT1;
constexpr u32 port = PORT_CAM1;

u8 luminance(u16 pixel)
{
    const unsigned red = (pixel >> 8) & 0xf8;
    const unsigned green = (pixel >> 3) & 0xfc;
    const unsigned blue = (pixel << 3) & 0xf8;
    return static_cast<u8>((77 * red + 150 * green + 29 * blue) >> 8);
}

std::optional<std::string> decode(quirc* decoder, const u16* frame, bool invert)
{
    auto* grayscale = quirc_begin(decoder, nullptr, nullptr);
    const u8 mask = invert ? 0xff : 0;
    for (int i = 0; i < frameWidth * frameHeight; ++i) {
        grayscale[i] = luminance(frame[i]) ^ mask;
    }
    quirc_end(decoder);

    const int count = quirc_count(decoder);
    for (int i = 0; i < count; ++i) {
        quirc_code code;
        quirc_data data;
        quirc_extract(decoder, i, &code);
        auto result = quirc_decode(&code, &data);
        if (result == QUIRC_ERROR_DATA_ECC) {
            quirc_flip(&code);
            result = quirc_decode(&code, &data);
        }
        if (result == QUIRC_SUCCESS && data.payload_len > 0 && data.payload_len <= maximumPayload) {
            return std::string(reinterpret_cast<const char*>(data.payload), data.payload_len);
        }
    }
    return std::nullopt;
}

} // namespace

struct QrScanner::State {
    ~State()
    {
        if (capturing) {
            CAMU_StopCapture(port);
            CAMU_ClearBuffer(port);
        }
        if (receiveEvent != 0) svcCloseHandle(receiveEvent);
        if (errorEvent != 0) svcCloseHandle(errorEvent);
        if (activated) CAMU_Activate(SELECT_NONE);
        if (cameraReady) camExit();
        if (frame) linearFree(frame);
        if (decoder) quirc_destroy(decoder);
    }

    bool receive()
    {
        receiveStarted = osGetTime();
        return R_SUCCEEDED(CAMU_SetReceiving(&receiveEvent, frame, port, frameBytes,
                                             static_cast<s16>(transferBytes))) && receiveEvent != 0;
    }

    bool restartCapture()
    {
        if (restarted || R_FAILED(CAMU_StopCapture(port))) return false;
        restarted = true;
        capturing = false;
        svcCloseHandle(receiveEvent);
        receiveEvent = 0;
        if (R_FAILED(CAMU_ClearBuffer(port)) || R_FAILED(CAMU_StartCapture(port))) return false;
        capturing = true;
        return receive();
    }

    quirc* decoder = nullptr;
    u16* frame = nullptr;
    std::array<u8, previewWidth * previewHeight> preview;
    Handle receiveEvent = 0;
    Handle errorEvent = 0;
    u32 transferBytes = 0;
    u64 receiveStarted = 0;
    u64 nextDecode = 0;
    bool cameraReady = false;
    bool activated = false;
    bool capturing = false;
    bool hasPreview = false;
    bool invert = false;
    bool restarted = false;
};

QrScanner::QrScanner() = default;
QrScanner::~QrScanner() = default;

bool QrScanner::start()
{
    if (active()) return true;
    error_.clear();
    state_.reset(new (std::nothrow) State);
    if (!state_) return fail("Not enough memory to scan a QR code.");
    auto& scan = *state_;
    scan.frame = static_cast<u16*>(linearAlloc(frameBytes));
    scan.decoder = quirc_new();
    if (!scan.frame || !scan.decoder || quirc_resize(scan.decoder, frameWidth, frameHeight) < 0) {
        return fail("Not enough memory to scan a QR code.");
    }

    if (R_FAILED(camInit())) return fail("Could not open the 3DS camera.");
    scan.cameraReady = true;
    if (R_FAILED(CAMU_SetSize(camera, SIZE_QVGA, CONTEXT_A)) ||
        R_FAILED(CAMU_SetOutputFormat(camera, OUTPUT_RGB_565, CONTEXT_A)) ||
        R_FAILED(CAMU_SetFrameRate(camera, FRAME_RATE_8_5)) ||
        R_FAILED(CAMU_SetTrimming(port, false)) ||
        R_FAILED(CAMU_GetMaxBytes(&scan.transferBytes, frameWidth, frameHeight)) ||
        scan.transferBytes == 0 || scan.transferBytes > std::numeric_limits<s16>::max() ||
        R_FAILED(CAMU_SetTransferBytes(port, scan.transferBytes, frameWidth, frameHeight))) {
        return fail("Could not configure the 3DS camera.");
    }

    if (R_FAILED(CAMU_Activate(camera))) return fail("Could not activate the outer camera.");
    scan.activated = true;
    if (R_FAILED(CAMU_GetBufferErrorInterruptEvent(&scan.errorEvent, port)) || scan.errorEvent == 0 ||
        R_FAILED(CAMU_ClearBuffer(port)) || R_FAILED(CAMU_StartCapture(port))) {
        return fail("Could not start camera capture.");
    }
    scan.capturing = true;
    if (!scan.receive()) return fail("Could not receive camera frames.");
    return true;
}

void QrScanner::stop()
{
    state_.reset();
}

bool QrScanner::active() const
{
    return state_ != nullptr;
}

bool QrScanner::fail(const char* message)
{
    stop();
    error_ = message;
    return false;
}

std::optional<std::string> QrScanner::poll()
{
    if (!active()) return std::nullopt;
    auto& scan = *state_;
    const Handle events[] = {scan.errorEvent, scan.receiveEvent};
    s32 ready = -1;
    const Result result = svcWaitSynchronizationN(&ready, events, 2, false, 0);
    const u64 now = osGetTime();
    if (R_DESCRIPTION(result) == RD_TIMEOUT) {
        if (now - scan.receiveStarted > receiveTimeoutMs) fail("Camera timed out. Open QR pairing again.");
        return std::nullopt;
    }
    if (result == 0 && ready == 0 && scan.restartCapture()) return std::nullopt;
    if (result != 0 || ready != 1) {
        fail("Camera capture was interrupted. Open QR pairing again.");
        return std::nullopt;
    }

    svcCloseHandle(scan.receiveEvent);
    scan.receiveEvent = 0;
    scan.restarted = false;
    GSPGPU_InvalidateDataCache(scan.frame, frameBytes);
    for (int y = 0; y < previewHeight; ++y) {
        for (int x = 0; x < previewWidth; ++x) {
            scan.preview[y * previewWidth + x] = luminance(scan.frame[(2 * y) * frameWidth + 2 * x]);
        }
    }
    scan.hasPreview = true;

    if (now >= scan.nextDecode) {
        auto payload = decode(scan.decoder, scan.frame, scan.invert);
        // A dark terminal can render an inverted QR code. Try one polarity per frame.
        scan.invert = !scan.invert;
        scan.nextDecode = now + decodeIntervalMs;
        if (payload) {
            stop();
            return payload;
        }
    }

    if (!scan.receive()) fail("Could not receive camera frames.");
    return std::nullopt;
}

void QrScanner::drawPreview(const Screen& screen, Rect bounds) const
{
    if (!state_ || !state_->hasPreview || bounds.w < 1 || bounds.h < 1) return;
    const int width = std::min(bounds.w, bounds.h * previewWidth / previewHeight);
    const int height = width * previewHeight / previewWidth;
    const Rect image{bounds.x + (bounds.w - width) / 2, bounds.y + (bounds.h - height) / 2, width, height};
    screen.grayscale(image, state_->preview.data(), previewWidth, previewHeight);
}

} // namespace oc3ds
