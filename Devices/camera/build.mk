# V4L2 sensor capture and the independent rear torch.
$(eval $(call module,w202ds-camera-capture,camera/source/w202-capture,w202_camera_probe.ko))
$(eval $(call module,w202ds-camera-flash,camera/source/w202-flash,w202_flash_aw36518.ko))
SERVER_MODULES += w202ds-camera-capture w202ds-camera-flash
