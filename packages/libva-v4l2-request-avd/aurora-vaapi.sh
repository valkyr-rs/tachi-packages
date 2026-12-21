# Enable non-Intel/AMD/NVIDIA VA-API drivers (v4l2_request / Apple AVD) in
# GStreamer's gst-plugin-va for apps started from a shell. Matches
# /usr/lib/environment.d/60-aurora-vaapi.conf.
if [ -z "${GST_VA_ALL_DRIVERS-}" ]; then
    export GST_VA_ALL_DRIVERS=1
fi
