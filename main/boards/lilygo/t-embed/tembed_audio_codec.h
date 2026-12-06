#ifndef _TEMBED_AUDIO_CODEC_H
#define _TEMBED_AUDIO_CODEC_H

#include "audio_codec.h"

#include <esp_codec_dev.h>
#include <esp_codec_dev_defaults.h>
#include <mutex>
#include <vector>

// Output: MAX98357A (I2S, no hardware volume -> software volume).
// Input: ES7210 ADC controlled over I2C, data over a separate I2S bus.
class TEmbedAudioCodec : public AudioCodec {
private:
    std::mutex data_if_mutex_;
    const audio_codec_data_if_t* in_data_if_ = nullptr;
    const audio_codec_ctrl_if_t* in_ctrl_if_ = nullptr;
    const audio_codec_if_t* in_codec_if_ = nullptr;
    esp_codec_dev_handle_t input_dev_ = nullptr;
    std::vector<int16_t> mic_buf_;

    virtual int Read(int16_t* dest, int samples) override;
    virtual int Write(const int16_t* data, int samples) override;

public:
    TEmbedAudioCodec(void* i2c_master_handle, int input_sample_rate, int output_sample_rate,
                     gpio_num_t spk_bclk, gpio_num_t spk_ws, gpio_num_t spk_dout,
                     gpio_num_t mic_mclk, gpio_num_t mic_bclk, gpio_num_t mic_ws,
                     gpio_num_t mic_din, uint8_t es7210_addr, float input_gain = 30.0f);
    virtual ~TEmbedAudioCodec();

    virtual void SetOutputVolume(int volume) override;
    virtual void EnableInput(bool enable) override;
    virtual void EnableOutput(bool enable) override;
};

#endif
