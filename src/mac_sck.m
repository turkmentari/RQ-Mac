/*
 * RetroQualizer - Mac: sistem sesini yakalama (ScreenCaptureKit, macOS 13+)
 *
 * macOS'ta başka uygulamaların sesini okumanın sürücüsüz tek yolu ScreenCaptureKit'tir.
 * Ekranın tamamı için bir "akış" açılır ama görüntü 2x2 piksel / saniyede 1 kareye
 * indirilir ve atılır; yalnızca ses (48 kHz, stereo, float) analizöre verilir.
 * RQ'nun kendi sesi yoktur, yine de excludesCurrentProcessAudio açık.
 * İzin: Sistem Ayarları > Gizlilik ve Güvenlik > Ekran Kaydı > RQ
 */
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>

/* tanı kaydı: ~/Library/Logs/RQ.log (her açılışta yeniden başlar) */
static void RQLog(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);
static void RQLog(NSString *fmt, ...) {
    static FILE *f;
    static int opened;
    va_list ap;
    va_start(ap, fmt);
    NSString *m = [[NSString alloc] initWithFormat:fmt arguments:ap];
    va_end(ap);
    NSLog(@"RQ: %@", m);
    @synchronized([NSProcessInfo processInfo]) {
        if (!opened) {
            opened = 1;
            NSString *p = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs/RQ.log"];
            f = fopen(p.fileSystemRepresentation, "w");
        }
        if (f) {
            NSString *t = [NSDateFormatter localizedStringFromDate:[NSDate date] dateStyle:NSDateFormatterNoStyle
                                                          timeStyle:NSDateFormatterMediumStyle];
            fprintf(f, "%s  %s\n", t.UTF8String, m.UTF8String);
            fflush(f);
        }
    }
}

void mac_log(const char *msg) { RQLog(@"%s", msg); }

typedef void (*RqAudioCb)(void *ud, const float *l, const float *r, int frames, int rate);

/* ---- arayüz dili: sistemin tercih ettiği ilk dil ---- */
const char *mac_ui_lang(void) {
    static char code[8];
    @autoreleasepool {
        NSArray<NSString *> *langs = [NSLocale preferredLanguages];
        NSString *l = langs.count ? langs[0] : @"en";
        strncpy(code, l.UTF8String ? l.UTF8String : "en", sizeof code - 1);
    }
    return code;
}

/* ---- ekran kaydı izni ---- */
int mac_screen_permission(int ask) {
    static int last = -1;
    int ok = CGPreflightScreenCaptureAccess() ? 1 : 0;
    if (ok != last || ask) RQLog(@"ekran kaydi izni: %s%s", ok ? "VAR" : "YOK", ask && !ok ? " (izin isteniyor)" : "");
    last = ok;
    if (ok) return 1;
    if (ask) CGRequestScreenCaptureAccess(); /* ilk seferde sistem izin penceresini açar */
    return 0;
}

@interface RQAudioOut : NSObject <SCStreamOutput, SCStreamDelegate>
@property(nonatomic) RqAudioCb cb;
@property(nonatomic) void *ud;
@property(atomic) BOOL failed;
@property(atomic) long nraw, nerr;
- (long)nbuf_;
@end

/* görüntü kareleri ayrı bir nesneye gider ve atılır (yalnızca sayılır) */
@interface RQScreenSink : NSObject <SCStreamOutput>
@property(atomic) long n;
@end
@implementation RQScreenSink
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type {
    self.n++;
}
@end

