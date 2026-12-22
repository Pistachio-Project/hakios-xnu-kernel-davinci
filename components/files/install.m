/*
 * hakios-install: an application installed as iOS installs one -- through installd -- so that it is a user application of
 * its own container (/private/var/containers/Bundle/Application/UUID) that LaunchServices keeps.
 *
 *   hakios-install install DIR/NAME.app     installd takes the bundle (it is moved, not copied)
 *   hakios-install uninstall BUNDLE-ID      the application and its data container go
 *
 * The bundle must be signed as a whole (ad hoc is enough: installd says "Code signing enforcement is disabled", as AMFI
 * answers here, but still wants every executable signed and the resources sealed), must carry the team identifier of its
 * signature (the kernel takes an ad hoc binary without one for a platform binary: kern_minimac.c), must not be encrypted
 * (an App Store app: macho_check.h), and must not list only other iPhones in UISupportedDevices. tools/ipa.py prepares an
 * IPA so, on the computer, and sends it. Applications registered from /private/var/jb/Applications instead are system
 * applications of the union mount, which LaunchServices drops at every boot.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include "macho_check.h"

/* where LaunchServices has the application now, or nil */
static NSString *
registered_at(NSString *bundle_id)
{
	NSError *error = nil;
	id record = ((id (*)(id, SEL, NSString *, BOOL, NSError **))objc_msgSend)([objc_getClass("LSApplicationRecord") alloc],
	    sel_registerName("initWithBundleIdentifier:allowPlaceholder:error:"), bundle_id, NO, &error);

	return record != nil ? [((id (*)(id, SEL))objc_msgSend)(record, sel_registerName("URL")) path] : nil;
}

/* 0 when the file at PATH (called NAME) may be installed; else prints why not and returns 1. Only the main executable
   must be an arm64 Mach-O: another file is judged only if it is one */
static int
refused_file(NSString *path, NSString *name, BOOL is_main)
{
	uint32_t cryptid = 0;

	switch (macho_check([path UTF8String], &cryptid)) {
	case MACHO_OK:
		return 0;
	case MACHO_ENCRYPTED:
		fprintf(stderr, "hakios-install: %s is encrypted (cryptid %u): an App Store app's code is FairPlay-encrypted and does not\n"
		    "run here. Install an app whose code is decrypted, or your own build.\n", [name UTF8String], cryptid);
		return 1;
	case MACHO_NO_TEAM:
		fprintf(stderr, "hakios-install: %s is signed without a team identifier: the kernel would take it for a platform\n"
		    "binary. Sign the bundle with a team (tools/ipa.py does).\n", [name UTF8String]);
		return 1;
	case MACHO_NOT_MACHO:
		if (is_main) {
			fprintf(stderr, "hakios-install: %s is not an arm64 Mach-O file\n", [name UTF8String]);
			return 1;
		}
		return 0;
	}
	return 1;
}

/* 0 when the bundle may be installed; else prints why not and returns 1: its main executable first, then every other
   file of the bundle that is an arm64 Mach-O (an appex without a team would be a platform binary too) */
static int
refused(NSString *app, NSDictionary *info)
{
	NSString *exe = info[@"CFBundleExecutable"];
	NSFileManager *fm = [NSFileManager defaultManager];

	if (exe == nil) {
		fprintf(stderr, "hakios-install: no CFBundleExecutable in %s/Info.plist\n", [app UTF8String]);
		return 1;
	}
	if (refused_file([app stringByAppendingPathComponent:exe], exe, YES)) {
		return 1;
	}
	for (NSString *rel in [fm enumeratorAtPath:app]) {
		NSString *path = [app stringByAppendingPathComponent:rel];
		BOOL is_dir = NO;

		if (![rel isEqualToString:exe] && [fm fileExistsAtPath:path isDirectory:&is_dir] && !is_dir &&
		    refused_file(path, rel, NO)) {
			return 1;
		}
	}
	return 0;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		NSString *bundle_id;
		id identity, client;

		setbuf(stdout, NULL);
		if (argc != 3 || (strcmp(argv[1], "install") != 0 && strcmp(argv[1], "uninstall") != 0)) {
			fprintf(stderr, "usage: hakios-install install DIR/NAME.app | uninstall BUNDLE-ID\n");
			return 2;
		}
		dlopen("/System/Library/PrivateFrameworks/InstalledContentLibrary.framework/InstalledContentLibrary", RTLD_NOW);
		dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation", RTLD_NOW);
		client = ((id (*)(id, SEL, id))objc_msgSend)(objc_getClass("MIInstallerClient"), sel_registerName("installerWithProgressBlock:"),
		    ^(NSDictionary *progress) {
			if (progress[@"Status"] != nil) {
				printf("hakios-install: %s\n", [[progress[@"Status"] description] UTF8String]);
			}
		});
		if (strcmp(argv[1], "install") == 0) {
			NSString *app = [NSString stringWithUTF8String:argv[2]];
			NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]];
			id options;

			bundle_id = info[@"CFBundleIdentifier"];
			if (bundle_id == nil) {
				fprintf(stderr, "hakios-install: no CFBundleIdentifier in %s/Info.plist\n", argv[2]);
				return 1;
			}
			if (refused(app, info)) {
				return 1;
			}
			identity = ((id (*)(id, SEL, NSString *))objc_msgSend)([objc_getClass("MIAppIdentity") alloc], sel_registerName("initWithBundleID:"), bundle_id);
			/* (a developer install; installd also wants the identifier among the options) */
			options = ((id (*)(id, SEL, NSDictionary *))objc_msgSend)([objc_getClass("MIInstallOptions") alloc],
			    sel_registerName("initWithLegacyOptionsDictionary:"), @{ @"PackageType": @"Developer", @"CFBundleIdentifier": bundle_id });
			/* (domain 1: MIInstallationDomainDefault) */
			((void (*)(id, SEL, NSURL *, id, unsigned long long, id, BOOL, id))objc_msgSend)(client,
			    sel_registerName("installURL:identity:targetingDomain:withOptions:returningResultInfo:completion:"),
			    [NSURL fileURLWithPath:app], identity, 1, options, NO, ^{
				dispatch_semaphore_signal(done);        /* (its arguments are not relied on: LaunchServices is asked below) */
			});
		} else {
			bundle_id = [NSString stringWithUTF8String:argv[2]];
			identity = ((id (*)(id, SEL, NSString *))objc_msgSend)([objc_getClass("MIAppIdentity") alloc], sel_registerName("initWithBundleID:"), bundle_id);
			((void (*)(id, SEL, id, id, id))objc_msgSend)(client, sel_registerName("uninstallIdentity:withOptions:completion:"),
			    identity, nil, ^{
				dispatch_semaphore_signal(done);
			});
		}
		if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 600 * NSEC_PER_SEC)) != 0) {
			fprintf(stderr, "hakios-install: installd did not answer in 10 minutes\n");
			return 1;
		}
		/* (what LaunchServices has now says how it went; installd's own reasons are in its log) */
		NSString *at = registered_at(bundle_id);
		if (strcmp(argv[1], "install") == 0) {
			printf("hakios-install: %s %s%s\n", [bundle_id UTF8String], at != nil ? "installed at " : "NOT installed (installd's log says why)",
			    at != nil ? [at UTF8String] : "");
			return at != nil && [at hasPrefix:@"/private/var/containers/"] ? 0 : 1;
		}
		printf("hakios-install: %s %s\n", [bundle_id UTF8String], at == nil ? "uninstalled" : "still registered");
		return at == nil ? 0 : 1;
	}
}
