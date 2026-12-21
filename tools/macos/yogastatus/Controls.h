// SPDX-License-Identifier: BSD-2-Clause-Patent
// Quick controls: one-click switches shown at the top of the panel or as their own menu bar items.
#import <Foundation/Foundation.h>
#import "Prefs.h"
#import "Profile.h"

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, YogaControlState) {
    YogaControlOff = 0,
    YogaControlOn,
    YogaControlNeedsAuthorization,
};

@interface YogaControl : NSObject
@property (nonatomic, readonly, copy) NSString *identifier;
@property (nonatomic, readonly, copy) NSString *label;
@property (nonatomic, readonly, copy) NSString *symbol;
@property (nonatomic, readonly) YogaControlState state;
// Called on the main queue whenever the state may have changed.
@property (nonatomic, copy, nullable) void (^onChange)(void);
- (void)toggle;
- (void)refresh;
@end

// The controls of this Mac: the profile's preference toggles, then keeping the display awake and reversing the
// scroll direction of mice and of trackpads, which the store keeps. The scroll tap is installed by the first refresh.
NSArray<YogaControl *> *YogaMakeControls(YogaProfile *profile, YogaPrefStore *store);

NS_ASSUME_NONNULL_END
