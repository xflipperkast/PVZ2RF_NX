static bool pvz2_lawn_image_matches(const Apk64Module *module) {
    /* The loader owns a full, readable PT_LOAD image only before mapping. */
    const size_t expected_image_size=0x2615000;
    static const uint8_t digest[] = {
        0xc9,0xaf,0x4d,0xe2,0x73,0xaa,0xdf,0x34,0x08,0xa4,0x4c,0xc9,0x32,0xc6,0xc0,0x4c,
        0xc6,0x79,0x69,0x88,0xec,0x8d,0x73,0x58,0x19,0xf6,0x5a,0xa7,0x90,0x9f,0x0c,0xac,
    };
    if (!module || module->state!=APK64_MODULE_DYNAMIC_PARSED || module->mapped || !module->backing ||
        module->min_vaddr!=0 || module->max_vaddr!=expected_image_size ||
        module->image_size!=expected_image_size || module->file_size!=39167576) return false;
    uint8_t hash[32];
    APK64_LOGCI("DIAG","pvz2 lawn image phase=hash-begin source=prepared-image bytes=%zu",module->image_size);
    sha256CalculateHash(hash,module->backing,module->image_size);
    const bool matched=memcmp(hash,digest,sizeof(hash))==0;
    APK64_LOGCI("DIAG","pvz2 lawn image phase=hash-end matched=%d",matched);
    return matched;
}
