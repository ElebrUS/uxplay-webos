#include "audio.h"
#ifdef DIRECT_EXPERIMENT
#include "direct_clip.h"
#endif
#include "h264.h"
#include "media.h"
#include "receiver.h"
#include "shell.h"
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <fstream>
#include <sys/stat.h>

int main() {
    umask(0077);start_log("uxplay.log");
    const char *app_id = getenv("APPID");
    if (!app_id) app_id = "com.github.danlflh.uxplaywebos";
#ifdef DIRECT_EXPERIMENT
    // Optional application-local configuration for a native LGNC test package.
    std::ifstream starfish_config(app_directory() + "/experimental-starfish.txt");
    const bool starfish_lab = starfish_config.good();
    std::string lab_audio;
    const bool split_lab = starfish_lab && std::getline(starfish_config, lab_audio) && lab_audio == "sdl";
    std::string experimental_id;
    std::ifstream experimental(app_directory() + "/experimental-lgnc.txt");
    if (std::getline(experimental, experimental_id) && !experimental_id.empty() &&
        experimental_id.size() < 128 &&
        experimental_id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.") == std::string::npos) {
        app_id = experimental_id.c_str();
        setenv("UXPLAY_NAME", split_lab ? "UxPlay Starfish SDL Lab" :
               starfish_lab ? "UxPlay Starfish Lab" : "UxPlay Hardware Lab", 1);
    }
    if (starfish_lab) setenv("UXPLAY_STARFISH", "1", 1);
    if (split_lab) setenv("UXPLAY_STARFISH_AUDIO", "sdl", 1);
#endif
    Shell shell;if(!shell.open())return 1;
    shell.screen("Starting AirPlay receiver","");
#ifdef DIRECT_EXPERIMENT
    DirectClip direct;
#endif
    Receiver receiver;
#ifdef DIRECT_EXPERIMENT
    receiver.direct = &direct;
#endif
    if(!receiver.start(app_directory()+"/state")) {
        shell.screen("Could not start. See uxplay.log","");
        while(shell.pump())SDL_Delay(50);
        return 1;
    }
#ifdef WEBOS14
    Media media(shell.renderer);
#else
    Media media;
#endif
    AudioDecoder decoder;
    bool opened=false,have_pending=false,last_paused=false,audio_started=false;
#ifdef WEBOS14
    bool video_active = false;
#endif
    int width=1280,height=720;
    Packet pending;
    std::vector<uint8_t> configuration;
    uint64_t origin=0;
    int64_t audio_end=0;
    std::vector<uint8_t> silence(441*4,0);
    int64_t start=0,last_ui=0,last_stats=0,stall=0;
    unsigned video_count=0,audio_count=0,decode_errors=0,late_audio=0,silence_blocks=0;
    auto clear_playback=[&](){
        media.close();decoder.reset();opened=false;have_pending=false;
#ifdef WEBOS14
        video_active = false;
#endif
        origin=0;start=0;stall=0;audio_end=0;configuration.clear();last_ui=0;last_paused=false;audio_started=false;
    };
    auto finish=[&](){ clear_playback(); receiver.disconnect(); };
#ifdef DIRECT_EXPERIMENT
    bool direct_active = false;
    media.set_overlay([&]() { direct.draw_controls(shell, media); });
    auto start_direct = [&]() {
        clear_playback();
        receiver.clear();
        receiver.reset = false;
    };
#endif
    bool keep_awake = false;
    SDL_EnableScreenSaver();
    auto set_keep_awake = [&](bool active) {
        if (keep_awake == active) return;
        keep_awake = active;
        if (active) SDL_DisableScreenSaver();
        else SDL_EnableScreenSaver();
    };
    bool running=true;
    while(running) {
        int64_t now=now_ns();
        Action action=shell.action();
        if(action==Action::Exit)break;
#ifdef DIRECT_EXPERIMENT
        const bool handled = direct_active && direct.remote(action, media,
            (action == Action::PointerClick || action == Action::PointerMove) ? shell.pointer() : SDL_Point{});
        const bool stop_direct = direct_active && action == Action::Back && !handled;
        if (stop_direct) direct.stop();
        direct_active = direct.tick(media, decoder, shell, app_id, start_direct,
                                    [&](const char *status) { receiver.show(status); });
        if (direct_active || stop_direct || handled) {
            set_keep_awake(direct_active);
            receiver.reset.exchange(false);
            SDL_Delay(3);
            continue;
        }
#endif
        if(action==Action::Back) {
            if(opened||receiver.mirror||!receiver.pin().empty())finish();else break;
        }
        if(!opened&&(action==Action::Left||action==Action::Right)) {
            receiver.adjust_audio_delay(action==Action::Right?25:-25);last_ui=0;
        }
        if(receiver.reset.exchange(false))finish();
        if(receiver.activity && now-receiver.activity>20000000000LL && (opened||receiver.mirror)) {
            fprintf(stderr,"[session] idle timeout\n");
            finish();receiver.show("Connection lost. Connect again.");
        }
        set_keep_awake(opened || receiver.mirror);
        if(receiver.audio_flush.exchange(false))decoder.reset();
        if(opened) {
            media.tick();
            bool paused=receiver.paused;
            if(paused!=last_paused) {media.pause(paused);last_paused=paused;}
            if(media.failed) {finish();receiver.show("Playback error. Connect again.");}
            // Some senders negotiate audio after mirroring starts. Prime the PCM
            // track only until the first real packet arrives. Filling later gaps
            // advances audio_end past delayed RTP packets and drops real audio.
            int fills=0;
            while(opened && !audio_started && !last_paused && now-receiver.last_audio_arrival>500000000 && now-start-audio_end>100000000 && fills++<10) {
                auto r=media.feed(silence.data(),silence.size(),audio_end,false);
                if(r!=FeedResult::Accepted)break;
                audio_end+=10000000;
                ++silence_blocks;
            }
        }
        if(!opened && now-last_ui>200000000) {
            shell.screen(receiver.status(),receiver.pin(),receiver.audio_delay_ms);last_ui=now;
        }
        if(now-last_stats>5000000000LL) {
            if(opened)fprintf(stderr,"[stats] video=%u audio=%u frame_events=%u overflow=%u audio_errors=%u late_audio=%u silence=%u\n",video_count,audio_count,media.frames.load(),receiver.overflow.load(),decode_errors,late_audio,silence_blocks);
            rotate_log();last_stats=now;
        }
        if(!have_pending) {
            // Leave future packets in the shared queue so late-arriving video can
            // precede deliberately delayed audio. Avoid head-of-line blocking.
            uint64_t latest=opened?origin+uint64_t(std::max<int64_t>(0,now-start)):UINT64_MAX;
            have_pending=receiver.pop(pending,latest);
        }
        if(!have_pending){SDL_Delay(3);continue;}
#ifdef WEBOS14
        if (!opened && !pending.video && receiver.audio_only) {
            if (!media.open(app_id, width, height, true)) {
                finish();
                receiver.show("Could not start audio.");
                continue;
            }
            opened = true;
            origin = pending.timestamp;
            start = now + 200000000;
            video_count = audio_count = decode_errors = late_audio = silence_blocks = 0;
            shell.screen("Playing AirPlay audio", "", receiver.audio_delay_ms);
            fprintf(stderr, "[session] standalone audio\n");
        }
        if (opened && !video_active && pending.video) {
            media.close();
            decoder.reset();
            opened = audio_started = false;
            audio_end = 0;
        }
#endif
        if(!opened) {
            // Start on a random-access video frame. Pre-roll audio is intentionally
            // discarded, then both streams share this frame's remote NTP origin.
            if(!pending.video) {have_pending=false;continue;}
            auto info=inspect_h264(pending.data.data(),pending.data.size());
            if(!info.valid){have_pending=false;continue;}
            if(!info.configuration.empty())configuration=info.configuration;
            if(info.width) {width=info.width;height=info.height;}
            if(!info.keyframe||configuration.empty()) {have_pending=false;continue;}
            if(!media.open(app_id,width,height,true)) {
                finish();receiver.show("Could not open the TV decoder.");continue;
            }
            opened=true;origin=pending.timestamp;start=now+200000000;stall=0;
            video_count=audio_count=decode_errors=late_audio=silence_blocks=0;
#ifdef WEBOS14
            video_active = true;
#endif
            shell.transparent();
            fprintf(stderr,"[session] %dx%d audio=%d\n",width,height,int(receiver.has_audio));
        }
        int64_t pts=pending.timestamp>=origin ? int64_t(pending.timestamp-origin) : -int64_t(origin-pending.timestamp);
        if(pts<0){have_pending=false;continue;}
        // Large clock discontinuities require a fresh AirPlay session, not an unbounded queue.
        if(pts>now-start+5000000000LL) {fprintf(stderr,"[session] timestamp discontinuity\n");finish();receiver.show("Device clock changed. Connect again.");continue;}
        if(now<start+pts) {SDL_Delay(2);continue;}
        if(pending.video && pending.codec==0) {
            auto info=inspect_h264(pending.data.data(),pending.data.size());
            if(!info.valid){have_pending=false;continue;}
            if(!info.configuration.empty())configuration=info.configuration;
            if(info.width && (width!=info.width||height!=info.height)) {
#ifdef WEBOS14
                width = info.width;
                height = info.height;
#else
                media.close();width=info.width;height=info.height;
                if(!info.keyframe || !media.open(app_id,width,height,true)) {finish();continue;}
                origin=pending.timestamp;start=now;pts=0;audio_end=0;audio_started=false;decoder.reset();
#endif
                fprintf(stderr,"[session] geometry=%dx%d\n",width,height);
            }
#ifdef WEBOS14
            if (info.keyframe && info.configuration.empty() && !configuration.empty()) {
                pending.data.insert(pending.data.begin(), configuration.begin(), configuration.end());
            }
#endif
            pending.codec=1; // Already parsed: do not repeat on decoder back-pressure.
        }
        if(!pending.video && pending.codec!=0) {
            std::vector<uint8_t> pcm;
            if(!decoder.decode(pending.codec,pending.data.data(),pending.data.size(),pcm)) {
                if(++decode_errors<=5)fprintf(stderr,"[audio] decode failure ct=%u\n",pending.codec);
                have_pending=false;continue;
            }
            pending.data.swap(pcm);pending.codec=0;
            float volume=receiver.volume;
            if(volume<1) {
                for(size_t i=0;i+1<pending.data.size();i+=2) {
                    int16_t sample=int16_t(unsigned(pending.data[i])|(unsigned(pending.data[i+1])<<8));
                    int16_t out=int16_t(sample*volume);pending.data[i]=out&255;pending.data[i+1]=(uint16_t(out)>>8)&255;
                }
            }
            if(pending.data.empty()){have_pending=false;continue;}
        }
        if(!pending.video) audio_started=true;
        if(!pending.video && pts<audio_end) {
            size_t trim=size_t((audio_end-pts)*44100/1000000000)*4;
            if(trim>=pending.data.size()){++late_audio;have_pending=false;continue;}
            pending.data.erase(pending.data.begin(),pending.data.begin()+trim);
            pending.timestamp=origin+audio_end;pts=audio_end;
        }
        auto result=media.feed(pending.data.data(),pending.data.size(),pts,pending.video);
        if(result==FeedResult::Accepted) {
            if(pending.video)++video_count;else {++audio_count;audio_end=pts+int64_t(pending.data.size()/4)*1000000000/44100;}
            have_pending=false;stall=0;
        } else if(result==FeedResult::Retry) {
            if(!stall)stall=now;
            if(now-stall>3000000000LL){finish();receiver.show("Playback stopped. Connect again.");}
            SDL_Delay(5);
        } else {finish();receiver.show("Stream failure. Connect again.");}
    }
    receiver.stop();media.close();
    fprintf(stderr,"[app] stopped cleanly\n");
    return 0;
}
