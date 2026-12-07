// x86_64 check for src/blocktramp.c: block-backed methods (plain and struct return), imp_getBlock,
// imp_removeBlock and allocation after removal. Exits non-zero on failure.
//   build/tramptest                                       uses libobjc's own trampolines
//   SKYGO_SHIM_FORCE=1 DYLD_INSERT_LIBRARIES=$PWD/build/libskygo_nopressure.dylib build/tramptest
//                                                         uses the shim's stubs ("stub: shim")
#import <Foundation/Foundation.h>
#include <objc/message.h>
#include <objc/runtime.h>

typedef struct { double a, b, c, d; } Big;

@interface Thing : NSObject
@end
@implementation Thing
@end

static int failures;

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    @autoreleasepool {
        int captured = 41;
        IMP add = imp_implementationWithBlock(^int(id self, int x) { return x + captured + (self != nil); });
        IMP big = imp_implementationWithBlock(^Big(id self, double v) { return (Big){v, v * 2, v * 3, self ? 1 : 0}; });
        class_addMethod([Thing class], sel_registerName("plus:"), add, "i@:i");
        class_addMethod([Thing class], sel_registerName("big:"), big, "{Big=dddd}@:d");

        const unsigned char *code = (const unsigned char *)(void *)add;
        printf("stub: %s\n", code[0] == 0x48 && code[1] == 0x89 && code[2] == 0xfe ? "shim" : "libobjc");

        Thing *t = [Thing new];
        check(((int (*)(id, SEL, int))objc_msgSend)(t, sel_registerName("plus:"), 1) == 43, "block method");
        Big b = ((Big (*)(id, SEL, double))objc_msgSend_stret)(t, sel_registerName("big:"), 1.5);
        check(b.a == 1.5 && b.b == 3.0 && b.c == 4.5 && b.d == 1, "struct-return block method");
        check(imp_getBlock(add) != nil, "imp_getBlock");
        check(imp_removeBlock(add) && imp_getBlock(add) == nil, "imp_removeBlock");
        IMP again = imp_implementationWithBlock(^int(id self) { return self != nil; });
        check(again != NULL && imp_getBlock(again) != nil, "allocation after removal");
    }
    return failures != 0;
}
