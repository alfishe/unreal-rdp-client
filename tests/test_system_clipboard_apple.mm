// SPDX-License-Identifier: GPL-3.0-or-later
// The macOS clipboard bridge on a private pasteboard (never the general
// one, which is the user's): reading what other applications put there,
// and the server's clipboard as promises fetched when something reads them.
#include "app/system_clipboard.h"

#import <AppKit/AppKit.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <thread>

#include "check.h"

using namespace urdpc;

// another application's promise that answers only when released
@interface SlowOwner : NSObject <NSPasteboardItemDataProvider>
@property(atomic) BOOL inside;
@property(atomic) BOOL released;
@end

@implementation SlowOwner
- (void)pasteboard:(NSPasteboard*)pasteboard item:(NSPasteboardItem*)item provideDataForType:(NSPasteboardType)type
{
    self.inside = YES;
    while (!self.released)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    [item setString:@"late" forType:type];
}
- (void)pasteboardFinishedWithDataProvider:(NSPasteboard*)pasteboard
{
}
@end

namespace {

NSString* const kName = [NSString stringWithFormat:@"org.unreal-rdp.urdpc.test.%d", getpid()];

struct FakeProvider : ClipProvider
{
    int fetches = 0;
    int file_fetches = 0;
    std::vector<std::string> paths;
    Bytes png;
    std::optional<ClipData> fetch(ClipKind kind) override
    {
        fetches++;
        ClipData d;
        d.kind = kind;
        switch (kind) {
        case ClipKind::Text:
            d.text = "server text: \xc3\xa9\xe2\x9c\x93";
            break;
        case ClipKind::Html:
            d.text = "<b>bold</b>";
            break;
        case ClipKind::Rtf: {
            const std::string r = "{\\rtf1 x}";
            d.bytes.assign(r.begin(), r.end());
            break;
        }
        case ClipKind::Image:
            d.bytes = png;
            break;
        case ClipKind::Files:
            return std::nullopt;
        }
        return d;
    }
    std::optional<std::vector<std::string>> fetch_files() override
    {
        file_fetches++;
        if (paths.empty())
            return std::nullopt;
        return paths;
    }
};

ClipImage test_image()
{
    ClipImage img;
    img.width = 7;
    img.height = 5;
    for (uint32_t y = 0; y < img.height; y++)
        for (uint32_t x = 0; x < img.width; x++) {
            img.rgba.push_back(static_cast<uint8_t>(x * 30));
            img.rgba.push_back(static_cast<uint8_t>(y * 40));
            img.rgba.push_back(static_cast<uint8_t>(x ^ y));
            img.rgba.push_back(255);
        }
    return img;
}

bool has(const std::vector<ClipKind>& v, ClipKind k) { return std::find(v.begin(), v.end(), k) != v.end(); }

void test_reading(NSPasteboard* pb, LocalClipboard& c)
{
    // text (the count changes with the owner: applications empty the
    // pasteboard before they write to it)
    const uint64_t before = c.change_count();
    [pb clearContents];
    [pb setString:@"plain é" forType:NSPasteboardTypeString];
    CHECK(c.change_count() != before);
    CHECK(c.kinds() == std::vector<ClipKind>{ClipKind::Text});
    auto t = c.read(ClipKind::Text);
    CHECK(t && t->text == "plain \xc3\xa9");
    CHECK(!c.read(ClipKind::Html));
    // HTML with its text, RTF
    [pb clearContents];
    [pb setString:@"<i>x</i>" forType:NSPasteboardTypeHTML];
    [pb setString:@"x" forType:NSPasteboardTypeString];
    [pb setData:[@"{\\rtf1 y}" dataUsingEncoding:NSUTF8StringEncoding] forType:NSPasteboardTypeRTF];
    const auto k = c.kinds();
    CHECK(has(k, ClipKind::Html) && has(k, ClipKind::Text) && has(k, ClipKind::Rtf) && !has(k, ClipKind::Image));
    auto h = c.read(ClipKind::Html);
    CHECK(h && h->text == "<i>x</i>");
    auto r = c.read(ClipKind::Rtf);
    CHECK(r && std::string(r->bytes.begin(), r->bytes.end()) == "{\\rtf1 y}");
    // a PNG: as it is
    const Bytes png = clip_png_encode(test_image());
    [pb clearContents];
    [pb setData:[NSData dataWithBytes:png.data() length:png.size()] forType:NSPasteboardTypePNG];
    CHECK(c.kinds() == std::vector<ClipKind>{ClipKind::Image});
    auto i = c.read(ClipKind::Image);
    CHECK(i && i->bytes == png);
    // TIFF only (what many applications put): made a PNG, the same pixels
    NSBitmapImageRep* rep = [NSBitmapImageRep imageRepWithData:[NSData dataWithBytes:png.data() length:png.size()]];
    [pb clearContents];
    [pb setData:[rep TIFFRepresentation] forType:NSPasteboardTypeTIFF];
    CHECK(c.kinds() == std::vector<ClipKind>{ClipKind::Image});
    i = c.read(ClipKind::Image);
    CHECK(i.has_value());
    if (i) {
        const auto img = clip_image_file_decode(i->bytes.data(), i->bytes.size());
        CHECK(img && img->width == 7 && img->height == 5 && img->rgba == test_image().rgba);
    }
    // files (with an icon, as the Finder puts): files, not an image
    char tmpl[] = "test_system_clipboard.XXXXXX";
    CHECK(mkdtemp(tmpl) != nullptr);
    char* real = realpath(tmpl, nullptr);
    const std::string dir = real;
    free(real);
    std::ofstream(dir + "/a b.txt") << "x";
    std::ofstream(dir + "/\xd0\xb6.txt") << "y";
    [pb clearContents];
    NSURL* u1 = [NSURL fileURLWithPath:[NSString stringWithUTF8String:(dir + "/a b.txt").c_str()]];
    NSURL* u2 = [NSURL fileURLWithPath:[NSString stringWithUTF8String:(dir + "/\xd0\xb6.txt").c_str()]];
    NSPasteboardItem* icon = [[NSPasteboardItem alloc] init];
    [icon setData:[rep TIFFRepresentation] forType:NSPasteboardTypeTIFF];
    [pb writeObjects:@[ u1, u2, icon ]];
    const auto fk = c.kinds();
    CHECK(has(fk, ClipKind::Files) && !has(fk, ClipKind::Image));
    const auto paths = c.file_paths();
    CHECK(paths.size() == 2 && paths[0] == dir + "/a b.txt" && paths[1] == dir + "/\xd0\xb6.txt");
    // a web URL is no file
    [pb clearContents];
    [pb writeObjects:@[ [NSURL URLWithString:@"https://example.com/x"] ]];
    CHECK(!has(c.kinds(), ClipKind::Files));
    CHECK(c.file_paths().empty());
    // empty
    [pb clearContents];
    CHECK(c.kinds().empty());
    CHECK(!c.read(ClipKind::Text) && !c.read(ClipKind::Image) && !c.read(ClipKind::Rtf));
    unlink((dir + "/a b.txt").c_str());
    unlink((dir + "/\xd0\xb6.txt").c_str());
    rmdir(dir.c_str());
}

void test_offer(NSPasteboard* pb, LocalClipboard& c)
{
    FakeProvider p;
    p.png = clip_png_encode(test_image());
    const uint64_t n = c.offer({ClipKind::Text, ClipKind::Html, ClipKind::Rtf, ClipKind::Image}, 0, &p);
    CHECK_EQ(n, static_cast<uint64_t>([pb changeCount]));
    CHECK_EQ(p.fetches, 0);  // nothing until something reads
    NSArray* types = [pb types];
    CHECK([types containsObject:NSPasteboardTypeString] && [types containsObject:NSPasteboardTypePNG] &&
          [types containsObject:NSPasteboardTypeTIFF] && [types containsObject:NSPasteboardTypeHTML]);
    CHECK([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"server text: é✓"]);
    CHECK([[pb stringForType:NSPasteboardTypeHTML] isEqualToString:@"<b>bold</b>"]);
    NSData* rtf = [pb dataForType:NSPasteboardTypeRTF];
    CHECK(rtf && rtf.length == 9);
    NSData* png = [pb dataForType:NSPasteboardTypePNG];
    CHECK(png && png.length == p.png.size());
    NSData* tiff = [pb dataForType:NSPasteboardTypeTIFF];
    CHECK(tiff && [NSBitmapImageRep imageRepWithData:tiff].pixelsWide == 7);
    CHECK(p.fetches >= 5);
    // files: one item per entry, fetched once for all
    FakeProvider f;
    f.paths = {"/tmp/one", "/tmp/two dir"};
    c.offer({ClipKind::Files, ClipKind::Text}, 2, &f);
    CHECK_EQ([[pb pasteboardItems] count], 2u);
    NSArray* urls = [pb readObjectsForClasses:@[ [NSURL class] ]
                                      options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
    CHECK_EQ(urls.count, 2u);
    if (urls.count == 2) {
        CHECK([[urls[0] path] isEqualToString:@"/tmp/one"]);
        CHECK([[urls[1] path] isEqualToString:@"/tmp/two dir"]);
    }
    CHECK_EQ(f.file_fetches, 1);
    // the files cannot be had: not asked again for each item at once
    FakeProvider none;
    c.offer({ClipKind::Files}, 3, &none);
    urls = [pb readObjectsForClasses:@[ [NSURL class] ] options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
    CHECK_EQ(urls.count, 0u);
    CHECK_EQ(none.file_fetches, 1);
    // replaced: the old provider is not asked any more
    FakeProvider old;
    c.offer({ClipKind::Text}, 0, &old);
    c.clear();
    CHECK([pb stringForType:NSPasteboardTypeString] == nil);
    CHECK_EQ(old.fetches, 0);
    CHECK(c.kinds().empty());
}

}  // namespace

// NSPasteboard is not thread-safe (one object per name): a read on
// ClipSync's reader thread ran while the main thread asked for the change
// count and crashed in -[NSPasteboard _updateTypeCacheIfNeeded]. A read
// waiting for a slow owner must keep the main thread's offer() out, and
// change_count() must not wait for it.
void test_reader_excludes_main(NSPasteboard* pb, LocalClipboard& c)
{
    using clk = std::chrono::steady_clock;
    const auto spin_until = [](const std::function<bool()>& f, int ms) {
        const auto end = clk::now() + std::chrono::milliseconds(ms);
        while (!f() && clk::now() < end)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, true);
        return f();
    };
    SlowOwner* owner = [[SlowOwner alloc] init];
    NSPasteboardItem* item = [[NSPasteboardItem alloc] init];
    [item setDataProvider:owner forTypes:@[ NSPasteboardTypeString ]];
    [pb clearContents];
    [pb writeObjects:@[ item ]];
    const uint64_t count = c.change_count();

    std::optional<ClipData> got;
    std::atomic<bool> read_done{false};
    std::thread reader([&] {
        @autoreleasepool {
            got = c.read(ClipKind::Text);
        }
        read_done = true;
    });
    CHECK(spin_until([&] { return owner.inside == YES; }, 5000));

    // the main thread's poll goes on
    const auto t0 = clk::now();
    CHECK(c.change_count() == count);
    CHECK(clk::now() - t0 < std::chrono::milliseconds(200));

    FakeProvider p;
    std::atomic<bool> offered{false};
    std::thread writer([&] {
        @autoreleasepool {
            c.offer({ClipKind::Text}, 0, &p);
        }
        offered = true;
    });
    spin_until([&] { return offered.load(); }, 300);
    CHECK(!offered);  // not while the read is in the pasteboard
    owner.released = YES;
    CHECK(spin_until([&] { return read_done && offered; }, 5000));
    reader.join();
    writer.join();
    CHECK(got && got->text == "late");
    CHECK(c.change_count() != count);

    // a read asked before our offer does not read our own promises
    CHECK(!c.read(ClipKind::Text));
    CHECK(p.fetches == 0);
    c.clear();
}

int main()
{
    @autoreleasepool {
        auto c = make_system_clipboard(std::string([kName UTF8String]));
        NSPasteboard* pb = [NSPasteboard pasteboardWithName:kName];
        CHECK(c != nullptr);
        if (c) {
            test_reading(pb, *c);
            test_offer(pb, *c);
            test_reader_excludes_main(pb, *c);
        }
        [pb releaseGlobally];
    }
    return test::result();
}
