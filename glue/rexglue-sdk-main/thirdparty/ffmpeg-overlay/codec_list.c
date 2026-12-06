static const AVCodec* const codec_list[] = {
#if CONFIG_MP3FLOAT_DECODER
    &ff_mp3float_decoder,
#endif
#if CONFIG_MP3_DECODER
    &ff_mp3_decoder,
#endif
#if CONFIG_WMAPRO_DECODER
    &ff_wmapro_decoder,
#endif
#if CONFIG_WMAV2_DECODER
    &ff_wmav2_decoder,
#endif
#if CONFIG_XMAFRAMES_DECODER
    &ff_xmaframes_decoder,
#endif
    /* gta4-rus-dub: RU sidecar .xma decode. Unconditional: CONFIG_XMA2_DECODER is
     * 0 in the platform configs, but ff_xma2_decoder always exists because
     * wmaprodec.c is compiled for the xmaframes decoder anyway. */
    &ff_xma2_decoder,
    NULL};
