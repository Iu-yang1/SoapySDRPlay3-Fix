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
    if (!stream->dual.empty()) { dualRx(stream, xi, xq, params, numSamples, reset, channel); return; }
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
            stream->tail = (slot + 1) % stream->slots.size();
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
            stream->tail = (slot + 1) % stream->slots.size();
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
    channels.push_back(channel);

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
    if (!dual.empty()) { drainPending = true; if (!dualHasHeld()) dualDrain(); return; }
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
    const size_t nchannels = isDualTuner() ? 2 : 1;
    std::vector<size_t> selected = channels;
    if (selected.empty()) selected.push_back(0);
    if (direction != SOAPY_SDR_RX || (format != "CS16" && format != "CF32"))
        throw std::runtime_error("setupStream: RX CS16 or CF32 required");
    if (selected.size() > nchannels || (selected.size() == 2 && selected[0] == selected[1]))
        throw std::runtime_error("setupStream invalid channel selection");
    for (size_t ch : selected) if (ch >= nchannels)
        throw std::runtime_error("setupStream invalid channel selection");
    const size_t channel = selected.front();
    std::lock_guard<std::mutex> state(_general_state_mutex);
    std::lock_guard<std::mutex> pin(callbackMutex);
    auto *s = _streams[channel];
    if (s && (s->channels != selected || s->shortFormat != (format == "CS16")))
        throw std::runtime_error("setupStream: close overlapping stream before changing channels or format");
    for (size_t ch : selected) if (_streams[ch] && _streams[ch] != s)
        throw std::runtime_error("setupStream overlapping channel selection");
    if (!s)
    {
        const unsigned int words = format == "CS16" ? 1 : sizeof(float)/sizeof(short);
        const bool paired = selected.size() == 2;
        s = new SoapySDRPlayStream(channel, paired ? 0 : singleNumBuffers, singleBufferElems*elementsPerSample*words);
        s->channels = selected;
        s->shortFormat = format == "CS16";
        s->wordShorts = words;
        if (paired) s->dualInit(numBuffers, bufferElems*elementsPerSample*words);
        for (size_t ch : selected) _streams[ch] = s;
    }
    for (size_t ch : selected) ++_streamsRefCount[ch];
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
        if (s->nElems) {
            if (!s->dual.empty()) s->dualRelease(s->currentHandle);
            else if (s->slots[s->currentHandle] == 3) {
                s->slots[s->currentHandle] = 0;
                s->buffs[s->currentHandle].clear();
            }
        }
        for (auto &ch : s->dual) ch.current = nullptr;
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
    for (size_t ch : s->channels) --_streamsRefCount[ch];
    if (_streamsRefCount[s->channel] > 0) return;
    const int rc = stopStreamLocked(s);
    if (rc) SoapySDR_log(SOAPY_SDR_ERROR, "BG5JSU closeStream: API stop failed; next activation must retry stop");
    std::unique_ptr<SoapySDRPlayStream> retired;
    {
        std::lock_guard<std::mutex> pin(callbackMutex);
        for (size_t ch : s->channels) _streams[ch] = nullptr;
        retired.reset(s);
    }
}

