#include "StreamHealth.hpp"
#include <cassert>
#include <iostream>
int main()
{
    StreamSession s;
    int starts=0, stops=0;
    auto init=[&]{ ++starts; return 0; };
    auto uninit=[&]{ ++stops; return 0; };
    assert(s.start(init)==0 && s.running);
    assert(s.start(init)==0 && starts==1);
    assert(s.stop(uninit)==0 && !s.running);
    assert(s.stop(uninit)==0 && stops==1);
    for(int i=0;i<1000;++i){assert(s.start(init)==0);assert(s.stop(uninit)==0);}
    assert(starts==1001 && stops==1001);
    assert(s.start([]{return -2;})==-2 && !s.running);
    assert(s.start(init)==0 && s.running);
    assert(s.stop([]{return -2;})==-2 && s.running);
    assert(s.stop(uninit)==0 && !s.running);
    StreamHealth h;
    assert(h.ageMs()==-1);
    h.observe(0xfffffff0u,16,false);
    h.observe(0,32,false);
    assert(h.discontinuities==0 && h.samples==48);
    h.observe(16,32,false);
    assert(h.discontinuities==1);
    h.observe(99,4,true);
    assert(h.discontinuities==1);
    assert(h.callbacks==4 && h.ageMs()>=0);
    assert(h.shouldLog() && !h.shouldLog());
    h.newSession();
    assert(h.callbacks==0 && h.ageMs()==-1);
    std::cout<<"Lifecycle and sequence diagnostics: PASS\n";
}
