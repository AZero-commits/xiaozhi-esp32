#include "tembed_audio_codec.h"

#include <esp_log.h>
#include <driver/i2c_master.h>
#include <driver/i2s_std.h>
#include <driver/i2s_tdm.h>
#include <algorithm>

#define TAG "TEmbedAudioCodec"

TEmbedAudioCodec::TEmbedAudioCodec(void* i2c_master_handle, int input_sample_rate,
                                   int output_sample_rate, gpio_num_t spk_bclk, gpio_num_t spk_ws,
                                   gpio_num_t spk_dout, gpio_num_t mic_mclk, gpio_num_t mic_bclk,
                                   gpio_num_t mic_ws, gpio_num_t mic_din, uint8_t es7210_addr,
                                   float input_gain) {
    duplex_ = false;
    input_reference_ = false;
    input_channels_ = 1;
    input_sample_rate_ = input_sample_rate;
    output_sample_rate_ = output_sample_rate;
    input_gain_ = input_gain;

    // ---- Speaker: I2S0 TX, standard Philips, stereo (mono duplicated in Write) ----
    i2s_chan_config_t tx_chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM,
        .dma_frame_num = AUDIO_CODEC_DMA_FRAME_NUM,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    ESP_ERROR_CHECK(i2s_new_channel(&tx_chan_cfg, &tx_handle_, nullptr));

    i2s_std_config_t std_cfg = {};
    std_cfg.clk_cfg.sample_rate_hz = (uint32_t)output_sample_rate_;
    std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    std_cfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                           I2S_SLOT_MODE_STEREO);
    std_cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    std_cfg.gpio_cfg.bclk = spk_bclk;
    std_cfg.gpio_cfg.ws = spk_ws;
    std_cfg.gpio_cfg.dout = spk_dout;
    std_cfg.gpio_cfg.din = I2S_GPIO_UNUSED;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &std_cfg));

    // ---- Microphones: I2S1 RX in TDM (4 slots) from ES7210 ----
    i2s_chan_config_t rx_chan_cfg = tx_chan_cfg;
    rx_chan_cfg.id = I2S_NUM_1;
    ESP_ERROR_CHECK(i2s_new_channel(&rx_chan_cfg, nullptr, &rx_handle_));

    i2s_tdm_config_t tdm_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)input_sample_rate_,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
            .bclk_div = 8,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = i2s_tdm_slot_mask_t(I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
            .ws_width = I2S_TDM_AUTO_WS_WIDTH,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = false,
            .big_endian = false,
            .bit_order_lsb = false,
            .skip_mask = false,
            .total_slot = I2S_TDM_AUTO_SLOT_NUM
        },
        .gpio_cfg = {
            .mclk = mic_mclk,
            .bclk = mic_bclk,
            .ws = mic_ws,
            .dout = I2S_GPIO_UNUSED,
            .din = mic_din,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false }
        }
    };
    ESP_ERROR_CHECK(i2s_channel_init_tdm_mode(rx_handle_, &tdm_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_));
    ESP_ERROR_CHECK(i2s_channel_enable(rx_handle_));

    // ---- ES7210 control over I2C ----
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_1,
        .rx_handle = rx_handle_,
        .tx_handle = nullptr,
    };
    in_data_if_ = audio_codec_new_i2s_data(&i2s_cfg);
    assert(in_data_if_ != nullptr);

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = (i2c_port_t)0,
        .addr = es7210_addr,
        .bus_handle = i2c_master_handle,
    };
    in_ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(in_ctrl_if_ != nullptr);

    es7210_codec_cfg_t es7210_cfg = {};
    es7210_cfg.ctrl_if = in_ctrl_if_;
    es7210_cfg.mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4;
    in_codec_if_ = es7210_codec_new(&es7210_cfg);
    assert(in_codec_if_ != nullptr);

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = in_codec_if_,
        .data_if = in_data_if_,
    };
    input_dev_ = esp_codec_dev_new(&dev_cfg);
    assert(input_dev_ != nullptr);

    ESP_LOGI(TAG, "T-Embed audio codec initialized");
}

TEmbedAudioCodec::~TEmbedAudioCodec() {
    if (input_enabled_) {
        esp_codec_dev_close(input_dev_);
    }
    esp_codec_dev_delete(input_dev_);
    audio_codec_delete_codec_if(in_codec_if_);
    audio_codec_delete_ctrl_if(in_ctrl_if_);
    audio_codec_delete_data_if(in_data_if_);
}

void TEmbedAudioCodec::SetOutputVolume(int volume) {
    // MAX98357A has no hardware volume, so it is applied in software in Write().
    AudioCodec::SetOutputVolume(std::clamp(volume, 0, 100));
}

void TEmbedAudioCodec::EnableInput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (enable == input_enabled_) {
        return;
    }
    if (enable) {
        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 16,
            .channel = 4,
            .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0) | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1) |
                            ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2) | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3),
            .sample_rate = (uint32_t)input_sample_rate_,
            .mclk_multiple = 0,
        };
        ESP_ERROR_CHECK(esp_codec_dev_open(input_dev_, &fs));
        ESP_ERROR_CHECK(esp_codec_dev_set_in_gain(input_dev_, input_gain_));
    } else {
        ESP_ERROR_CHECK(esp_codec_dev_close(input_dev_));
    }
    AudioCodec::EnableInput(enable);
}

void TEmbedAudioCodec::EnableOutput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (enable == output_enabled_) {
        return;
    }
    // I2S TX is always running; samples are simply not written when disabled.
    AudioCodec::EnableOutput(enable);
}

int TEmbedAudioCodec::Read(int16_t* dest, int samples) {
    if (!input_enabled_) {
        return samples;
    }
    // Read 4 TDM slots per frame and mix them down to mono.
    mic_buf_.resize(samples * 4);
    if (esp_codec_dev_read(input_dev_, mic_buf_.data(), mic_buf_.size() * sizeof(int16_t)) != ESP_CODEC_DEV_OK) {
        return samples;
    }
    for (int i = 0; i < samples; i++) {
        int32_t sum = 0;
        for (int c = 0; c < 4; c++) {
            sum += mic_buf_[i * 4 + c];
        }
        dest[i] = (int16_t)std::clamp(sum / 2, (int32_t)INT16_MIN, (int32_t)INT16_MAX);
    }
    return samples;
}

int TEmbedAudioCodec::Write(const int16_t* data, int samples) {
    if (!output_enabled_) {
        return samples;
    }
    // Quadratic volume curve feels more natural than linear.
    int32_t gain = (output_volume_ * output_volume_) * 256 / 10000;  // 0..256
    std::vector<int16_t> stereo(samples * 2);
    for (int i = 0; i < samples; i++) {
        int16_t s = (int16_t)(((int32_t)data[i] * gain) >> 8);
        stereo[i * 2] = s;
        stereo[i * 2 + 1] = s;
    }
    size_t written = 0;
    i2s_channel_write(tx_handle_, stereo.data(), stereo.size() * sizeof(int16_t), &written, portMAX_DELAY);
    return samples;
}
