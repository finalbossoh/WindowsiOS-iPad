/* SPDX-License-Identifier: GPL-2.0-or-later */
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/* All selection and state methods are called on the main thread. The file
   provider and share-server operations run on a serial background queue. */
@interface WinIOSExternalStorage : NSObject
@property (nonatomic, readonly, copy) NSString *name;
@property (nonatomic, readonly, copy) NSString *status;
@property (nonatomic, readonly) BOOL available;
@property (nonatomic, readonly) BOOL busy;
@property (nonatomic, readonly) uint64_t diskBytes;
@property (nonatomic) BOOL diskEnabled;
@property (nonatomic, readonly) BOOL diskInUse;
@property (nonatomic, copy, nullable) void (^onChange)(void);

- (instancetype)initWithDocumentsPath:(NSString *)documentsPath;
- (void)selectFolder:(NSURL *)url NS_SWIFT_NAME(selectFolder(_:));
- (void)reconnect;
- (void)disconnect;
- (void)refreshAvailability;
- (void)prepareDiskWithGiB:(NSInteger)capacity NS_SWIFT_NAME(prepareDisk(gib:));
- (nullable NSURL *)reserveDiskForBoot;
- (void)releaseDiskAfterBoot;
@end

NS_ASSUME_NONNULL_END
