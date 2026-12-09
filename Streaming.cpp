/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2015 Charles J. Cliffe
 * Copyright (c) 2020 Franco Venturi - changes for SDRplay API version 3
 *                                     and Dual Tuner for RSPduo

 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:

 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.

 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "SoapySDRPlay.hpp"
#include <iostream>
#include <cstdlib>
#include <memory>

std::vector<std::string> SoapySDRPlay::getStreamFormats(const int direction, const size_t channel) const
{
    std::vector<std::string> formats;

    formats.push_back("CS16");
    formats.push_back("CF32");

    return formats;
}

std::string SoapySDRPlay::getNativeStreamFormat(const int direction, const size_t channel, double &fullScale) const
{
     fullScale = 32767;
     return "CS16";
}

SoapySDR::ArgInfoList SoapySDRPlay::getStreamArgsInfo(const int direction, const size_t channel) const
{
    SoapySDR::ArgInfoList streamArgs;

    return streamArgs;
}

/*******************************************************************
 * Async thread work
 ******************************************************************/

static void _rx_callback_A(short *xi, short *xq, sdrplay_api_StreamCbParamsT *params,
                           unsigned int numSamples, unsigned int reset, void *cbContext)
{
    SoapySDRPlay *self = (SoapySDRPlay *)cbContext;
    self->dispatchRx(xi, xq, params, numSamples, reset, 0);
}

static void _rx_callback_B(short *xi, short *xq, sdrplay_api_StreamCbParamsT *params,
                           unsigned int numSamples, unsigned int reset, void *cbContext)
{
    SoapySDRPlay *self = (SoapySDRPlay *)cbContext;
    self->dispatchRx(xi, xq, params, numSamples, reset, 1);
}

static void _ev_callback(sdrplay_api_EventT eventId, sdrplay_api_TunerSelectT tuner,
                         sdrplay_api_EventParamsT *params, void *cbContext)
{
    SoapySDRPlay *self = (SoapySDRPlay *)cbContext;
    return self->ev_callback(eventId, tuner, params);
}

void SoapySDRPlay::dispatchRx(short *xi, short *xq, sdrplay_api_StreamCbParamsT *params,
                              unsigned int numSamples, unsigned int reset, size_t channel)
{
    // Pin the stream until the callback has finished. Never hold this lock across API calls.
    std::lock_guard<std::mutex> pin(callbackMutex);
    auto *stream = _streams[channel];
    if (!stream || !stream->active.load()) return;
    std::lock_guard<std::mutex> lock(stream->mutex);
    if (!stream->active.load()) return;

    if (params->grChanged) gr_changed = params->grChanged;
    if (params->rfChanged) rf_changed = params->rfChanged;
    if (params->fsChanged) fs_changed = params->fsChanged;
    stream->health.observe(params->firstSampleNum, numSamples, reset || params->fsChanged);
    if (reset || params->fsChanged)
    {
        stream->discardQueued();
        stream->reset = true;
    }
    const size_t words = 2 * stream->wordShorts;
    const size_t target = std::max<size_t>(1, stream->slotFrames.load()) * words;
    size_t consumed = 0;
    while (consumed < numSamples)
    {
        size_t slot = stream->tail;
        if (stream->slots[slot] >= 2)
        {
            // An acquired slot is never overwritten, even on overflow.
            stream->overflowEvent = true;
            stream->health.dropped += numSamples - consumed;
            stream->cond.notify_all();
            return;
        }
        auto &buff = stream->buffs[slot];
        if (buff.size() >= target)
        {
            stream->slots[slot] = 2;
            stream->ready.push_back(slot);
            stream->tail = (slot + 1) % numBuffers;
            stream->cond.notify_one();
            continue;
        }
        stream->slots[slot] = 1;
        const size_t take = std::min<size_t>(numSamples - consumed, (target - buff.size()) / words);
        if (!take) break;
        const size_t offset = buff.size();
        buff.resize(offset + take * words);
        if (stream->shortFormat)
        {
            short *dst = buff.data() + offset;
            for (size_t i = 0; i < take; ++i)
            {
                *dst++ = xi[consumed+i];
                *dst++ = xq[consumed+i];
            }
        }
        else
        {
            // memcpy avoids writing floats through a short object's alias.
            for (size_t i = 0; i < take; ++i)
            {
                float iq[2] = {xi[consumed+i] / 32768.0f, xq[consumed+i] / 32768.0f};
                std::memcpy(buff.data() + offset + i*words, iq, sizeof(iq));
            }
        }
        consumed += take;
        if (buff.size() == target)
        {
            stream->slots[slot] = 2;
            stream->ready.push_back(slot);
            stream->tail = (slot + 1) % numBuffers;
            stream->cond.notify_one();
        }
    }
}

