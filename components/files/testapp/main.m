/*
 * HakiosInstallTest: the smallest application that tests installing through installd (components/files/install.m).
 * It shows its bundle identifier, its home (the data container installd made, when it has one) and a launch counter kept in
 * its own preferences. The preferences are the test: with the container's rule (kernel/overlay/bsd/kern/kern_minimac.c) they
 * are in the container, and the counter goes on counting after a reboot if the application is still installed.
 */
#import <UIKit/UIKit.h>

@interface HakiosInstallTestDelegate : UIResponder <UIApplicationDelegate>
@property (strong, nonatomic) UIWindow *window;
@end

@implementation HakiosInstallTestDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
	NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
	NSInteger launches = [defaults integerForKey:@"launches"] + 1;
	[defaults setInteger:launches forKey:@"launches"];
	[defaults synchronize];

	UIViewController *controller = [[UIViewController alloc] init];
	UILabel *label = [[UILabel alloc] initWithFrame:controller.view.bounds];
	label.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	label.numberOfLines = 0;
	label.textAlignment = NSTextAlignmentCenter;
	label.textColor = [UIColor whiteColor];
	label.text = [NSString stringWithFormat:@"HakiosInstallTest\nlaunch %ld\n%@", (long)launches, NSHomeDirectory()];
	controller.view.backgroundColor = [UIColor colorWithRed:0.0 green:0.5 blue:1.0 alpha:1.0];
	[controller.view addSubview:label];

	self.window = [[UIWindow alloc] initWithFrame:[[UIScreen mainScreen] bounds]];
	self.window.rootViewController = controller;
	[self.window makeKeyAndVisible];
	return YES;
}

@end

int
main(int argc, char *argv[])
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([HakiosInstallTestDelegate class]));
	}
}
