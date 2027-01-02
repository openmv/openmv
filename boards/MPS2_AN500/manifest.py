# OpenMV library
add_library("openmv-lib", "$(OMV_LIB_DIR)")

# Camera
freeze ("$(OMV_LIB_DIR)/", "sensor.py")

# Libraries
require("ml", library="openmv-lib", apps=False)
freeze ("$(OMV_LIB_DIR)/", "mqtt.py")
freeze ("$(OMV_LIB_DIR)/", "requests.py")

# Video streaming/recording libraries (tested on QEMU without hardware)
freeze ("$(OMV_LIB_DIR)/", "mp4.py")
freeze ("$(OMV_LIB_DIR)/", "audiobuffer.py")
freeze ("$(OMV_LIB_DIR)/", "rtsp.py")
freeze ("$(OMV_LIB_DIR)/", "rtsp_audio.py")
freeze ("$(OMV_LIB_DIR)/", "rtsp_h264.py")