void SoapySDRPlay::ev_callback(sdrplay_api_EventT eventId, sdrplay_api_TunerSelectT tuner, sdrplay_api_EventParamsT *params)
{
    if (eventId == sdrplay_api_GainChange)
    {
        //Beware, lnaGRdB is really the LNA GR, NOT the LNA state !
        //sdrplay_api_GainCbParamT gainParams = params->gainParams;
        //unsigned int gRdB = gainParams.gRdB;
        //unsigned int lnaGRdB = gainParams.lnaGRdB;
        // gainParams.currGain is a calibrated gain value
        //if (gRdB < 200)
        //{
        //    current_gRdB = gRdB;
        //}
    }
    else if (eventId == sdrplay_api_PowerOverloadChange)
    {
        sdrplay_api_PowerOverloadCbEventIdT powerOverloadChangeType = params->powerOverloadParams.powerOverloadChangeType;
        if (powerOverloadChangeType == sdrplay_api_Overload_Detected)
        {
            sdrplay_api_Update(device.dev, device.tuner, sdrplay_api_Update_Ctrl_OverloadMsgAck, sdrplay_api_Update_Ext1_None);
            // OVERLOAD DETECTED
        }
        else if (powerOverloadChangeType == sdrplay_api_Overload_Corrected)
        {
            sdrplay_api_Update(device.dev, device.tuner, sdrplay_api_Update_Ctrl_OverloadMsgAck, sdrplay_api_Update_Ext1_None);
            // OVERLOAD CORRECTED
        }
    }
    else if (eventId == sdrplay_api_DeviceRemoved)
    {
        // Notify readStream() that the device has been removed so that
        // the application can be closed gracefully
        SoapySDR_log(SOAPY_SDR_ERROR, "Device has been removed. Stopping.");
        device_unavailable = true;
        std::lock_guard<std::mutex> pin(callbackMutex);
        for (auto *s : _streams) if (s) {
            std::lock_guard<std::mutex> lock(s->mutex);
            s->cond.notify_all();
        }
    }
    else if (eventId == sdrplay_api_RspDuoModeChange)
    {
        if (params->rspDuoModeParams.modeChangeType == sdrplay_api_MasterDllDisappeared)
        {
            // Notify readStream() that the master stream has been removed
            // so that the application can be closed gracefully
            SoapySDR_log(SOAPY_SDR_ERROR, "Master stream has been removed. Stopping.");
            device_unavailable = true;
        std::lock_guard<std::mutex> pin(callbackMutex);
        for (auto *s : _streams) if (s) {
            std::lock_guard<std::mutex> lock(s->mutex);
            s->cond.notify_all();
        }
        }
    }
}

/*******************************************************************
 * Stream API
 ******************************************************************/

SoapySDRPlay::SoapySDRPlayStream::SoapySDRPlayStream(size_t channel,
                                                     size_t numBuffers,
                                                     unsigned long bufferLength)
{
    std::lock_guard<std::mutex> lock(mutex);

    this->channel = channel;

    slots.assign(numBuffers, 0);

    // allocate buffers
    buffs.resize(numBuffers);
    for (auto &buff : buffs) buff.reserve(bufferLength);
}

