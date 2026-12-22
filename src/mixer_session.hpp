#pragma once
#include <windows.h>
#include <cmath>

namespace fm {
// One lease per Windows session instance. Don't infer ownership from a low
// volume, and never write either field back if another owner changed it.
struct MixerSession {
    float original=0, written=0;
    BOOL muted=FALSE, last_mute=FALSE;
    bool captured=false, volume_owned=false, mute_owned=false;
    static bool same(float a,float b){return std::fabs(a-b)<0.0001f;}
    // The level the mod uses while it records an app through the game (about -66 dB). The Windows
    // mixer slider cannot make it (its smallest step is 1%), so an app found there was left behind
    // by an earlier run (a crash, or a new sound stream that took the remembered level). Never
    // treat it as the app's own level: give it back at full volume instead.
    static bool left_quiet(float v){return v>0.f && v<0.0011f;}
    static float own_level(float v){return left_quiet(v)?1.0f:v;}


    // baseline: the app's own level when it differs from what the mixer says now (it was left turned down, #126).
    template<class Volume>
    bool apply(Volume* v,float target,bool unmute,float baseline=-1.f){
        float current;
        BOOL mute;
        if(FAILED(v->GetMasterVolume(&current)) || FAILED(v->GetMute(&mute)))return false;
        const float base = own_level(baseline >= 0.f ? baseline : current);
        if(!captured){
            original=base; muted=mute;
            captured=true;
        }
        // Remember an intervening Windows mixer change as the new baseline.
        if(volume_owned && !same(current,written)){original=own_level(current);volume_owned=false;}
        if(mute_owned && mute!=last_mute){muted=mute;mute_owned=false;}
        bool changed=false;
        if(!same(current,target)){
            if(!volume_owned)original=base;
            if(FAILED(v->SetMasterVolume(target,nullptr)))return false;
            written=target; volume_owned=true; changed=true;
        }
        if(unmute && mute && SUCCEEDED(v->SetMute(FALSE,nullptr))){
            muted=mute; last_mute=FALSE; mute_owned=true;
        }
        return changed;
    }

    template<class Volume>
    void restore(Volume* v){
        BOOL mute; float current;
        // Restore mute first to avoid a burst from a previously muted app.
        if(mute_owned && SUCCEEDED(v->GetMute(&mute)) && mute==last_mute)
            v->SetMute(muted,nullptr);
        if(volume_owned && SUCCEEDED(v->GetMasterVolume(&current)) && same(current,written))
            v->SetMasterVolume(original,nullptr);
        *this={};
    }
};
} // namespace fm
