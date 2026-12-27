/* aether_ui_fontfile.h -- where a CoreText font lives on disk, for
   aether_ui_font_file_impl on macOS and iOS. Objective-C, ARC. */
#ifndef AETHER_UI_FONTFILE_H
#define AETHER_UI_FONTFILE_H

#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>

/* The file and its face number for `base` in the weight and slant the flags
   ask for (bit1 bold, bit2 italic), or `base` as it is where the family has
   none such. "" when CoreText will not say. The string is good until the
   next call. */
static const char* aeui_ct_font_file(CTFontRef base, int flags, int* face_index) {
    static char out[1024];
    out[0] = '\0';
    *face_index = 0;
    if (!base) return out;
    CTFontSymbolicTraits want = ((flags & 2) ? kCTFontTraitBold : 0) |
                                ((flags & 4) ? kCTFontTraitItalic : 0);
    CTFontRef font = want ? CTFontCreateCopyWithSymbolicTraits(base, 0, NULL, want, want) : NULL;
    if (!font) font = (CTFontRef)CFRetain(base);
    NSURL* url = CFBridgingRelease(CTFontCopyAttribute(font, kCTFontURLAttribute));
    NSString* name = CFBridgingRelease(CTFontCopyPostScriptName(font));
    CFRelease(font);
    if (![url isFileURL]) return out;
    /* A collection holds several faces, listed in the file's own order. (A
       plain file with more than one descriptor is a variable font, one per
       named instance: it has a single face, 0.) */
    NSString* ext = [[url pathExtension] lowercaseString];
    if ([ext isEqualToString:@"ttc"] || [ext isEqualToString:@"otc"]) {
        NSArray* faces = CFBridgingRelease(
            CTFontManagerCreateFontDescriptorsFromURL((__bridge CFURLRef)url));
        int at = -1, i = 0;
        for (id d in faces) {
            NSString* n = CFBridgingRelease(CTFontDescriptorCopyAttribute(
                (__bridge CTFontDescriptorRef)d, kCTFontNameAttribute));
            if (at < 0 && [n isEqualToString:name]) at = i;
            i++;
        }
        if (at < 0) return out;
        *face_index = at;
    }
    if (![url getFileSystemRepresentation:out maxLength:sizeof(out)]) out[0] = '\0';
    return out;
}

#endif
