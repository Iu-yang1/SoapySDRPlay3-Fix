// Integration test: the real Soapy driver calls these in-process API entry
// points. No SDR hardware, API daemon or physical USB traffic is involved.
#include "SoapySDRPlay.hpp"
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <vector>
#include <future>
#include <chrono>
#include <thread>

namespace {
sdrplay_api_DevParamsT dp{};
sdrplay_api_RxChannelParamsT rx{},rxB{};
bool duo=false;
sdrplay_api_DeviceParamsT params{};
sdrplay_api_CallbackFnsT callbacks{};
void *context=nullptr;
bool running=false, failInit=false, failStop=false;
unsigned starts=0, stops=0, nextSample=0;
}

extern "C" {
sdrplay_api_ErrT sdrplay_api_LockDeviceApi(void) { return sdrplay_api_Success; }
sdrplay_api_ErrT sdrplay_api_UnlockDeviceApi(void) { return sdrplay_api_Success; }
sdrplay_api_ErrT sdrplay_api_GetDevices(sdrplay_api_DeviceT *d, unsigned int *n, unsigned int max)
{
    if(!max) return sdrplay_api_Fail;
    *d = sdrplay_api_DeviceT{};
    std::strcpy(d->SerNo,duo?"MOCKDUO":"MOCKRSP1");
    d->valid=1;
    d->hwVer=duo?SDRPLAY_RSPduo_ID:SDRPLAY_RSP1_ID;
    d->tuner=duo?sdrplay_api_Tuner_Both:sdrplay_api_Tuner_A;
    d->rspDuoMode=duo?sdrplay_api_RspDuoMode_Dual_Tuner:sdrplay_api_RspDuoMode_Unknown;
    *n=1;
    return sdrplay_api_Success;
}
sdrplay_api_ErrT sdrplay_api_SelectDevice(sdrplay_api_DeviceT *d)
{
    d->dev = reinterpret_cast<HANDLE>(&dp);
    return sdrplay_api_Success;
}
sdrplay_api_ErrT sdrplay_api_ReleaseDevice(sdrplay_api_DeviceT *) { return running ? sdrplay_api_Fail : sdrplay_api_Success; }
sdrplay_api_ErrT sdrplay_api_GetDeviceParams(HANDLE, sdrplay_api_DeviceParamsT **p)
{
    dp.fsFreq.fsHz=2000000;
    rx.ctrlParams.decimation.decimationFactor=1;
    params.devParams=&dp;
    params.rxChannelA=&rx;
    rxB.ctrlParams.decimation.decimationFactor=1;
    params.rxChannelB=duo?&rxB:nullptr;
    *p=&params;
    return sdrplay_api_Success;
}
sdrplay_api_ErrT sdrplay_api_DebugEnable(HANDLE, sdrplay_api_DbgLvl_t) {return sdrplay_api_Success;}
sdrplay_api_ErrT sdrplay_api_Init(HANDLE, sdrplay_api_CallbackFnsT *cb, void *ctx)
{
    ++starts;
    if(failInit || running) return sdrplay_api_Fail;
    callbacks=*cb; context=ctx; running=true; nextSample=0;
    return sdrplay_api_Success;
}
sdrplay_api_ErrT sdrplay_api_Uninit(HANDLE)
{
    ++stops;
    if(failStop) return sdrplay_api_Fail;
    running=false;
    return sdrplay_api_Success;
}
}