@implementation RQAudioOut {
    float *_l, *_r;
    int _cap;
    long _nbuf;
    float _peak;
    double _lat_sum, _lat_max, _gap_max, _last_t;
    long _lat_n;
}
- (long)nbuf_ {
    return _nbuf;
}
- (void)dealloc {
    free(_l);
    free(_r);
}
- (void)ensure:(int)n {
    if (n <= _cap) return;
    free(_l);
    free(_r);
    _l = (float *)malloc(sizeof(float) * n);
    _r = (float *)malloc(sizeof(float) * n);
    _cap = n;
}
/* tamponun i. örneğini float olarak oku (float32 / int16 / int32) */
static inline float rq_sample(const void *p, long i, int isfloat, int bits) {
    if (isfloat) return bits == 64 ? (float)((const double *)p)[i] : ((const float *)p)[i];
    if (bits == 16) return ((const int16_t *)p)[i] * (1.0f / 32768.0f);
    if (bits == 32) return ((const int32_t *)p)[i] * (1.0f / 2147483648.0f);
    return 0;
}
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeAudio) return;
    self.nraw++;
    if (!CMSampleBufferIsValid(sb)) { if (self.nraw <= 3) RQLog(@"ses tamponu gecersiz"); return; }
    CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
    const AudioStreamBasicDescription *asbd = fd ? CMAudioFormatDescriptionGetStreamBasicDescription(fd) : NULL;
    if (!asbd) { if (self.nraw <= 3) RQLog(@"ses tamponunda bicim yok"); return; }
    int frames = (int)CMSampleBufferGetNumSamples(sb);
    int ch = (int)asbd->mChannelsPerFrame, bits = (int)asbd->mBitsPerChannel;
    int isfloat = (asbd->mFormatFlags & kAudioFormatFlagIsFloat) != 0;
    int nonint = (asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
    int rate = (int)(asbd->mSampleRate + 0.5);
    if (self.nraw == 1)
        RQLog(@"ilk ses tamponu: %d Hz, %d kanal, %d bit, %s, %s, %d kare, bicim %u bayrak %u", rate, ch, bits,
              isfloat ? "float" : "tamsayi", nonint ? "ayri" : "ic ice", frames, (unsigned)asbd->mFormatID,
              (unsigned)asbd->mFormatFlags);
    if (asbd->mFormatID != kAudioFormatLinearPCM || frames <= 0 || ch <= 0 ||
        !(bits == 16 || bits == 32 || (isfloat && bits == 64)))
        return;
    size_t need = 0;
    OSStatus st = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(sb, &need, NULL, 0, NULL, NULL, 0, NULL);
    if (need == 0) need = sizeof(AudioBufferList) + 16 * sizeof(AudioBuffer);
    AudioBufferList *abl = (AudioBufferList *)malloc(need);
    CMBlockBufferRef bb = NULL;
    st = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sb, NULL, abl, need, NULL, NULL, kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &bb);
    if (st != noErr) {
        if (self.nerr++ < 3) RQLog(@"ses tamponu okunamadi: hata %d", (int)st);
        free(abl);
        return;
    }
    [self ensure:frames];
    int bps = bits / 8;
    if (nonint) {
        const void *pa = abl->mBuffers[0].mData;
        const void *pb = abl->mNumberBuffers > 1 ? abl->mBuffers[1].mData : pa;
        int n0 = (int)(abl->mBuffers[0].mDataByteSize / bps);
        if (n0 < frames) frames = n0;
        for (int i = 0; pa && pb && i < frames; i++) {
            _l[i] = rq_sample(pa, i, isfloat, bits);
            _r[i] = rq_sample(pb, i, isfloat, bits);
        }
        if (!pa || !pb) frames = 0;
    } else {
        const void *p = abl->mBuffers[0].mData;
        int n0 = (int)(abl->mBuffers[0].mDataByteSize / bps / ch);
        if (n0 < frames) frames = n0;
        for (int i = 0; p && i < frames; i++) {
            _l[i] = rq_sample(p, (long)i * ch, isfloat, bits);
            _r[i] = rq_sample(p, (long)i * ch + (ch > 1), isfloat, bits);
        }
        if (!p) frames = 0;
    }
    if (bb) CFRelease(bb);
    free(abl);
    if (frames <= 0) return;
    { /* gecikme ölçümü: tamponun son örneğinin zamanı ile şimdiki zaman arası */
        CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
        CMTime now = CMClockGetTime(CMClockGetHostTimeClock());
        double t = CMTimeGetSeconds(now);
        if (CMTIME_IS_VALID(pts)) {
            double lat = (t - CMTimeGetSeconds(pts)) * 1000.0 - frames * 1000.0 / (rate > 0 ? rate : 48000);
            if (lat > -1000 && lat < 5000) {
                _lat_sum += lat;
                _lat_n++;
                if (lat > _lat_max) _lat_max = lat;
            }
        }
        if (_last_t > 0 && (t - _last_t) * 1000.0 > _gap_max) _gap_max = (t - _last_t) * 1000.0;
        _last_t = t;
    }
    for (int i = 0; i < frames; i++) { float v = fabsf(_l[i]); if (v > _peak) _peak = v; }
    self.cb(self.ud, _l, _r, frames, rate);
    if (++_nbuf % 250 == 1) { /* ~5 sn'de bir */
        RQLog(@"ses: %ld tampon (%d kare), tepe %.4f, gecikme ort %.0f ms / en cok %.0f ms, tampon arasi en cok %.0f ms",
              _nbuf, frames, _peak, _lat_n ? _lat_sum / _lat_n : -1.0, _lat_max, _gap_max);
        _peak = 0;
        _lat_sum = _lat_max = _gap_max = 0;
        _lat_n = 0;
    }
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    RQLog(@"ses akisi durdu: %@", error);
    self.failed = YES;
}
@end

