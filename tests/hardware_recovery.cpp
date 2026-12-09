// Standalone hardware probe; run only with OpenWebRX stopped.
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Formats.hpp>
#include <SoapySDR/Errors.h>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <vector>
int main(int argc,char **argv)
{
    if(argc!=5) {
        std::cerr<<"usage: hardware-recovery frequency_hz sample_rate cycles seconds_per_cycle\n";
        return 2;
    }
    SoapySDR::Kwargs args;
    args["driver"]="sdrplay"; args["serial"]="0000000001";
    auto *d=SoapySDR::Device::make(args);
    if(!d) return 2;
    SoapySDR::Stream *s=nullptr;
    int status=0;
    try {
        const double rate=std::stod(argv[2]);
        const int cycles=std::stoi(argv[3]), seconds=std::stoi(argv[4]);
        d->setSampleRate(SOAPY_SDR_RX,0,rate);
        d->setFrequency(SOAPY_SDR_RX,0,std::stod(argv[1]));
        d->setGainMode(SOAPY_SDR_RX,0,true);
        d->writeSetting("rfgain_sel","2");
        d->writeSetting("agc_setpoint","-30");
        s=d->setupStream(SOAPY_SDR_RX,SOAPY_SDR_CF32);
        std::vector<float> iq(16384*2);
        void *buffers[]={iq.data()};
        for(int c=0;c<cycles;++c) {
            if(d->activateStream(s)!=0) throw std::runtime_error("activate failed");
            auto start=std::chrono::steady_clock::now();
            unsigned long long count=0; int timeouts=0,overflows=0;
            while(std::chrono::steady_clock::now()-start<std::chrono::seconds(seconds)) {
                int flags=0;long long ts=0;
                int n=d->readStream(s,buffers,16384,flags,ts,1000000);
                if(n>0) count+=n;
                else if(n==SOAPY_SDR_TIMEOUT) ++timeouts;
                else if(n==SOAPY_SDR_OVERFLOW) ++overflows;
                else throw std::runtime_error("readStream error "+std::to_string(n));
            }
            double elapsed=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
            int rc=d->deactivateStream(s);
            std::cout<<"cycle="<<c+1<<" samples="<<count<<" rate="<<count/elapsed<<" timeouts="<<timeouts<<" overflows="<<overflows<<" stop="<<rc<<std::endl;
            if(rc || !count) throw std::runtime_error("no data or deactivate failure");
        }
    } catch(const std::exception &e) {std::cerr<<e.what()<<std::endl;status=1;}
    if(s) d->closeStream(s);
    SoapySDR::Device::unmake(d);
    return status;
}