SoapySDRPlay::SoapySDRPlayStream::~SoapySDRPlayStream()
{
}

void SoapySDRPlay::SoapySDRPlayStream::discardQueued()
{
    ready.clear();
    for (size_t i = 0; i < slots.size(); ++i)
        if (slots[i] != 3) { slots[i] = 0; buffs[i].clear(); }
    for (size_t i = 0; i < slots.size(); ++i)
        if (slots[i] == 0) { tail = i; break; }
}

SoapySDR::Stream *SoapySDRPlay::setupStream(const int direction,
                                            const std::string &format,
                                            const std::vector<size_t> &channels,
                                            const SoapySDR::Kwargs &args)
{
    size_t nchannels = device.hwVer == SDRPLAY_RSPduo_ID && device.rspDuoMode == sdrplay_api_RspDuoMode_Dual_Tuner ? 2 : 1;

    // check the channel configuration
    if (channels.size() > 1 or (channels.size() > 0 and channels.at(0) >= nchannels))
    {
       throw std::runtime_error("setupStream invalid channel selection");
    }

    if (direction != SOAPY_SDR_RX || (format != "CS16" && format != "CF32"))
        throw std::runtime_error("setupStream: RX CS16 or CF32 required");
    const size_t channel = channels.empty() ? 0 : channels.front();
    std::lock_guard<std::mutex> state(_general_state_mutex);
    std::lock_guard<std::mutex> pin(callbackMutex);
    auto *s = _streams[channel];
    if (s && s->shortFormat != (format == "CS16"))
        throw std::runtime_error("setupStream: close previous stream before changing format");
    if (!s)
    {
        const unsigned int words = format == "CS16" ? 1 : sizeof(float)/sizeof(short);
        s = new SoapySDRPlayStream(channel, numBuffers, bufferElems*elementsPerSample*words);
        s->shortFormat = format == "CS16";
        s->wordShorts = words;
        _streams[channel] = s;
    }
    ++_streamsRefCount[channel]; // ownership belongs to setup/close, not activation
    SoapySDR_logf(SOAPY_SDR_INFO, "Using format %s.", format.c_str());
    return reinterpret_cast<SoapySDR::Stream *>(s);
}

int SoapySDRPlay::stopApiLocked()
{
    const int result = apiSession.stop([&]() {
        const auto err = sdrplay_api_Uninit(device.dev);
        if (err != sdrplay_api_Success)
        {
            SoapySDR_logf(SOAPY_SDR_ERROR, "BG5JSU Uninit failed: %s", sdrplay_api_GetErrorString(err));
            return SOAPY_SDR_STREAM_ERROR;
        }
        SoapySDR_log(SOAPY_SDR_INFO, "BG5JSU API Uninit OK");
        return 0;
    });
    streamActive = apiSession.running;
    return result;
}

int SoapySDRPlay::stopStreamLocked(SoapySDRPlayStream *s)
{
    {
        std::lock_guard<std::mutex> lock(s->mutex);
        s->active = false;
        s->cond.notify_all();
    }
    // A reader in wait_for has been woken. Quiesce readStream before discarding its fragment.
    {
        std::lock_guard<std::mutex> reader(s->anotherMutex);
        std::lock_guard<std::mutex> lock(s->mutex);
        if (s->nElems && s->slots[s->currentHandle] == 3)
        {
            s->slots[s->currentHandle] = 0;
            s->buffs[s->currentHandle].clear();
        }
        s->nElems = 0;
        s->currentBuff = nullptr;
        s->discardQueued();
        s->overflowEvent = false;
        s->reset = false;
    }
    for (auto *other : _streams)
        if (other && other->active.load()) return 0;
    return stopApiLocked();
}

