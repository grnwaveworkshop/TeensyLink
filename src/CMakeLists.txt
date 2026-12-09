idf_component_register(
    SRCS "main.c" "Bridge.c" "Console.c" "HexImage.c" "ImageStore.c" "LinkLog.c" "MtpHost.c"
         "TeensyProbe.c" "Updater.c" "UsbLink.c" "WebApi.c" "WifiLink.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "index.html")
