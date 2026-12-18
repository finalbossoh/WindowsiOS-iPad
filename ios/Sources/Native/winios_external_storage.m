/* SPDX-License-Identifier: GPL-2.0-or-later */
#import "winios_external_storage.h"
#include "share.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static NSString *const kFolderBookmark = @"winios.external.folder";
static NSString *const kFolderName = @"winios.external.name";
static NSString *const kDiskEnabled = @"winios.external.diskEnabled";

static NSURL *imageURL(NSURL *folder) {
    return [folder URLByAppendingPathComponent:[NSString stringWithUTF8String:HV_SHARE_EXTERNAL_IMAGE] isDirectory:NO];
}

static uint64_t imageSize(NSURL *url) {
    struct stat st;
    if (lstat(url.fileSystemRepresentation, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < (64ll << 20) || (st.st_size & 511)) return 0;
    return (uint64_t)st.st_size;
}

static BOOL samePath(NSURL *a, NSURL *b) {
    return [a.URLByResolvingSymlinksInPath.path isEqualToString:b.URLByResolvingSymlinksInPath.path];
}

/* WebDAV operations run under the selected folder's security scope. The
   provider coordinates each affected file so normal Files-app access works. */
static int coordinateRequest(const char *source, const char *destination, int writing,
                             HvShareOperation operation, void *opaque) {
    @autoreleasepool {
        NSURL *src = [NSURL fileURLWithFileSystemRepresentation:source isDirectory:NO relativeToURL:nil];
        NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
        __block int result = -2;
        if (destination) {
            NSURL *dst = [NSURL fileURLWithFileSystemRepresentation:destination isDirectory:NO relativeToURL:nil];
            [coordinator coordinateWritingItemAtURL:src options:0 writingItemAtURL:dst options:0
                                             error:nil byAccessor:^(NSURL *newSrc, NSURL *newDst) {
                if (samePath(src, newSrc) && samePath(dst, newDst)) result = operation(opaque);
            }];
        } else if (writing) {
            [coordinator coordinateWritingItemAtURL:src options:0 error:nil byAccessor:^(NSURL *url) {
                if (samePath(src, url)) result = operation(opaque);
            }];
        } else {
            [coordinator coordinateReadingItemAtURL:src options:0 error:nil byAccessor:^(NSURL *url) {
                if (samePath(src, url)) result = operation(opaque);
            }];
        }
        return result;
    }
}

@interface WinIOSExternalStorage ()
@property (nonatomic, readwrite, copy) NSString *name;
@property (nonatomic, readwrite, copy) NSString *status;
@property (nonatomic, readwrite) BOOL available;
@property (nonatomic, readwrite) BOOL busy;
@property (nonatomic, readwrite) uint64_t diskBytes;
@property (nonatomic, readwrite) BOOL diskInUse;
- (void)attachURL:(nullable NSURL *)selected bookmark:(nullable NSData *)saved;
@end

@implementation WinIOSExternalStorage {
    NSURL *_folder;
    NSString *_documentsPath;
    dispatch_queue_t _queue;
    BOOL _diskEnabled;
}

- (instancetype)initWithDocumentsPath:(NSString *)documentsPath {
    if ((self = [super init])) {
        _documentsPath = [[NSURL fileURLWithPath:documentsPath] URLByResolvingSymlinksInPath].path;
        _queue = dispatch_queue_create("me.ammaar.windowsios.external", DISPATCH_QUEUE_SERIAL);
        NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
        _name = [defaults stringForKey:kFolderName] ?: @"";
        _diskEnabled = [defaults boolForKey:kDiskEnabled];
        _status = _name.length ? @"Reconnect storage" : @"Choose a folder on your external drive";
    }
    return self;
}

- (void)changed {
    if (self.onChange) self.onChange();
}

- (BOOL)diskEnabled { return _diskEnabled; }
- (void)setDiskEnabled:(BOOL)enabled {
    if (self.diskInUse) return;
    _diskEnabled = enabled && self.diskBytes != 0;
    [NSUserDefaults.standardUserDefaults setBool:_diskEnabled forKey:kDiskEnabled];
    [self changed];
}

- (void)selectFolder:(NSURL *)url {
    if (self.busy || self.diskInUse) return;
    if (![url startAccessingSecurityScopedResource]) {
        self.status = @"Permission to access this folder was unavailable. Select it again.";
        [self changed];
        return;
    }
    [self attachURL:url bookmark:nil];
}

- (void)reconnect {
    if (self.busy || self.diskInUse) return;
    NSData *bookmark = [NSUserDefaults.standardUserDefaults dataForKey:kFolderBookmark];
    if (!bookmark) return;
    [self attachURL:nil bookmark:bookmark];
}

- (void)attachURL:(NSURL *)selected bookmark:(NSData *)saved {
    self.busy = YES;
    self.status = @"Connecting external storage…";
    [self changed];
    NSURL *oldFolder = _folder;

    dispatch_async(_queue, ^{
        @autoreleasepool {
            NSURL *folder = selected;
            BOOL scoped = folder != nil;
            NSError *error = nil;
            if (!folder && saved) {
                BOOL stale = NO;
                folder = [NSURL URLByResolvingBookmarkData:saved options:0 relativeToURL:nil
                                       bookmarkDataIsStale:&stale error:&error];
                if (folder) scoped = [folder startAccessingSecurityScopedResource];
            }
            __block NSString *failure = scoped ? nil : @"External drive unavailable. Reconnect it or select the folder again.";
            __block uint64_t bytes = 0;
            NSData *bookmark = scoped ? [folder bookmarkDataWithOptions:NSURLBookmarkCreationMinimalBookmark
                                         includingResourceValuesForKeys:nil relativeToURL:nil error:&error] : nil;
            if (!failure && !bookmark) failure = @"Could not save access to this folder.";
            if (!failure) {
                NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
                __block NSURL *accessibleURL = nil;
                [coordinator coordinateReadingItemAtURL:folder options:0 error:&error byAccessor:^(NSURL *url) {
                    NSString *path = url.URLByResolvingSymlinksInPath.path;
                    /* The guest's own system and games images live inside
                       Documents. They must never be exposed by this share. */
                    NSString *docs = self->_documentsPath;
                    if ([path isEqualToString:docs] ||
                        [path hasPrefix:[docs stringByAppendingString:@"/"]] ||
                        [docs hasPrefix:[path stringByAppendingString:@"/"]]) {
                        failure = @"Choose a folder on your external storage outside this app.";
                        return;
                    }
                    bytes = imageSize(imageURL(url));
                    accessibleURL = url;
                }];
                /* The previous share may have a coordinated request in
                   progress. Change its root after releasing this coordination. */
                if (!failure && (!accessibleURL ||
                    hv_share_set_external_folder(accessibleURL.fileSystemRepresentation, coordinateRequest) != 0))
                    failure = @"External storage is disconnected or inaccessible.";
            }
            int present = failure ? hv_share_external_available() : 1;
            dispatch_async(dispatch_get_main_queue(), ^{
                if (failure) {
                    if (scoped) [folder stopAccessingSecurityScopedResource];
                    self.status = failure;
                    if (present >= 0) self.available = present > 0;
                } else {
                    [oldFolder stopAccessingSecurityScopedResource];
                    self->_folder = folder;
                    self.name = folder.lastPathComponent;
                    self.diskBytes = bytes;
                    self.available = YES;
                    /* A different folder must get its own explicit disk selection. */
                    if (selected && !samePath(folder, oldFolder)) self->_diskEnabled = NO;
                    if (!bytes) self->_diskEnabled = NO;
                    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
                    [defaults setObject:bookmark forKey:kFolderBookmark];
                    [defaults setObject:self.name forKey:kFolderName];
                    [defaults setBool:self->_diskEnabled forKey:kDiskEnabled];
                    self.status = @"Connected";
                }
                self.busy = NO;
                [self changed];
            });
        }
    });
}

- (void)disconnect {
    if (self.busy || self.diskInUse) return;
    self.busy = YES;
    self.status = @"Disconnecting external storage…";
    [self changed];
    NSURL *oldFolder = _folder;
    dispatch_async(_queue, ^{
        hv_share_set_external_folder(NULL, NULL);
        dispatch_async(dispatch_get_main_queue(), ^{
            [oldFolder stopAccessingSecurityScopedResource];
            self->_folder = nil;
            self.name = @"";
            self.available = NO;
            self.diskBytes = 0;
            self->_diskEnabled = NO;
            self.busy = NO;
            self.status = @"Choose a folder on your external drive";
            NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
            [defaults removeObjectForKey:kFolderBookmark];
            [defaults removeObjectForKey:kFolderName];
            [defaults removeObjectForKey:kDiskEnabled];
            [self changed];
        });
    });
}

- (void)refreshAvailability {
    if (!_folder || self.busy) return;
    NSURL *folder = _folder;
    dispatch_async(_queue, ^{
        int available = hv_share_external_available();
        if (available < 0) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self->_folder != folder || self.busy || self.available == (available > 0)) return;
            self.available = available > 0;
            self.status = self.available ? @"Connected" : @"External drive disconnected. Reconnect storage.";
            [self changed];
        });
    });
}