static void emit(unsigned n, short i, short q)
{
    assert(running);
    std::vector<short> iv(n,i),qv(n,q);
    sdrplay_api_StreamCbParamsT p{};
    p.firstSampleNum=nextSample;
    nextSample+=n;
    callbacks.StreamACbFn(iv.data(),qv.data(),&p,n,0,context);
}
int main()
{
    SoapySDR::Kwargs args; args["serial"]="MOCKRSP1";
    SoapySDRPlay d(args);
    setenv("SOAPY_SDRPLAY_USB_MODE","bulk",1);
    auto *s=d.setupStream(SOAPY_SDR_RX,"CS16");
    assert(d.activateStream(s)==0 && dp.mode==sdrplay_api_BULK);
    assert(d.activateStream(s)==0 && starts==1);
    int flags=0; long long stamp=0;
    std::vector<short> out(2*65536);
    void *b[]={out.data()};
    // Irregular callbacks cross buffer boundaries. Verify both fragments.
    emit(1000,111,-222); emit(64536,333,-444);
    assert(d.readStream(s,b,1000,flags,stamp,1000)==1000);
    assert(out[0]==111 && out[1999]==-222);
    assert(d.readStream(s,b,64536,flags,stamp,1000)==64536);
    assert(out[0]==333 && out[129071]==-444);
    auto stats=d.readSetting("stream_health");
    assert(stats.find("callbacks=2")!=std::string::npos && stats.find("read_delivered=65536")!=std::string::npos);
    assert(stats.find("init_success=1")!=std::string::npos);
    assert(d.readStream(s,b,1,flags,stamp,1000)==SOAPY_SDR_TIMEOUT);
    // Stop/restart restores a deliberately absent callback source.
    assert(d.deactivateStream(s)==0 && stops==1 && !running);
    assert(d.deactivateStream(s)==0 && stops==1);
    assert(d.activateStream(s)==0 && starts==2 && running);
    emit(65536,5,-6);
    assert(d.readStream(s,b,65536,flags,stamp,1000)==65536);
    assert(out[0]==5 && out[1]==-6);
    // Hold a direct buffer through overflow; data must not be overwritten.
    emit(65536,71,-72);
    size_t handle=0;const void *held[1]={nullptr};
    assert(d.acquireReadBuffer(s,handle,held,flags,stamp,1000)==65536);
    for(int k=0;k<10;++k) emit(65536,123,-124);
    assert(static_cast<const short *>(held[0])[0]==71);
    d.releaseReadBuffer(s,handle);
    assert(d.readStream(s,b,1,flags,stamp,1000)==SOAPY_SDR_OVERFLOW);
    assert(d.deactivateStream(s)==0);
    failInit=true;
    assert(d.activateStream(s)<0 && !running);
    failInit=false;
    assert(d.activateStream(s)==0);
    failStop=true;
    assert(d.deactivateStream(s)<0 && running);
    const unsigned before=starts;
    assert(d.activateStream(s)<0 && starts==before);
    failStop=false;
    assert(d.activateStream(s)==0 && starts==before+1);
    assert(d.deactivateStream(s)==0);
    for(int k=0;k<100;++k) {
        assert(d.activateStream(s)==0);
        assert(d.deactivateStream(s)==0);
    }
    // A second setup is a second ownership reference, not another Init.
    auto *same=d.setupStream(SOAPY_SDR_RX,"CS16");
    assert(same==s);
    d.closeStream(same);
    assert(d.activateStream(s)==0);
    // A blocking reader is woken by deactivate (not left at its long timeout).
    auto reader=std::async(std::launch::async,[&] {
        int fl=0; long long ts=0; short temp[2]={}; void *buf[]={temp};
        return d.readStream(s,buf,1,fl,ts,3000000);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    assert(d.deactivateStream(s)==0);
    assert(reader.wait_for(std::chrono::milliseconds(250))==std::future_status::ready);
    assert(reader.get()==SOAPY_SDR_TIMEOUT);
    d.closeStream(s);
    d.writeSetting("usb_transfer_mode","isochronous");
    assert(d.readSetting("usb_transfer_mode")=="isochronous");
    s=d.setupStream(SOAPY_SDR_RX,"CF32");
    assert(d.activateStream(s)==0 && dp.mode==sdrplay_api_ISOCH);
    emit(65536,16384,-8192);
    std::vector<float> f(2*65536);void *fb[]={f.data()};
    assert(d.readStream(s,fb,65536,flags,stamp,1000)==65536);
    assert(f[0]==0.5f && f[1]==-0.25f);
    sdrplay_api_EventParamsT event{};
    callbacks.EventCbFn(sdrplay_api_DeviceRemoved,sdrplay_api_Tuner_A,&event,context);
    assert(d.readStream(s,fb,1,flags,stamp,1000)==SOAPY_SDR_STREAM_ERROR);
    assert(d.deactivateStream(s)==0);
    assert(d.activateStream(s)==SOAPY_SDR_STREAM_ERROR);
    d.closeStream(s);
    // A separate dual-tuner device, unequal callback packet boundaries.
    duo=true;
    SoapySDR::Kwargs da; da["serial"]="MOCKDUO"; da["mode"]="DT";
    SoapySDRPlay pair(da);
    auto *ps=pair.setupStream(SOAPY_SDR_RX,"CS16",{0,1});
    assert(pair.getNumChannels(SOAPY_SDR_RX)==2);
    assert(pair.activateStream(ps)==0);
    const unsigned frames=20480;
    auto send=[&](bool b,unsigned first,unsigned count,short value) {
        std::vector<short> iv(count,value),qv(count,-value);
        sdrplay_api_StreamCbParamsT p{};p.firstSampleNum=first;
        (b?callbacks.StreamBCbFn:callbacks.StreamACbFn)(iv.data(),qv.data(),&p,count,0,context);
    };
    send(false,0,1000,11);send(true,0,8000,22);
    send(false,1000,frames-1000,11);send(true,8000,frames-8000,22);
    std::vector<short> aout(frames*2),bout(frames*2);
    void *pb[]={aout.data(),bout.data()};
    assert(pair.readStream(ps,pb,frames,flags,stamp,1000)==(int)frames);
    assert(aout[0]==11 && aout.back()==-11 && bout[0]==22 && bout.back()==-22);
    assert(pair.deactivateStream(ps)==0);
    assert(pair.activateStream(ps)==0);
    send(true,0,frames,44);send(false,0,frames,33);
    assert(pair.readStream(ps,pb,frames,flags,stamp,1000)==(int)frames);
    assert(aout[0]==33 && bout[0]==44);
    assert(pair.deactivateStream(ps)==0);pair.closeStream(ps);
    std::cout<<"Dual tuner split-packet alignment and restart PASS\n";
    std::cout<<"Actual driver mock: CS16, CF32, overflow, restart, API errors, 100 cycles PASS\n";
}
