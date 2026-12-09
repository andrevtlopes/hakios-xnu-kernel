FROM mesa-sid-build
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get build-dep -y -qq virglrenderer >/dev/null