- (void)prepareDiskWithGiB:(NSInteger)capacity {
    if (!self.available || self.busy || self.diskInUse || capacity < 8 || capacity > 256) return;
    self.busy = YES;
    self.status = @"Preparing the external Windows disk…";
    [self changed];
    NSURL *image = imageURL(_folder);
    dispatch_async(_queue, ^{
        @autoreleasepool {
            __block uint64_t bytes = 0;
            __block NSString *failure = nil;
            NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
            [coordinator coordinateWritingItemAtURL:image options:0 error:nil byAccessor:^(NSURL *url) {
                bytes = imageSize(url);
                if (bytes) return; /* An existing disk is never resized. */
                const char *path = url.fileSystemRepresentation;
                int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
                if (fd < 0) {
                    failure = errno == EEXIST ? @"The existing external disk image is invalid." :
                        [NSString stringWithFormat:@"Could not create the disk (%s).", strerror(errno)];
                    return;
                }
                struct stat created = {0}, current;
                struct statfs storage;
                uint64_t requested = (uint64_t)capacity << 30;
                fstat(fd, &created);
                if (fstatfs(fd, &storage) != 0 ||
                    requested > (uint64_t)storage.f_bavail * storage.f_bsize) {
                    failure = @"The selected drive does not have enough free space for this disk.";
                } else if (ftruncate(fd, (off_t)requested) != 0 || fsync(fd) != 0) {
                    failure = [NSString stringWithFormat:@"Could not allocate the disk (%s).", strerror(errno)];
                }
                if (close(fd) != 0 && !failure) failure = @"Could not save the external disk.";
                if (failure && lstat(path, &current) == 0 &&
                    current.st_dev == created.st_dev && current.st_ino == created.st_ino) unlink(path);
                if (!failure) bytes = requested;
            }];
            if (!bytes && !failure) failure = @"The external disk could not be accessed.";
            dispatch_async(dispatch_get_main_queue(), ^{
                if (bytes) {
                    self.diskBytes = bytes;
                    self->_diskEnabled = YES;
                    [NSUserDefaults.standardUserDefaults setBool:YES forKey:kDiskEnabled];
                }
                self.status = failure ?: @"Virtual disk ready for the next Windows boot.";
                self.busy = NO;
                [self changed];
            });
        }
    });
}

- (NSURL *)reserveDiskForBoot {
    if (!_diskEnabled || !self.available || !self.diskBytes || self.busy || self.diskInUse || !_folder) return nil;
    self.diskInUse = YES;
    [self changed];
    return imageURL(_folder);
}

- (void)releaseDiskAfterBoot {
    if (!self.diskInUse) return;
    self.diskInUse = NO;
    [self changed];
}
@end