void SoapySDRPlay::closeStream(SoapySDR::Stream *stream)
{
    std::lock_guard<std::mutex> state(_general_state_mutex);
    auto *s = reinterpret_cast<SoapySDRPlayStream *>(stream);
    if (!s || _streams[s->channel] != s) return;
    if (--_streamsRefCount[s->channel] > 0) return;
    const int rc = stopStreamLocked(s);
    if (rc) SoapySDR_log(SOAPY_SDR_ERROR, "BG5JSU closeStream: API stop failed; next activation must retry stop");
    std::unique_ptr<SoapySDRPlayStream> retired;
    {
        std::lock_guard<std::mutex> pin(callbackMutex);
        _streams[s->channel] = nullptr;
        retired.reset(s);
    }
}

size_t SoapySDRPlay::getStreamMTU(SoapySDR::Stream *stream) const
{
    return bufferElems;
}

int SoapySDRPlay::activateStream(SoapySDR::Stream *stream, const int flags,
                                 const long long timeNs, const size_t numElems)
{
    if (flags != 0 || numElems != 0) return SOAPY_SDR_NOT_SUPPORTED;
    std::lock_guard<std::mutex> state(_general_state_mutex);
    auto *s = reinterpret_cast<SoapySDRPlayStream *>(stream);
    if (!s || _streams[s->channel] != s) return SOAPY_SDR_STREAM_ERROR;
    if (device_unavailable) return SOAPY_SDR_STREAM_ERROR;
    if (s->active.load()) return 0;
    bool anotherActive = false;
    for (auto *other : _streams)
        if (other && other->active.load()) anotherActive = true;
    // A previous Uninit failure is not an active application stream.
    if (!anotherActive && apiSession.running && stopApiLocked() != 0)
        return SOAPY_SDR_STREAM_ERROR;
    {
        std::lock_guard<std::mutex> reader(s->anotherMutex);
        std::lock_guard<std::mutex> lock(s->mutex);
        s->discardQueued();
        s->overflowEvent = false;
        s->reset = false;
        s->health.newSession();
        s->slotFrames = std::max(1u, bufferElems / std::max(1u, static_cast<unsigned int>(chParams->ctrlParams.decimation.decimationFactor)));
        s->active = true; // Init can call the callback before returning.
        s->cond.notify_all();
    }
    if (anotherActive) return 0;

    sdrplay_api_DebugEnable(device.dev, sdrplay_api_DbgLvl_Disable);
    chParams->tunerParams.dcOffsetTuner.dcCal = 4;
    chParams->tunerParams.dcOffsetTuner.speedUp = 0;
    chParams->tunerParams.dcOffsetTuner.trackTime = 63;
    sdrplay_api_CallbackFnsT cbFns;
    cbFns.StreamACbFn = _rx_callback_A;
    cbFns.StreamBCbFn = _rx_callback_B;
    cbFns.EventCbFn = _ev_callback;
    // Runtime override is read at activation. Default remains the build setting.
    const char *env = std::getenv("SOAPY_SDRPLAY_USB_MODE");
    std::string mode = requestedUsbMode == "auto" ? (env ? env : "") : requestedUsbMode;
    if (mode.empty())
    {
#ifdef STREAMING_USB_MODE_BULK
        mode = "bulk";
#else
        mode = "isochronous";
#endif
    }
    if (mode != "bulk" && mode != "isochronous")
    {
        s->active = false;
        SoapySDR_log(SOAPY_SDR_ERROR, "SOAPY_SDRPLAY_USB_MODE must be bulk or isochronous");
        return SOAPY_SDR_STREAM_ERROR;
    }
    // Slave devices may not expose device-level parameters.
    if (deviceParams->devParams)
        deviceParams->devParams->mode = mode == "bulk" ? sdrplay_api_BULK : sdrplay_api_ISOCH;
    lastUsbMode = mode;
    SoapySDR_logf(SOAPY_SDR_INFO, "BG5JSU requested USB mode %s", mode.c_str());
    const int rc = apiSession.start([&]() {
        auto err = sdrplay_api_Init(device.dev, &cbFns, this);
        if (err != sdrplay_api_Success)
        {
            SoapySDR_logf(SOAPY_SDR_ERROR, "BG5JSU Init failed: %s", sdrplay_api_GetErrorString(err));
            return SOAPY_SDR_STREAM_ERROR;
        }
        SoapySDR_log(SOAPY_SDR_INFO, "BG5JSU API Init OK");
        return 0;
    });
    streamActive = apiSession.running;
    if (rc)
    {
        std::lock_guard<std::mutex> lock(s->mutex);
        s->active = false;
        s->discardQueued();
        s->cond.notify_all();
    }
    return rc;
}

