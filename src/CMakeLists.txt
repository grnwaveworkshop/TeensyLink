idf_component_register(
    SRCS "main.c" "Bridge.c" "CaptiveDns.c" "Console.c" "HexImage.c" "ImageStore.c" "LinkLog.c" "MtpHost.c"
         "TeensyProbe.c" "Updater.c" "UsbLink.c" "WebApi.c" "WifiLink.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "index.html")

# A crash's backtrace is kept for the next start's log (LinkLog.c): the panic handler is called
# through LinkLog's wrapper first
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