size_t SoapySDRPlay::getStreamMTU(SoapySDR::Stream *stream) const
{
    auto *s = reinterpret_cast<SoapySDRPlayStream *>(stream);
    return s->dual.empty() ? singleBufferElems : bufferElems;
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
        for (auto &ch : s->dual) ch.health.newSession();
        const unsigned int frames = s->dual.empty() ? singleBufferElems : bufferElems;
        s->slotFrames = std::max(1u, frames / std::max(1u, static_cast<unsigned int>(getChannelParams(s->channel)->ctrlParams.decimation.decimationFactor)));
        s->active = true; // Init can call the callback before returning.
        s->cond.notify_all();
    }
    if (anotherActive) return 0;

    sdrplay_api_DebugEnable(device.dev, sdrplay_api_DbgLvl_Disable);
    for (size_t channel : getAllChannels()) {
        auto *p = getChannelParams(channel);
        p->tunerParams.dcOffsetTuner.dcCal = 4;
        p->tunerParams.dcOffsetTuner.speedUp = 0;
        p->tunerParams.dcOffsetTuner.trackTime = 63;
    }
    sdrplay_api_RxChannelParamsT tunerB;
    if (isDualTuner()) tunerB = *deviceParams->rxChannelB;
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
    if (!rc && isDualTuner()) restoreTunerB(tunerB);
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
        for (auto &ch : sdrplay_stream->dual) ch.current = nullptr;
    }
    // are elements left in the buffer? if not, do a new read.
    if (sdrplay_stream->nElems == 0)
    {
        const void *acquired[2] = {nullptr,nullptr};
        int ret = this->acquireReadBuffer(stream, sdrplay_stream->currentHandle, acquired, flags, timeNs, timeoutUs);

        if (ret < 0)
        {
            // Do not generate logs here, as interleaving with stream indicators
            //SoapySDR_logf(SOAPY_SDR_WARNING, "readStream() failed: %s", SoapySDR_errToStr(ret));
            return ret;
        }
        if (sdrplay_stream->dual.empty()) sdrplay_stream->currentBuff = static_cast<const short *>(acquired[0]);
        else for (size_t i=0;i<sdrplay_stream->dual.size();++i) sdrplay_stream->dual[i].current=static_cast<const short *>(acquired[i]);
        sdrplay_stream->nElems = ret;
    }

    size_t returnedElems = std::min(sdrplay_stream->nElems.load(), numElems);

    // copy into user's buff - always write to buffs[0] since each stream
    // can have only one rx/channel
    const size_t bytes = returnedElems * 2 * sdrplay_stream->wordShorts * sizeof(short);
    if (sdrplay_stream->dual.empty()) std::memcpy(buffs[0], sdrplay_stream->currentBuff, bytes);
    else for (size_t i=0;i<sdrplay_stream->dual.size();++i) std::memcpy(buffs[i],sdrplay_stream->dual[i].current,bytes);

    // bump variables for next call into readStream
    sdrplay_stream->nElems -= returnedElems;

    // scope lock here to update stream->currentBuff position
    {
        std::lock_guard <std::mutex> lock(sdrplay_stream->mutex);
        const size_t words = returnedElems * elementsPerSample * sdrplay_stream->wordShorts;
        if (sdrplay_stream->dual.empty()) sdrplay_stream->currentBuff += words;
        else for (auto &ch : sdrplay_stream->dual) { ch.current += words; ch.health.delivered += returnedElems; }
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
    return sdrplay_stream->dual.empty() ? sdrplay_stream->buffs.size() : sdrplay_stream->held.size();
}

int SoapySDRPlay::getDirectAccessBufferAddrs(SoapySDR::Stream *stream, const size_t handle, void **buffs)
{
    SoapySDRPlayStream *sdrplay_stream = reinterpret_cast<SoapySDRPlayStream *>(stream);
    std::lock_guard <std::mutex> lockA(sdrplay_stream->mutex);
    // always write to buffs[0] since each stream can have only one rx/channel
    if (sdrplay_stream->dual.empty()) buffs[0] = sdrplay_stream->buffs[handle].data();
    else for(size_t i=0;i<sdrplay_stream->dual.size();++i) buffs[i]=sdrplay_stream->dual[i].buffs[handle].data();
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
    if (!s->dual.empty()) {
        auto ready = [&] { return !s->active.load() || device_unavailable.load() ||
            s->reset.load() || s->overflowEvent || (!s->drainPending && s->dualReady()>0); };
        if (!ready()) s->cond.wait_for(lock,std::chrono::microseconds(timeoutUs),ready);
        if (device_unavailable) return SOAPY_SDR_STREAM_ERROR;
        if (!s->active.load()) return SOAPY_SDR_TIMEOUT;
        const bool reset = s->reset.exchange(false);
        if (reset || s->overflowEvent) {
            const bool overflow=s->overflowEvent;
            s->overflowEvent=false;
            s->discardQueued();
            return overflow ? SOAPY_SDR_OVERFLOW : SOAPY_SDR_TIMEOUT;
        }
        if (s->drainPending || !s->dualReady()) {
            logStreamHealth(s); return SOAPY_SDR_TIMEOUT;
        }
        handle=s->dualHead;
        if (!s->dualAligned(handle)) {
            s->discardQueued();
            return SOAPY_SDR_OVERFLOW;
        }
        s->held[handle]=true;
        size_t count=s->dual.front().buffs[handle].size()/(2*s->wordShorts);
        for(size_t i=0;i<s->dual.size();++i) {
            buffs[i]=s->dual[i].buffs[handle].data();
            count=std::min(count,s->dual[i].buffs[handle].size()/(2*s->wordShorts));
            --s->dual[i].count; // ready only; held tracked separately
        }
        s->dualHead=(s->dualHead+1)%s->held.size();
        flags=0;
        return static_cast<int>(count);
    }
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
    if (!s->dual.empty()) { s->dualRelease(handle); return; }
    if (handle < s->slots.size() && s->slots[handle] == 3)
    {
        s->buffs[handle].clear();
        s->slots[handle] = 0;
    }
}

