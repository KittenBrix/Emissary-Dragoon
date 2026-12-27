// The Dragoon engine alone in an app (README.md): a Play button, the engine's log, and the controllers seen.
#import <GameController/GameController.h>
#import <UIKit/UIKit.h>

#include "ppo_engine.h"

const ppo_engine_api *ppo_engine_dragoon(void);

static NSString *Documents(void) {
  return NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
}

@interface TestView : UIViewController
- (void)say:(NSString *)line;
- (void)ended:(int32_t)code;
@end

// While the game runs, stdout and stderr are the engine's own pipe, whose lines come here: nothing below may print
// (NSLog does). The lines go to Documents/test-app.log and the screen.
static void Log(int32_t level, const char *line, void *user) {
  NSString *text = [NSString stringWithUTF8String:line] ?: @"(a line that is not UTF-8)";
  if (level == 0) text = [@"ERROR " stringByAppendingString:text];
  TestView *view = (__bridge TestView *)user;
  dispatch_async(dispatch_get_main_queue(), ^{ [view say:text]; });
}

static void Exited(int32_t code, void *user) {
  TestView *view = (__bridge TestView *)user;
  dispatch_async(dispatch_get_main_queue(), ^{ [view ended:code]; });
}

@implementation TestView {
  UITextView *_log;
  UIButton *_play;
  NSMutableArray<NSString *> *_lines;
  NSFileHandle *_file;
}

- (void)viewDidLoad {
  [super viewDidLoad];
  self.view.backgroundColor = UIColor.systemBackgroundColor;
  _lines = [NSMutableArray new];
  NSString *path = [Documents() stringByAppendingPathComponent:@"test-app.log"];
  [NSFileManager.defaultManager createFileAtPath:path contents:nil attributes:nil];
  _file = [NSFileHandle fileHandleForWritingAtPath:path];

  __weak TestView *weak = self;
  UIButtonConfiguration *look = UIButtonConfiguration.filledButtonConfiguration;
  look.title = @"Play";
  _play = [UIButton buttonWithConfiguration:look
                              primaryAction:[UIAction actionWithHandler:^(UIAction *action) { [weak play]; }]];
  _log = [UITextView new];
  _log.editable = NO;
  _log.font = [UIFont monospacedSystemFontOfSize:11 weight:UIFontWeightRegular];
  UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[ _play, _log ]];
  stack.axis = UILayoutConstraintAxisVertical;
  stack.spacing = 12;
  stack.translatesAutoresizingMaskIntoConstraints = NO;
  [self.view addSubview:stack];
  UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
  [NSLayoutConstraint activateConstraints:@[
    [stack.topAnchor constraintEqualToAnchor:safe.topAnchor constant:12],
    [stack.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-12],
    [stack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
    [stack.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12],
  ]];

  [NSNotificationCenter.defaultCenter addObserverForName:GCControllerDidConnectNotification
                                                  object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification *note) {
                                                GCController *pad = note.object;
                                                [weak say:[@"controller: " stringByAppendingString:pad.vendorName ?: @"?"]];
                                              }];
  const ppo_engine_info *info = ppo_engine_dragoon()->info();
  [self say:[NSString stringWithFormat:@"engine %s %s, abi %u, on iOS %@", info->id, info->version ?: "(no version)",
                                       ppo_engine_dragoon()->abi, UIDevice.currentDevice.systemVersion]];
}

- (void)viewDidAppear:(BOOL)animated {
  [super viewDidAppear:animated];
  // devicectl ... launch ... -- -Play
  if ([NSProcessInfo.processInfo.arguments containsObject:@"-Play"] && _play.enabled) [self play];
}

- (void)say:(NSString *)line {
  [_file writeData:[[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding] error:nil];
  [_lines addObject:line];
  if (_lines.count > 200) [_lines removeObjectsInRange:NSMakeRange(0, _lines.count - 200)];
  if (ppo_engine_dragoon()->running()) return;  // the game's window covers it: ended: shows the last lines
  [self show];
}

- (void)show {
  _log.text = [_lines componentsJoinedByString:@"\n"];
  [_log scrollRangeToVisible:NSMakeRange(_log.text.length, 0)];
}

// Whether Config.toml is there. Without one, a single disc image in Documents gets one. Its path is relative to
// Config.toml, since iOS moves the app's folder with each install.
- (BOOL)configure {
  NSFileManager *files = NSFileManager.defaultManager;
  NSString *config = [Documents() stringByAppendingPathComponent:@"Config.toml"];
  if ([files fileExistsAtPath:config]) return YES;
  NSArray *kinds = @[ @"iso", @"ciso", @"wbfs", @"gcz", @"wia", @"rvz" ];
  NSMutableArray<NSString *> *images = [NSMutableArray new];
  for (NSString *name in [files contentsOfDirectoryAtPath:Documents() error:nil]) {
    if ([kinds containsObject:name.pathExtension.lowercaseString]) [images addObject:name];
  }
  if (images.count != 1) {
    [self say:[NSString stringWithFormat:@"%lu disc images in this app's folder: put one there, or a Config.toml "
                                         @"with [paths] dvd_root (README.md)", (unsigned long)images.count]];
    return NO;
  }
  NSString *name = [[images[0] stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"]
      stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
  NSError *error = nil;
  NSString *text = [NSString stringWithFormat:@"[paths]\ndvd_root = \"%@\"\n", name];
  if (![text writeToFile:config atomically:YES encoding:NSUTF8StringEncoding error:&error]) {
    [self say:[@"Config.toml: " stringByAppendingString:error.localizedDescription]];
    return NO;
  }
  [self say:[@"wrote Config.toml for " stringByAppendingString:images[0]]];
  return YES;
}

- (void)play {
  if (![self configure]) return;
  UIWindowScene *scene = self.view.window.windowScene;
  if (scene == nil) return [self say:@"no window scene"];
  NSString *assets = [NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"engine-assets"];
  const ppo_engine_api *engine = ppo_engine_dragoon();
  engine->set_log(Log, (__bridge void *)self);
  ppo_engine_start_args args = {
      .size = sizeof args,
      .surface = (__bridge void *)scene,
      .data_dir = Documents().fileSystemRepresentation,
      .runtime_dir = assets.fileSystemRepresentation,
      .on_exit = Exited,
      .user = (__bridge void *)self,
  };
  int32_t answer = engine->start(&args);
  [self say:[NSString stringWithFormat:@"start: %d", answer]];
  if (answer != PPO_ENGINE_STARTED) return;
  _play.enabled = NO;
  UIApplication.sharedApplication.idleTimerDisabled = YES;
}

- (void)ended:(int32_t)code {
  UIApplication.sharedApplication.idleTimerDisabled = NO;
  [self say:[NSString stringWithFormat:@"the game ended with %d. For another one, close this app and open it again.", code]];
  [self show];
  [self.view.window makeKeyAndVisible];
}
@end

@interface TestScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation TestScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
  self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
  self.window.rootViewController = [TestView new];
  [self.window makeKeyAndVisible];
}
@end

@interface TestApp : UIResponder <UIApplicationDelegate>
@end
@implementation TestApp
@end

int main(int argc, char *argv[]) {
  @autoreleasepool {
    return UIApplicationMain(argc, argv, nil, NSStringFromClass(TestApp.class));
  }
}
