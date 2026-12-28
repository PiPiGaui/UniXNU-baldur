// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "baldur-av1-deps.h"

// AVFoundation reads the original file through a private view. Only sdtp
// pages are dirtied. No network listener or remuxed output is involved.
@implementation BaldurAv1Source
- (void)dealloc { baldur_av1_unmap(&_map); }

- (AVPlayerItem *)itemAtPath:(const char *)path
{
    if (_map.data) return nil;
    const char *failure = baldur_av1_map(path, &_map);
    if (failure) { fprintf(stderr, "input: %s\n", failure); return nil; }
    printf("private_view=%zu tracks=%u samples=%zu corrected=%zu\n",
           _map.length, _map.tracks, _map.samples, _map.changed);
    NSString *name = [NSString stringWithFormat:@"baldur-av1://local/%@.mp4", NSUUID.UUID.UUIDString];
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL URLWithString:name] options:nil];
    [asset.resourceLoader setDelegate:self queue:dispatch_queue_create("baldur.av1", DISPATCH_QUEUE_SERIAL)];
    return [AVPlayerItem playerItemWithAsset:asset];
}

- (BOOL)resourceLoader:(AVAssetResourceLoader *)loader
        shouldWaitForLoadingOfRequestedResource:(AVAssetResourceLoadingRequest *)request
{
    (void)loader;
    AVAssetResourceLoadingContentInformationRequest *info = request.contentInformationRequest;
    if (info) {
        info.contentType = @"public.mpeg-4";
        info.contentLength = (int64_t)_map.length;
        info.byteRangeAccessSupported = YES;
        // Every byte can be served immediately from the local mapping.
        if (@available(macOS 13.0, *)) info.entireLengthAvailableOnDemand = YES;
    }
    AVAssetResourceLoadingDataRequest *data = request.dataRequest;
    if (data) {
        int64_t base = data.requestedOffset, pos = data.currentOffset;
        if (base < 0 || pos < base || (uint64_t)pos > _map.length || data.requestedLength < 0) {
            [request finishLoadingWithError:[NSError errorWithDomain:NSURLErrorDomain
                                                code:NSURLErrorCannotDecodeContentData userInfo:nil]];
            return YES;
        }
        size_t end = _map.length;
        if (!data.requestsAllDataToEndOfResource && (size_t)data.requestedLength < end - (size_t)base)
            end = (size_t)base + (size_t)data.requestedLength;
        while ((size_t)pos < end && !request.cancelled) {
            @autoreleasepool {
                size_t n = MIN(end - (size_t)pos, 512UL * 1024);
                [data respondWithData:[NSData dataWithBytes:_map.data + pos length:n]];
                pos += (int64_t)n;
            }
        }
    }
    if (!request.cancelled) [request finishLoading];
    return YES;
}
@end

#ifdef BALDUR_AV1_APP
#import <AVKit/AVKit.h>
#import <AppKit/AppKit.h>

@interface BaldurPlayer : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(nonatomic, strong) NSWindow *window;
@property(nonatomic, strong) AVPlayerView *view;
@property(nonatomic, strong) BaldurAv1Source *source;
@end

@implementation BaldurPlayer
- (BOOL)application:(NSApplication *)app openFile:(NSString *)path
{
    (void)app;
    BaldurAv1Source *source = [BaldurAv1Source new];
    AVPlayerItem *item = [source itemAtPath:path.fileSystemRepresentation];
    if (!item) {
        NSAlert *alert = [NSAlert new];
        alert.messageText = @"无法打开这部影片";
        alert.informativeText = @"请选择本地、未加密的非分片 AV1 MP4 文件。";
        [alert runModal];
        return NO;
    }
    if (!self.window) {
        NSRect screen = NSScreen.mainScreen.visibleFrame;
        CGFloat width = MIN(1120, MIN(screen.size.width, screen.size.height * 16 / 9) * 0.8);
        self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, width, width * 9 / 16)
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable |
                      NSWindowStyleMaskMiniaturizable backing:NSBackingStoreBuffered defer:NO];
        self.window.releasedWhenClosed = NO;
        self.window.delegate = self;
        self.window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
        self.view = [[AVPlayerView alloc] initWithFrame:self.window.contentView.bounds];
        self.view.controlsStyle = AVPlayerViewControlsStyleFloating;
        self.view.showsFullScreenToggleButton = YES;
        self.view.allowsPictureInPicturePlayback = YES;
        self.window.contentView = self.view;
        [self.window center];
    }
    [self.view.player pause];
    self.view.player = nil;
    self.source = source;
    self.view.player = [AVPlayer playerWithPlayerItem:item];
    self.window.title = path.lastPathComponent;
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [self.view.player play];
    return YES;
}

- (void)windowWillClose:(NSNotification *)notification
{
    (void)notification;
    [self.view.player pause];
    self.view.player = nil;
    self.source = nil;
}

- (void)chooseMovie:(id)sender
{
    (void)sender;
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.allowedFileTypes = @[@"mp4"];
    panel.allowsMultipleSelection = NO;
    if ([panel runModal] == NSModalResponseOK) [self application:NSApp openFile:panel.URL.path];
    if (!self.source) [NSApp terminate:nil];
}

- (void)applicationWillFinishLaunching:(NSNotification *)notification
{
    (void)notification;
    NSMenu *bar = [NSMenu new];
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Baldur AV1"];
    NSMenuItem *root = [bar addItemWithTitle:@"" action:NULL keyEquivalent:@""];
    root.submenu = menu;
    NSMenuItem *open = [menu addItemWithTitle:@"打开影片…" action:@selector(chooseMovie:) keyEquivalent:@"o"];
    open.target = self;
    [menu addItemWithTitle:@"关闭窗口" action:@selector(performClose:) keyEquivalent:@"w"];
    [menu addItem:NSMenuItem.separatorItem];
    [menu addItemWithTitle:@"退出 Baldur AV1" action:@selector(terminate:) keyEquivalent:@"q"];
    NSApp.mainMenu = bar;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification
{
    (void)notification;
    if (!self.source) [self chooseMovie:nil];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app
{
    (void)app;
    return YES;
}
@end

int main(void)
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        __attribute__((objc_precise_lifetime)) BaldurPlayer *delegate = [BaldurPlayer new];
        NSApp.delegate = delegate;
        [NSApp run];
        return 0;
    }
}
#endif
