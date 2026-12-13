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
@end

@implementation RQAudioOut {
    float *_l, *_r;
    int _cap;
    long _nbuf;
    float _peak;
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
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeAudio || !CMSampleBufferIsValid(sb)) return;
    CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
    const AudioStreamBasicDescription *asbd = fd ? CMAudioFormatDescriptionGetStreamBasicDescription(fd) : NULL;
    if (!asbd || asbd->mFormatID != kAudioFormatLinearPCM || !(asbd->mFormatFlags & kAudioFormatFlagIsFloat) ||
        asbd->mBitsPerChannel != 32)
        return;
    int frames = (int)CMSampleBufferGetNumSamples(sb);
    if (frames <= 0) return;
    /* en çok 2 kanal; tamponlar ayrı (non-interleaved) ya da iç içe olabilir */
    struct {
        AudioBufferList l;
        AudioBuffer extra[7];
    } abl;
    CMBlockBufferRef bb = NULL;
    OSStatus st = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sb, NULL, &abl.l, sizeof abl, NULL, NULL, kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &bb);
    if (st != noErr) return;
    int ch = (int)asbd->mChannelsPerFrame;
    int rate = (int)(asbd->mSampleRate + 0.5);
    if (_nbuf == 0)
        RQLog(@"ilk ses tamponu: %d Hz, %d kanal, %s, %d kare, %u tampon", rate, ch,
              (asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) ? "ayri" : "ic ice", frames,
              (unsigned)abl.l.mNumberBuffers);
    {
        const float *a = (const float *)abl.l.mBuffers[0].mData;
        int n0 = (int)(abl.l.mBuffers[0].mDataByteSize / sizeof(float));
        for (int i = 0; a && i < n0; i++) { float v = fabsf(a[i]); if (v > _peak) _peak = v; }
    }
    if (++_nbuf % 500 == 0) { /* ~10 sn'de bir */
        RQLog(@"ses: %ld tampon, son 10 sn tepe %.4f", _nbuf, _peak);
        _peak = 0;
    }
    [self ensure:frames];
    if (asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) {
        const float *a = (const float *)abl.l.mBuffers[0].mData;
        const float *b = abl.l.mNumberBuffers > 1 ? (const float *)abl.l.mBuffers[1].mData : a;
        int n0 = (int)(abl.l.mBuffers[0].mDataByteSize / sizeof(float));
        if (n0 < frames) frames = n0;
        if (a && b && frames > 0) self.cb(self.ud, a, b, frames, rate);
    } else {
        const float *p = (const float *)abl.l.mBuffers[0].mData;
        int n0 = ch > 0 ? (int)(abl.l.mBuffers[0].mDataByteSize / sizeof(float) / ch) : 0;
        if (n0 < frames) frames = n0;
        if (p && frames > 0) {
            for (int i = 0; i < frames; i++) {
                _l[i] = p[i * ch];
                _r[i] = ch > 1 ? p[i * ch + 1] : p[i * ch];
            }
            self.cb(self.ud, _l, _r, frames, rate);
        }
    }
    if (bb) CFRelease(bb);
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    RQLog(@"ses akisi durdu: %@", error);
    self.failed = YES;
}
@end

static SCStream *g_stream; /* en düşük sürüm macOS 13: ScreenCaptureKit sesi her zaman var */
static RQAudioOut *g_out;
static dispatch_queue_t g_q;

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
    }
}

/* akış hata verip durduysa 1 (ör. ekran değişti, izin geri alındı): yeniden açılmalı */
int mac_sck_failed(void) {
    return g_out ? g_out.failed : 0;
}

int mac_sck_start(RqAudioCb cb, void *ud) {
    {
        mac_sck_stop();
        static int asked;
        mac_screen_permission(!asked); /* yalnızca kayıt + ilk seferde izin penceresi */
        asked = 1;
        /* asıl sınama ScreenCaptureKit'in kendisi: Ventura'da ön kontrol izin verilmişken de YOK diyebiliyor */
        if (!g_q) g_q = dispatch_queue_create("rq.audio", DISPATCH_QUEUE_SERIAL);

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

        SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:content.displays[0] excludingWindows:@[]];
        SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
        cfg.capturesAudio = YES;
        cfg.excludesCurrentProcessAudio = YES;
        cfg.sampleRate = 48000;
        cfg.channelCount = 2;
        cfg.width = 2; /* görüntü kullanılmıyor: olabildiğince küçük ve seyrek */
        cfg.height = 2;
        cfg.minimumFrameInterval = CMTimeMake(1, 1);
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
        if (![s addStreamOutput:out type:SCStreamOutputTypeScreen sampleHandlerQueue:g_q error:&err2])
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
        return 1;
    }
}