static SCStream *g_stream; /* en düşük sürüm macOS 13: ScreenCaptureKit sesi her zaman var */
static RQAudioOut *g_out;
static RQScreenSink *g_sink;
static dispatch_queue_t g_q, g_vq;

void mac_sck_stop(void) {
    {
        if (!g_stream) return;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [g_stream stopCaptureWithCompletionHandler:^(NSError *e) {
          (void)e;
          dispatch_semaphore_signal(sem);
        }];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        g_stream = nil;
        g_out = nil;
        g_sink = nil;
    }
}

/* akış hata verip durduysa 1 (ör. ekran değişti, izin geri alındı): yeniden açılmalı */
int mac_sck_failed(void) {
    return g_out ? g_out.failed : 0;
}

/* ölçüm: RQ_FAKE_AUDIO=1 ise gerçek yakalama yerine 48 kHz'de, 20 ms'de bir, genliği değişen
   altı tonluk deneme sesi (bulutta eski/yeni sürüm CPU karşılaştırması aynı sesle yapılsın diye) */
#include <pthread.h>
#include <unistd.h>
static RqAudioCb g_fcb;
static void *g_fud;
static void *rq_fake_th(void *a) {
    (void)a;
    static float L[960], R[960];
    double ph[6] = {0}, t = 0;
    const double f[6] = {60, 250, 1000, 3000, 8000, 14000};
    for (;;) {
        for (int i = 0; i < 960; i++) {
            double v = 0;
            t += 1.0 / 48000;
            for (int k = 0; k < 6; k++) {
                ph[k] += 2 * M_PI * f[k] / 48000;
                double env = 0.5 + 0.5 * sin(2 * M_PI * t * (0.7 + 0.53 * k) + k);
                v += 0.12 * env * env * sin(ph[k]);
            }
            L[i] = (float)v;
            R[i] = (float)(v * 0.6);
        }
        g_fcb(g_fud, L, R, 960, 48000);
        usleep(20000);
    }
    return NULL;
}