void SoapySDRPlay::logStreamHealth(SoapySDRPlayStream *s)
{
    if (!s->dual.empty()) {
        for(size_t i=0;i<s->dual.size();++i) {
            auto &h=s->dual[i].health;
            if(h.shouldLog()) SoapySDR_logf(SOAPY_SDR_WARNING,"BG5JSU RX timeout: channel=%zu callbacks=%llu samples=%llu last_callback_ms=%lld fifo_ready=%zu",s->channels[i],(unsigned long long)h.callbacks,(unsigned long long)h.samples,(long long)h.ageMs(),s->dualReady());
        }
        return;
    }
    if (!s->health.shouldLog()) return;
    SoapySDR_logf(SOAPY_SDR_WARNING,
        "BG5JSU RX timeout: channel=%zu callbacks=%llu samples=%llu delivered=%llu dropped=%llu seq_discontinuities=%llu last_callback_ms=%lld fifo_ready=%zu",
        s->channel, (unsigned long long)s->health.callbacks, (unsigned long long)s->health.samples,
        (unsigned long long)s->health.delivered, (unsigned long long)s->health.dropped,
        (unsigned long long)s->health.discontinuities, (long long)s->health.ageMs(), s->ready.size());
}

/* Dual-tuner path: upstream sample-number slot boundaries are retained.
 * Each physical tuner owns a ring; matching slots are handed out together.
 * Drains must wait for held direct-access buffers to be released. */
void SoapySDRPlay::SoapySDRPlayStream::dualInit(size_t n, size_t reserve)
{
    dual.resize(channels.size());
    held.assign(n,false);
    for(auto &c : dual) {
        c.buffs.resize(n);
        c.first.resize(n);
        for(auto &b:c.buffs) b.reserve(reserve);
    }
}
size_t SoapySDRPlay::SoapySDRPlayStream::dualReady() const
{
    size_t n=dual.front().count;
    for(const auto &c:dual) n=std::min(n,c.count);
    return n;
}
bool SoapySDRPlay::SoapySDRPlayStream::dualAligned(size_t i) const
{
    for(const auto &c:dual)
        if(c.first[i]!=dual.front().first[i] || c.buffs[i].size()!=dual.front().buffs[i].size()) return false;
    return true;
}
bool SoapySDRPlay::SoapySDRPlayStream::dualHasHeld() const
{
    return std::find(held.begin(),held.end(),true)!=held.end();
}
void SoapySDRPlay::SoapySDRPlayStream::dualDrain()
{
    dualHead=0;
    deliveredCallbacks=0;
    for(auto &c:dual) {
        c.tail=0; c.count=0; c.awaitingBoundary=true;
        for(auto &b:c.buffs) b.clear();
    }
    drainPending=false;
}
void SoapySDRPlay::SoapySDRPlayStream::dualRelease(size_t i)
{
    if(i>=held.size() || !held[i]) return;
    for(auto &c:dual) c.buffs[i].clear();
    held[i]=false;
    if(drainPending && !dualHasHeld()) dualDrain();
    cond.notify_all();
}
void SoapySDRPlay::dualRx(SoapySDRPlayStream *s,short *xi,short *xq,
                        sdrplay_api_StreamCbParamsT *p,unsigned int n,unsigned int reset,size_t channel)
{
    const auto i=std::find(s->channels.begin(),s->channels.end(),channel)-s->channels.begin();
    auto &c=s->dual[i];
    c.health.observe(p->firstSampleNum,n,reset||p->fsChanged);
    if(reset||p->fsChanged) {
        // Both tuners may report the initial reset. Only drain a running pair
        // after a real discontinuity, rather than discarding the first tuner
        // each time the second reports its initial reset.
        if(c.health.callbacks>1) { s->reset=true; s->discardQueued(); }
    }
    if(s->drainPending) { c.health.dropped+=n; return; }
    const unsigned int frames=std::max(1u,s->slotFrames.load());
    const size_t words=2*s->wordShorts;
    unsigned int consumed=0;
    while(consumed<n) {
        const unsigned int sample=p->firstSampleNum+consumed;
        const unsigned int off=sample%frames;
        const unsigned int take=std::min(n-consumed,frames-off);
        if(c.awaitingBoundary) {
            if(off!=0) { consumed+=take; continue; }
            c.awaitingBoundary=false;
        }
        if(c.count==s->held.size() || s->held[c.tail]) {
            s->overflowEvent=true; c.health.dropped+=n-consumed; s->cond.notify_all(); return;
        }
        auto &b=c.buffs[c.tail];
        if(b.empty()) c.first[c.tail]=sample;
        // Never join a discontinuous packet to an existing slot.
        if(b.size()!=size_t(off)*words) {
            s->overflowEvent=true; c.health.dropped+=n-consumed; s->cond.notify_all(); return;
        }
        const size_t old=b.size();
        b.resize(old+take*words);
        for(size_t j=0;j<take;++j) {
            if(s->shortFormat) {
                b[old+2*j]=xi[consumed+j]; b[old+2*j+1]=xq[consumed+j];
            } else {
                const float iq[2]={xi[consumed+j]/32768.0f,xq[consumed+j]/32768.0f};
                std::memcpy(b.data()+old+j*words,iq,sizeof(iq));
            }
        }
        consumed+=take;
        if(b.size()==frames*words) {
            c.tail=(c.tail+1)%s->held.size(); ++c.count; s->cond.notify_all();
        }
    }
}
