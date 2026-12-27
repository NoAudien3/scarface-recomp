// mixer output through libSceAudioOut
#include <thread>
#include <vector>

#include "audio/audio.h"
#include "core/log.h"
#include "sce.h"

namespace audio {

void StartOutput(std::function<void(float*, uint32_t)> render) {
    std::thread([render] {
        constexpr uint32_t kFrames = 512;
        sceAudioOutInit();
        int port = sceAudioOutOpen(0xFF, 0, 0, kFrames, kRate, 4);  // system user, main port, float stereo
        if (port < 1) LOGE("audio: sceAudioOutOpen failed (%08X), no sound", unsigned(port));
        // two buffers: the one handed over last may still be playing
        std::vector<float> buf(kFrames * 2 * 2);
        for (uint32_t n = 0;; n ^= 1) {
            float* b = &buf[n * kFrames * 2];
            render(b, kFrames);
            // blocks until the port takes the buffer; without a port the mixer still has to advance
            if (port < 1 || sceAudioOutOutput(port, b) < 0)
                std::this_thread::sleep_for(std::chrono::microseconds(kFrames * 1000000ull / kRate));
        }
    }).detach();
}

}  // namespace audio
