// SPDX-License-Identifier: GPL-3.0-or-later

// Guest app-mode bridge daemon (idroid-appd):
// - Exports installed iOS apps (bundleId, name, type, bundlePath) to /private/var/idroid/apps.json
// - Serves a line-based Unix domain socket (/private/var/idroid/appd.sock) for the Android host
//   to refresh the catalog and launch/terminate iOS apps directly by bundle identifier.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

@interface LSApplicationProxy : NSObject
@property(readonly) NSString* applicationIdentifier;
@property(readonly) NSString* applicationType;
@property(readonly) NSString* localizedName;
@property(readonly) NSURL* bundleURL;
@end

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (NSArray<LSApplicationProxy*>*)allInstalledApplications;
- (BOOL)openApplicationWithBundleID:(NSString*)bundleID;
@end

@interface FBSSystemService : NSObject
+ (instancetype)sharedService;
- (void)openApplication:(NSString*)bundleID
                options:(NSDictionary*)options
             withResult:(void (^)(NSError* error))result;
- (void)terminateApplication:(NSString*)bundleID
                   forReason:(int64_t)reason
                   andReport:(BOOL)report
             withDescription:(NSString*)desc;
@end

static const char kVarDir[] = "/private/var/idroid";
static const char kAppsJson[] = "/private/var/idroid/apps.json";
static const char kSockPath[] = "/private/var/idroid/appd.sock";

static NSInteger exportAppsCatalog(void) {
  mkdir(kVarDir, 0755);
  LSApplicationWorkspace* ws = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
  NSArray<LSApplicationProxy*>* apps = [ws allInstalledApplications];
  NSMutableArray* entries = [NSMutableArray arrayWithCapacity:apps.count];
  for (LSApplicationProxy* app in apps) {
    NSString* bid = app.applicationIdentifier;
    if (!bid.length) continue;
    NSString* type = app.applicationType ?: @"";
    if (![type isEqualToString:@"User"] && ![type isEqualToString:@"System"]) continue;
    NSString* name = app.localizedName.length ? app.localizedName : bid;
    NSString* path = app.bundleURL.path ?: @"";
    [entries addObject:@{
      @"bundleId" : bid,
      @"name" : name,
      @"type" : type,
      @"bundlePath" : path,
    }];
  }
  [entries sortUsingComparator:^NSComparisonResult(NSDictionary* a, NSDictionary* b) {
    return [a[@"name"] localizedCaseInsensitiveCompare:b[@"name"]];
  }];

  NSError* err = nil;
  NSData* json = [NSJSONSerialization dataWithJSONObject:entries options:0 error:&err];
  if (!json) {
    NSLog(@"idroid-appd: json encode failed: %@", err.localizedDescription);
    return -1;
  }

  char part[sizeof kAppsJson + 5];
  snprintf(part, sizeof part, "%s.part", kAppsJson);
  int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return -1;
  ssize_t n = write(fd, json.bytes, json.length);
  bool ok = (n == (ssize_t)json.length);
  if (close(fd) != 0) ok = false;
  if (!ok || rename(part, kAppsJson) != 0) {
    unlink(part);
    return -1;
  }
  return (NSInteger)entries.count;
}

static NSString* launchApp(NSString* bundleID) {
  Class fbsCls = NSClassFromString(@"FBSSystemService");
  if (fbsCls) {
    FBSSystemService* svc = [fbsCls sharedService];
    if (svc && [svc respondsToSelector:@selector(openApplication:options:withResult:)]) {
      dispatch_semaphore_t sem = dispatch_semaphore_create(0);
      __block NSError* launchErr = nil;
      [svc openApplication:bundleID
                   options:@{@"__ActivateSuspended" : @NO}
                withResult:^(NSError* error) {
                  launchErr = error;
                  dispatch_semaphore_signal(sem);
                }];
      dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC);
      if (dispatch_semaphore_wait(sem, deadline) != 0) {
        return @"ERR launch timed out";
      }
      if (launchErr) {
        return [NSString stringWithFormat:@"ERR %@", launchErr.localizedDescription];
      }
      return @"OK";
    }
  }

  LSApplicationWorkspace* ws = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
  if (ws && [ws openApplicationWithBundleID:bundleID]) {
    return @"OK";
  }
  return @"ERR launch failed";
}

static NSString* terminateApp(NSString* bundleID) {
  Class fbsCls = NSClassFromString(@"FBSSystemService");
  if (!fbsCls) return @"ERR FBSSystemService unavailable";
  FBSSystemService* svc = [fbsCls sharedService];
  if (!svc || ![svc respondsToSelector:@selector(terminateApplication:forReason:andReport:withDescription:)]) {
    return @"ERR terminate unsupported";
  }
  [svc terminateApplication:bundleID forReason:1 andReport:NO withDescription:@"idroid-appd"];
  return @"OK";
}

static void handleClient(int cfd) {
  char buf[1024];
  ssize_t n = read(cfd, buf, sizeof(buf) - 1);
  if (n <= 0) {
    close(cfd);
    return;
  }
  buf[n] = '\0';
  char* nl = strpbrk(buf, "\r\n");
  if (nl) *nl = '\0';

  NSString* reply = @"ERR unknown command";
  @autoreleasepool {
    if (strcmp(buf, "PING") == 0) {
      reply = @"OK";
    } else if (strcmp(buf, "LIST") == 0) {
      NSInteger count = exportAppsCatalog();
      reply = count >= 0 ? [NSString stringWithFormat:@"OK %ld", (long)count] : @"ERR list failed";
    } else if (strncmp(buf, "LAUNCH ", 7) == 0 && buf[7] != '\0') {
      NSString* bid = [NSString stringWithUTF8String:buf + 7];
      reply = bid ? launchApp(bid) : @"ERR invalid bundleId";
    } else if (strncmp(buf, "TERMINATE ", 10) == 0 && buf[10] != '\0') {
      NSString* bid = [NSString stringWithUTF8String:buf + 10];
      reply = bid ? terminateApp(bid) : @"ERR invalid bundleId";
    }
  }

  NSString* line = [reply stringByAppendingString:@"\n"];
  const char* out = line.UTF8String;
  if (out) {
    (void)write(cfd, out, strlen(out));
  }
  close(cfd);
}

int main(void) {
  @autoreleasepool {
    dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_NOW);
    mkdir(kVarDir, 0755);
    exportAppsCatalog();

    // Refresh catalog whenever SpringBoard finishes startup or LaunchServices updates.
    static int sbToken = 0;
    notify_register_dispatch("com.apple.springboard.finishedstartup", &sbToken,
                             dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^(int t) {
                               (void)t;
                               exportAppsCatalog();
                             });

    unlink(kSockPath);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) {
      NSLog(@"idroid-appd: socket failed: %s", strerror(errno));
      return 1;
    }
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", kSockPath);
    if (bind(sfd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
      NSLog(@"idroid-appd: bind(%s) failed: %s", kSockPath, strerror(errno));
      close(sfd);
      return 1;
    }
    chmod(kSockPath, 0666);
    if (listen(sfd, 16) != 0) {
      NSLog(@"idroid-appd: listen failed: %s", strerror(errno));
      close(sfd);
      return 1;
    }

    while (true) {
      int cfd = accept(sfd, NULL, NULL);
      if (cfd < 0) {
        if (errno == EINTR) continue;
        NSLog(@"idroid-appd: accept failed: %s", strerror(errno));
        break;
      }
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        handleClient(cfd);
      });
    }
    close(sfd);
    return 1;
  }
}