int SoapySDRPlay::deactivateStream(SoapySDR::Stream *stream, const int flags, const long long timeNs)
{
    if (flags != 0) return SOAPY_SDR_NOT_SUPPORTED;
    std::lock_guard<std::mutex> state(_general_state_mutex);
    auto *s = reinterpret_cast<SoapySDRPlayStream *>(stream);
    if (!s || _streams[s->channel] != s) return SOAPY_SDR_STREAM_ERROR;
    return stopStreamLocked(s);
}

int SoapySDRPlay::readStream(SoapySDR::Stream *stream,
                             void * const *buffs,
                             const size_t numElems,
                             int &flags,
                             long long &timeNs,
                             const long timeoutUs)
{
    auto *sdrplay_stream = reinterpret_cast<SoapySDRPlayStream *>(stream);
    if (device_unavailable) return SOAPY_SDR_STREAM_ERROR;
    if (!sdrplay_stream->active.load()) {
        std::unique_lock<std::mutex> wait(sdrplay_stream->mutex);
        sdrplay_stream->cond.wait_for(wait, std::chrono::microseconds(timeoutUs), [&] {
            return sdrplay_stream->active.load() || device_unavailable.load();
        });
        if (device_unavailable) return SOAPY_SDR_STREAM_ERROR;
        if (!sdrplay_stream->active.load()) return SOAPY_SDR_TIMEOUT;
    }
    std::lock_guard<std::mutex> lock(sdrplay_stream->anotherMutex);
    if (device_unavailable) return SOAPY_SDR_STREAM_ERROR;
    if (!sdrplay_stream->active.load()) return SOAPY_SDR_TIMEOUT;
    flags = 0;
    if (sdrplay_stream->reset.load() && sdrplay_stream->nElems) {
        releaseReadBuffer(stream, sdrplay_stream->currentHandle);
        sdrplay_stream->nElems = 0;
        sdrplay_stream->currentBuff = nullptr;
    }
    // are elements left in the buffer? if not, do a new read.
    if (sdrplay_stream->nElems == 0)
    {
        const void *acquired[1] = {nullptr};
        int ret = this->acquireReadBuffer(stream, sdrplay_stream->currentHandle, acquired, flags, timeNs, timeoutUs);

        if (ret < 0)
        {
            // Do not generate logs here, as interleaving with stream indicators
            //SoapySDR_logf(SOAPY_SDR_WARNING, "readStream() failed: %s", SoapySDR_errToStr(ret));
            return ret;
        }
        sdrplay_stream->currentBuff = static_cast<const short *>(acquired[0]);
        sdrplay_stream->nElems = ret;
    }

    size_t returnedElems = std::min(sdrplay_stream->nElems.load(), numElems);

    // copy into user's buff - always write to buffs[0] since each stream
    // can have only one rx/channel
    std::memcpy(buffs[0], sdrplay_stream->currentBuff, returnedElems * 2 * sdrplay_stream->wordShorts * sizeof(short));

    // bump variables for next call into readStream
    sdrplay_stream->nElems -= returnedElems;

    // scope lock here to update stream->currentBuff position
    {
        std::lock_guard <std::mutex> lock(sdrplay_stream->mutex);
        sdrplay_stream->currentBuff += returnedElems * elementsPerSample * sdrplay_stream->wordShorts;
        sdrplay_stream->health.delivered += returnedElems;
    }

    // return number of elements written to buff
    if (sdrplay_stream->nElems != 0)
    {
        flags |= SOAPY_SDR_MORE_FRAGMENTS;
    }
    else
    {
        this->releaseReadBuffer(stream, sdrplay_stream->currentHandle);
    }
    return (int)returnedElems;
}