int mac_sck_start(RqAudioCb cb, void *ud) {
    if (getenv("RQ_FAKE_AUDIO")) {
        static int started;
        if (!started) {
            started = 1;
            g_fcb = cb;
            g_fud = ud;
            pthread_t th;
            pthread_create(&th, NULL, rq_fake_th, NULL);
            RQLog(@"deneme sesi (RQ_FAKE_AUDIO)");
        }
        return 1;
    }
    {
        mac_sck_stop();
        static int asked;
        mac_screen_permission(!asked); /* yalnızca kayıt + ilk seferde izin penceresi */
        asked = 1;
        /* asıl sınama ScreenCaptureKit'in kendisi: Ventura'da ön kontrol izin verilmişken de YOK diyebiliyor */
        if (!g_q) g_q = dispatch_queue_create("rq.audio", DISPATCH_QUEUE_SERIAL);
        if (!g_vq) g_vq = dispatch_queue_create("rq.video", DISPATCH_QUEUE_SERIAL);

        __block SCShareableContent *content = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [SCShareableContent getShareableContentExcludingDesktopWindows:YES
                                                   onScreenWindowsOnly:YES
                                                     completionHandler:^(SCShareableContent *c, NSError *e) {
                                                       if (e) RQLog(@"SCShareableContent: %@", e);
                                                       content = c;
                                                       dispatch_semaphore_signal(sem);
                                                     }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0) {
            RQLog(@"SCShareableContent zaman asimi");
            return 0;
        }
        RQLog(@"ekranlar: %lu", (unsigned long)content.displays.count);
        if (!content || content.displays.count == 0) return 0;

        /* uygulama tabanlı süzgeç: ses, uygulama listesine göre toplanır (pencere tabanlı süzgeçte
           Ventura'da ses gelmeyebiliyor). Hiçbir uygulama dışlanmaz = tüm sistem sesi */
        SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:content.displays[0]
                                                     excludingApplications:@[]
                                                          exceptingWindows:@[]];
        RQLog(@"uygulamalar: %lu", (unsigned long)content.applications.count);
        SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
        cfg.capturesAudio = YES;
        cfg.excludesCurrentProcessAudio = YES;
        cfg.sampleRate = 48000;
        cfg.channelCount = 2;
        cfg.width = 2; /* görüntü kullanılmıyor: olabildiğince küçük ve seyrek */
        cfg.height = 2;
        cfg.minimumFrameInterval = CMTimeMake(1, 30); /* seyrek görüntü sesi de bekletebiliyor */
        cfg.queueDepth = 3;
        cfg.showsCursor = NO;

        RQAudioOut *out = [[RQAudioOut alloc] init];
        out.cb = cb;
        out.ud = ud;
        SCStream *s = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:out];
        NSError *err = nil;
        if (![s addStreamOutput:out type:SCStreamOutputTypeAudio sampleHandlerQueue:g_q error:&err]) {
            RQLog(@"addStreamOutput(audio): %@", err);
            return 0;
        }
        /* görüntü çıkışı da eklenir (yoksa macOS her karede uyarı yazar); kareler atılır */
        /* hata işaretçisi NULL verilmemeli: macOS 13 hata olunca NULL'a yazıp çöküyor */
        NSError *err2 = nil;
        RQScreenSink *sink = [[RQScreenSink alloc] init];
        if (![s addStreamOutput:sink type:SCStreamOutputTypeScreen sampleHandlerQueue:g_vq error:&err2])
            RQLog(@"addStreamOutput(screen): %@", err2);

        __block BOOL ok = NO;
        dispatch_semaphore_t sem2 = dispatch_semaphore_create(0);
        [s startCaptureWithCompletionHandler:^(NSError *e) {
          if (e) RQLog(@"startCapture: %@", e);
          ok = e == nil;
          dispatch_semaphore_signal(sem2);
        }];
        if (dispatch_semaphore_wait(sem2, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0 || !ok) {
            RQLog(@"ses akisi baslatilamadi%s", ok ? "" : " (zaman asimi ya da hata)");
            return 0;
        }
        RQLog(@"ses akisi basladi");
        g_stream = s;
        g_out = out;
        g_sink = sink;
        /* 5 sn sonra durum: ses tamponu geliyor mu? */
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
          if (g_out == out)
              RQLog(@"5 sn: ses tamponu %ld (kabul %ld), goruntu karesi %ld", out.nraw, out.nbuf_, sink.n);
        });
        return 1;
    }
}

