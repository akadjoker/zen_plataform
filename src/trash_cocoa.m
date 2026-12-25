/* path_trash on macOS: -[NSFileManager trashItemAtURL:resultingItemURL:error:] (Apple, Foundation). */
#import <Foundation/Foundation.h>

#include "platform.h"
#include "error_internal.h"

#include <string.h>

bool path_trash(const char *path)
{
    if (!path || !path[0])
        return error_set("empty path");
    @autoreleasepool
    {
        NSFileManager *files = [NSFileManager defaultManager];
        NSString *name = [files stringWithFileSystemRepresentation:path length:strlen(path)];
        NSError *error = nil;
        if (![files trashItemAtURL:[NSURL fileURLWithPath:name] resultingItemURL:NULL error:&error])
            return error_set("cannot move '%s' to the trash: %s", path, error.localizedDescription.UTF8String);
    }
    return true;
}