/*******************************************************************
 * Direct buffer access API
 ******************************************************************/

size_t SoapySDRPlay::getNumDirectAccessBuffers(SoapySDR::Stream *stream)
{
    SoapySDRPlayStream *sdrplay_stream = reinterpret_cast<SoapySDRPlayStream *>(stream);
    std::lock_guard <std::mutex> lockA(sdrplay_stream->mutex);
    return sdrplay_stream->buffs.size();
}

int SoapySDRPlay::getDirectAccessBufferAddrs(SoapySDR::Stream *stream, const size_t handle, void **buffs)
{
    SoapySDRPlayStream *sdrplay_stream = reinterpret_cast<SoapySDRPlayStream *>(stream);
    std::lock_guard <std::mutex> lockA(sdrplay_stream->mutex);
    // always write to buffs[0] since each stream can have only one rx/channel
    buffs[0] = sdrplay_stream->buffs[handle].data();
    return 0;
}

int SoapySDRPlay::acquireReadBuffer(SoapySDR::Stream *stream,
                                    size_t &handle,
                                    const void **buffs,
                                    int &flags,
                                    long long &timeNs,
                                    const long timeoutUs)
{
    SoapySDRPlayStream *sdrplay_stream = reinterpret_cast<SoapySDRPlayStream *>(stream);

    std::unique_lock <std::mutex> lock(sdrplay_stream->mutex);

    auto *s = sdrplay_stream;
    auto ready = [&] { return !s->active.load() || device_unavailable.load() ||
                             s->reset.load() || s->overflowEvent || !s->ready.empty(); };
    if (!ready()) s->cond.wait_for(lock, std::chrono::microseconds(timeoutUs), ready);
    if (device_unavailable) return SOAPY_SDR_STREAM_ERROR;
    if (!s->active.load()) return SOAPY_SDR_TIMEOUT;
    const bool reset = s->reset.exchange(false);
    if (reset || s->overflowEvent)
    {
        const bool overflow = s->overflowEvent;
        s->overflowEvent = false;
        s->discardQueued();
        if (overflow) return SOAPY_SDR_OVERFLOW;
        // Wait on the next invocation instead of publishing pre-reset data.
        return SOAPY_SDR_TIMEOUT;
    }
    if (s->ready.empty())
    {
        logStreamHealth(s);
        return SOAPY_SDR_TIMEOUT;
    }
    handle = s->ready.front();
    s->ready.pop_front();
    s->slots[handle] = 3;
    buffs[0] = s->buffs[handle].data();
    flags = 0;
    return static_cast<int>(s->buffs[handle].size() / (2 * s->wordShorts));
}

void SoapySDRPlay::releaseReadBuffer(SoapySDR::Stream *stream, const size_t handle)
{
    auto *s = reinterpret_cast<SoapySDRPlayStream *>(stream);
    std::lock_guard<std::mutex> lock(s->mutex);
    if (handle < s->slots.size() && s->slots[handle] == 3)
    {
        s->buffs[handle].clear();
        s->slots[handle] = 0;
    }
}

void SoapySDRPlay::logStreamHealth(SoapySDRPlayStream *s)
{
    if (!s->health.shouldLog()) return;
    SoapySDR_logf(SOAPY_SDR_WARNING,
        "BG5JSU RX timeout: channel=%zu callbacks=%llu samples=%llu delivered=%llu dropped=%llu seq_discontinuities=%llu last_callback_ms=%lld fifo_ready=%zu",
        s->channel, (unsigned long long)s->health.callbacks, (unsigned long long)s->health.samples,
        (unsigned long long)s->health.delivered, (unsigned long long)s->health.dropped,
        (unsigned long long)s->health.discontinuities, (long long)s->health.ageMs(), s->ready.size());
}
