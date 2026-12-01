// SPDX-License-Identifier: GPL-3.0-or-later
// The system clipboard on macOS: NSPasteboard. Main thread.
//
// The server's clipboard is put there as promises (NSPasteboardItem with a
// data provider): nothing crosses the network until something pastes, and
// then the provider asks ClipSync, which waits for the server (bounded).
// Files are one item per top-level entry, each with its file URL; the first
// one asked for downloads them all.
#include "app/system_clipboard.h"

#import <AppKit/AppKit.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <vector>

namespace urdpc {
namespace {

// what the items of one offer share; the provider goes when the offer is
// replaced (the pasteboard may keep the items a while)
struct Offer
{
    ClipProvider* provider = nullptr;
    std::optional<std::vector<std::string>> files;
    std::chrono::steady_clock::time_point files_failed{};
    bool files_failed_once = false;
};

NSString* ns_string(const std::string& s)
{
    return [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding];
}

std::string std_string(NSString* s)
{
    if (!s)
        return {};
    const char* c = [s UTF8String];
    return c ? std::string(c) : std::string();
}

Bytes bytes_of(NSData* d)
{
    if (!d)
        return {};
    const auto* p = static_cast<const uint8_t*>(d.bytes);
    return Bytes(p, p + d.length);
}

NSArray<NSPasteboardType>* types_of(ClipKind k)
{
    switch (k) {
    case ClipKind::Text:
        return @[ NSPasteboardTypeString ];
    case ClipKind::Html:
        return @[ NSPasteboardTypeHTML ];
    case ClipKind::Rtf:
        return @[ NSPasteboardTypeRTF ];
    case ClipKind::Image:
        return @[ NSPasteboardTypePNG, NSPasteboardTypeTIFF ];
    case ClipKind::Files:
        return @[ NSPasteboardTypeFileURL ];
    }
    return @[];
}

}  // namespace
}  // namespace urdpc

using urdpc::ClipData;
using urdpc::ClipKind;

@interface URDPCClipItem : NSObject <NSPasteboardItemDataProvider>
- (instancetype)initWithOffer:(std::shared_ptr<urdpc::Offer>)offer index:(size_t)index;
@end

@implementation URDPCClipItem {
    std::shared_ptr<urdpc::Offer> _offer;
    size_t _index;
}

- (instancetype)initWithOffer:(std::shared_ptr<urdpc::Offer>)offer index:(size_t)index
{
    if ((self = [super init])) {
        _offer = std::move(offer);
        _index = index;
    }
    return self;
}

- (void)provideFiles:(NSPasteboardItem*)item type:(NSPasteboardType)type
{
    urdpc::Offer& o = *_offer;
    if (!o.files) {
        // one paste asks every item: a failure is not tried again at once
        if (o.files_failed_once && std::chrono::steady_clock::now() - o.files_failed < std::chrono::seconds(5))
            return;
        o.files = o.provider->fetch_files();
        if (!o.files) {
            o.files_failed_once = true;
            o.files_failed = std::chrono::steady_clock::now();
            return;
        }
    }
    if (_index >= o.files->size())
        return;
    NSURL* url = [NSURL fileURLWithPath:urdpc::ns_string((*o.files)[_index])];
    if (url)
        [item setString:url.absoluteString forType:type];
}

- (void)pasteboard:(NSPasteboard*)pasteboard item:(NSPasteboardItem*)item provideDataForType:(NSPasteboardType)type
{
    if (!_offer->provider)
        return;  // replaced, or the connection is gone
    if ([type isEqualToString:NSPasteboardTypeFileURL]) {
        [self provideFiles:item type:type];
        return;
    }
    ClipKind kind;
    if ([type isEqualToString:NSPasteboardTypeString])
        kind = ClipKind::Text;
    else if ([type isEqualToString:NSPasteboardTypeHTML])
        kind = ClipKind::Html;
    else if ([type isEqualToString:NSPasteboardTypeRTF])
        kind = ClipKind::Rtf;
    else if ([type isEqualToString:NSPasteboardTypePNG] || [type isEqualToString:NSPasteboardTypeTIFF])
        kind = ClipKind::Image;
    else
        return;
    const std::optional<ClipData> d = _offer->provider->fetch(kind);
    if (!d)
        return;
    switch (kind) {
    case ClipKind::Text:
    case ClipKind::Html:
        if (NSString* s = urdpc::ns_string(d->text))
            [item setString:s forType:type];
        break;
    case ClipKind::Rtf:
        [item setData:[NSData dataWithBytes:d->bytes.data() length:d->bytes.size()] forType:type];
        break;
    case ClipKind::Image: {
        NSData* png = [NSData dataWithBytes:d->bytes.data() length:d->bytes.size()];
        if ([type isEqualToString:NSPasteboardTypePNG]) {
            [item setData:png forType:type];
        } else if (NSBitmapImageRep* rep = [NSBitmapImageRep imageRepWithData:png]) {
            if (NSData* tiff = [rep TIFFRepresentation])
                [item setData:tiff forType:type];
        }
        break;
    }
    case ClipKind::Files:
        break;
    }
}

- (void)pasteboardFinishedWithDataProvider:(NSPasteboard*)pasteboard
{
}
@end

namespace urdpc {
namespace {

class AppleClipboard : public LocalClipboard
{
public:
    explicit AppleClipboard(const std::string& name)
    {
        pb_ = name.empty() ? [NSPasteboard generalPasteboard] : [NSPasteboard pasteboardWithName:ns_string(name)];
    }
    ~AppleClipboard() override
    {
        if (offer_)
            offer_->provider = nullptr;
    }

