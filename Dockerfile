FROM scratch
ARG TARGETARCH
LABEL org.opencontainers.image.source="https://github.com/ysway/openwrt-uvc-mjpeg" \
      org.opencontainers.image.description="OpenWrt userspace USB camera and microphone streamer"
COPY --chmod=0555 bin/${TARGETARCH}/uvc-mjpeg /uvc-mjpeg
COPY --chmod=0444 LICENSE source.tar.gz /usr/share/uvc-mjpeg/
EXPOSE 8080/tcp
ENTRYPOINT ["/uvc-mjpeg"]
CMD ["--bind", "0.0.0.0"]
