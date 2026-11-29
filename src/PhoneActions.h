#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <arpa/inet.h>
#import <rfb/rfb.h>

// Private workspace APIs are intentionally declared locally to avoid SDK dependencies.
@protocol IVWorkspace
+ (id<IVWorkspace>)defaultWorkspace;
- (NSArray *)allInstalledApplications;
- (BOOL)openApplicationWithBundleID:(NSString *)identifier;
@end

@protocol IVApp
- (NSString *)applicationIdentifier;
- (NSString *)localizedName;
- (NSArray *)appTags;
@end

@protocol IVSpringBoard
+ (id<IVSpringBoard>)server;
- (BOOL)showControlCenter:(BOOL)visible;
@end

@protocol IVFBSOpenAppService
+ (id<IVFBSOpenAppService>)serviceWithDefaultShellEndpoint;
- (void)openApplication:(NSString *)bundleID withOptions:(id)options completion:(void (^)(id, NSError *))completion;
@end

static NSDictionary *ivPhoneAction(NSDictionary *request) {
    NSString *action = request[@"action"];
    if ([action isEqual:@"cc"]) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{ dlopen("/System/Library/PrivateFrameworks/AccessibilityUtilities.framework/AccessibilityUtilities", RTLD_LAZY); });
        Class cls = NSClassFromString(@"AXSpringBoardServer");
        id server = [cls respondsToSelector:@selector(server)] ? [(Class<IVSpringBoard>)cls server] : nil;
        if ([server respondsToSelector:@selector(showControlCenter:)] && [(id<IVSpringBoard>)server showControlCenter:YES]) return @{};
        return @{@"error": @"iOS chưa mở được Trung tâm điều khiển"};
    }
    Class cls = NSClassFromString(@"LSApplicationWorkspace");
    id workspace = [cls respondsToSelector:@selector(defaultWorkspace)] ? [(Class<IVWorkspace>)cls defaultWorkspace] : nil;
    if ([action isEqual:@"apps"] && [workspace respondsToSelector:@selector(allInstalledApplications)]) {
        NSMutableArray *apps = [NSMutableArray array];
        for (id proxy in [(id<IVWorkspace>)workspace allInstalledApplications]) {
            if (![proxy respondsToSelector:@selector(applicationIdentifier)] || ![proxy respondsToSelector:@selector(localizedName)]) continue;
            if ([proxy respondsToSelector:@selector(appTags)] && [[(id<IVApp>)proxy appTags] containsObject:@"hidden"]) continue;
            NSString *identifier = [(id<IVApp>)proxy applicationIdentifier];
            NSString *name = [(id<IVApp>)proxy localizedName];
            if (identifier.length && name.length) [apps addObject:@{@"id": identifier, @"bundle": identifier, @"name": name}];
        }
        [apps sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) { return [a[@"name"] localizedCaseInsensitiveCompare:b[@"name"]]; }];
        return @{@"apps": apps};
    }
    if ([action isEqual:@"open"]) {
        id rawID = request[@"bundle"];
        if (![rawID isKindOfClass:NSString.class] || [(NSString *)rawID length] < 1 || [(NSString *)rawID length] > 255)
            return @{@"error": @"Ứng dụng chưa cài hoặc iOS từ chối mở"};
        NSString *identifier = (NSString *)rawID;
        if ([workspace respondsToSelector:@selector(openApplicationWithBundleID:)] && [(id<IVWorkspace>)workspace openApplicationWithBundleID:identifier]) return @{};
        Class fbsCls = NSClassFromString(@"FBSOpenApplicationService");
        id svc = [fbsCls respondsToSelector:@selector(serviceWithDefaultShellEndpoint)] ? [(Class<IVFBSOpenAppService>)fbsCls serviceWithDefaultShellEndpoint] : nil;
        if ([svc respondsToSelector:@selector(openApplication:withOptions:completion:)]) {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block BOOL succeeded = NO;
            [(id<IVFBSOpenAppService>)svc openApplication:identifier withOptions:nil completion:^(__unused id result, NSError *error) {
                succeeded = (error == nil);
                dispatch_semaphore_signal(sem);
            }];
            if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2.5 * NSEC_PER_SEC))) == 0 && succeeded) return @{};
        }
        return @{@"error": @"Ứng dụng chưa cài hoặc iOS từ chối mở"};
    }
    return @{@"error": @"iOS chưa hỗ trợ thao tác này"};
}

static void ivTextAction(rfbClientPtr cl, int length, char *bytes) {
    if (!cl || !bytes || length <= 0 || length > 2048) return;
    @autoreleasepool {
        NSData *raw = [NSData dataWithBytes:bytes length:(NSUInteger)length];
        NSDictionary *request = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
        if (![request isKindOfClass:NSDictionary.class] || ![request[@"seq"] isKindOfClass:NSNumber.class]) return;
        NSDictionary *result;
        @try { result = (cl->viewOnly || gViewOnly) ? @{@"error": @"Máy đang ở chế độ chỉ xem"} : ivPhoneAction(request); }
        @catch (NSException *exception) { result = @{@"error": @"iOS từ chối thao tác"}; }
        NSMutableDictionary *reply = [result mutableCopy] ?: [NSMutableDictionary dictionary];
        reply[@"seq"] = request[@"seq"];
        NSData *data = [NSJSONSerialization dataWithJSONObject:reply options:0 error:nil];
        if (data.length > 512 * 1024) data = [NSJSONSerialization dataWithJSONObject:@{@"seq":request[@"seq"], @"error":@"Danh sách ứng dụng quá lớn"} options:0 error:nil];
        rfbTextChatMsg header = {};
        header.type = rfbTextChat;
        header.length = htonl((uint32_t)data.length);
        NSMutableData *packet = [NSMutableData dataWithBytes:&header length:sz_rfbTextChatMsg];
        [packet appendData:data];
        LOCK(cl->sendMutex);
        int written = rfbWriteExact(cl, (const char *)packet.bytes, (int)packet.length);
        UNLOCK(cl->sendMutex);
        if (written < 0) rfbCloseClient(cl);
    }
}