    uint64_t change_count() override { return static_cast<uint64_t>([pb_ changeCount]); }

    std::vector<ClipKind> kinds() override
    {
        @autoreleasepool {
            std::vector<ClipKind> k;
            NSArray<NSPasteboardType>* types = [pb_ types];
            const bool files = has_files();
            if (files)
                k.push_back(ClipKind::Files);
            // a file's icon is no image of what was copied
            if (!files && ([types containsObject:NSPasteboardTypePNG] || [types containsObject:NSPasteboardTypeTIFF]))
                k.push_back(ClipKind::Image);
            if ([types containsObject:NSPasteboardTypeHTML])
                k.push_back(ClipKind::Html);
            if ([types containsObject:NSPasteboardTypeRTF])
                k.push_back(ClipKind::Rtf);
            if ([types containsObject:NSPasteboardTypeString])
                k.push_back(ClipKind::Text);
            return k;
        }
    }

    std::optional<ClipData> read(ClipKind kind) override
    {
        @autoreleasepool {
            ClipData d;
            d.kind = kind;
            switch (kind) {
            case ClipKind::Text:
            case ClipKind::Html: {
                NSString* s = [pb_ stringForType:kind == ClipKind::Text ? NSPasteboardTypeString : NSPasteboardTypeHTML];
                if (!s)
                    return std::nullopt;
                d.text = std_string(s);
                if (d.text.size() > kMaxClipBytes)
                    return std::nullopt;
                return d;
            }
            case ClipKind::Rtf: {
                NSData* r = [pb_ dataForType:NSPasteboardTypeRTF];
                if (!r || r.length > kMaxClipBytes)
                    return std::nullopt;
                d.bytes = bytes_of(r);
                return d;
            }
            case ClipKind::Image: {
                NSData* png = [pb_ dataForType:NSPasteboardTypePNG];
                if (!png) {
                    NSData* tiff = [pb_ dataForType:NSPasteboardTypeTIFF];
                    if (!tiff || tiff.length > kMaxClipBytes)
                        return std::nullopt;
                    NSBitmapImageRep* rep = [NSBitmapImageRep imageRepWithData:tiff];
                    if (!rep)
                        return std::nullopt;
                    png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                }
                if (!png || png.length == 0 || png.length > kMaxClipBytes)
                    return std::nullopt;
                d.bytes = bytes_of(png);
                return d;
            }
            case ClipKind::Files:
                return std::nullopt;
            }
            return std::nullopt;
        }
    }

    std::vector<std::string> file_paths() override
    {
        @autoreleasepool {
            std::vector<std::string> out;
            NSArray* urls = [pb_ readObjectsForClasses:@[ [NSURL class] ] options:file_options()];
            for (NSURL* u in urls) {
                if (!u.isFileURL)
                    continue;
                const char* p = u.fileSystemRepresentation;
                if (p && *p)
                    out.emplace_back(p);
            }
            return out;
        }
    }

    uint64_t offer(const std::vector<ClipKind>& kinds, size_t file_items, ClipProvider* provider) override
    {
        @autoreleasepool {
            if (offer_)
                offer_->provider = nullptr;
            offer_ = std::make_shared<Offer>();
            offer_->provider = provider;
            NSMutableArray<NSPasteboardType>* first = [NSMutableArray array];
            bool files = false;
            for (ClipKind k : kinds) {
                if (k == ClipKind::Files)
                    files = true;
                else
                    [first addObjectsFromArray:types_of(k)];
            }
            const size_t n = files ? std::max<size_t>(file_items, 1) : 1;
            NSMutableArray<NSPasteboardItem*>* items = [NSMutableArray array];
            NSMutableArray* providers = [NSMutableArray array];
            for (size_t i = 0; i < n; i++) {
                NSMutableArray<NSPasteboardType>* types = [NSMutableArray array];
                if (i == 0)
                    [types addObjectsFromArray:first];
                if (files)
                    [types addObject:NSPasteboardTypeFileURL];
                if (types.count == 0)
                    continue;
                URDPCClipItem* p = [[URDPCClipItem alloc] initWithOffer:offer_ index:i];
                NSPasteboardItem* item = [[NSPasteboardItem alloc] init];
                [item setDataProvider:p forTypes:types];
                [items addObject:item];
                [providers addObject:p];
            }
            providers_ = providers;
            [pb_ clearContents];
            if (items.count)
                [pb_ writeObjects:items];
            return change_count();
        }
    }

    uint64_t clear() override
    {
        if (offer_)
            offer_->provider = nullptr;
        offer_.reset();
        providers_ = nil;
        [pb_ clearContents];
        return change_count();
    }

private:
    static NSDictionary* file_options() { return @{NSPasteboardURLReadingFileURLsOnlyKey : @YES}; }
    bool has_files() { return [pb_ canReadObjectForClasses:@[ [NSURL class] ] options:file_options()]; }

    NSPasteboard* pb_ = nil;
    std::shared_ptr<Offer> offer_;
    NSArray* providers_ = nil;  // the items' providers, kept alive
};

}  // namespace

std::unique_ptr<LocalClipboard> make_system_clipboard(const std::string& name)
{
    return std::make_unique<AppleClipboard>(name);
}

}  // namespace urdpc