/* ======================================================================
 * Sistem sesi (varsayılan çıkış aygıtı): ses düzeyi ve sessiz.
 * Aygıtın ses ayarı yoksa (bazı ses kartları) 0 döner.
 * ====================================================================== */
#import <CoreAudio/CoreAudio.h>
#import <AudioToolbox/AudioToolbox.h>

static AudioObjectID rq_out_dev(void) {
    AudioObjectID dev = kAudioObjectUnknown;
    UInt32 sz = sizeof dev;
    AudioObjectPropertyAddress a = {kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, &dev) != noErr) return kAudioObjectUnknown;
    return dev;
}

/* lvl 0..1, mute 0/1; dönüş: 1 = okundu */
int mac_vol_get(float *lvl, int *mute) {
    AudioObjectID dev = rq_out_dev();
    if (dev == kAudioObjectUnknown) return 0;
    Float32 v = 0;
    UInt32 sz = sizeof v;
    AudioObjectPropertyAddress a = {kAudioHardwareServiceDeviceProperty_VirtualMainVolume, kAudioDevicePropertyScopeOutput,
                                    kAudioObjectPropertyElementMain};
    int ok = 0;
    if (AudioObjectHasProperty(dev, &a) && AudioObjectGetPropertyData(dev, &a, 0, NULL, &sz, &v) == noErr) ok = 1;
    if (!ok) { /* sanal ana ses yok: ana kanal ya da 1. kanal */
        a.mSelector = kAudioDevicePropertyVolumeScalar;
        for (UInt32 el = 0; el <= 2 && !ok; el++) {
            a.mElement = el;
            sz = sizeof v;
            if (AudioObjectHasProperty(dev, &a) && AudioObjectGetPropertyData(dev, &a, 0, NULL, &sz, &v) == noErr) ok = 1;
        }
    }
    if (!ok) return 0;
    UInt32 m = 0;
    sz = sizeof m;
    AudioObjectPropertyAddress am = {kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
    if (!(AudioObjectHasProperty(dev, &am) && AudioObjectGetPropertyData(dev, &am, 0, NULL, &sz, &m) == noErr)) m = 0;
    *lvl = v < 0 ? 0 : v > 1 ? 1 : v;
    *mute = m != 0;
    return 1;
}

/* lvl < 0: düzeyi değiştirme; mute < 0: sessizi değiştirme */
int mac_vol_set(float lvl, int mute) {
    AudioObjectID dev = rq_out_dev();
    if (dev == kAudioObjectUnknown) return 0;
    int ok = 0;
    if (lvl >= 0) {
        Float32 v = lvl > 1 ? 1 : lvl;
        AudioObjectPropertyAddress a = {kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
                                        kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
        Boolean st = false;
        if (AudioObjectHasProperty(dev, &a) && AudioObjectIsPropertySettable(dev, &a, &st) == noErr && st &&
            AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof v, &v) == noErr)
            ok = 1;
        if (!ok) {
            a.mSelector = kAudioDevicePropertyVolumeScalar;
            for (UInt32 el = 0; el <= 2; el++) {
                a.mElement = el;
                st = false;
                if (AudioObjectHasProperty(dev, &a) && AudioObjectIsPropertySettable(dev, &a, &st) == noErr && st &&
                    AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof v, &v) == noErr)
                    ok = 1;
            }
        }
    }
    if (mute >= 0) {
        UInt32 m = mute ? 1 : 0;
        AudioObjectPropertyAddress am = {kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput,
                                         kAudioObjectPropertyElementMain};
        Boolean st = false;
        if (AudioObjectHasProperty(dev, &am) && AudioObjectIsPropertySettable(dev, &am, &st) == noErr && st &&
            AudioObjectSetPropertyData(dev, &am, 0, NULL, sizeof m, &m) == noErr)
            ok = 1;
    }
    return ok;
}
