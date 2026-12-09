# The labs' container (Amp's, and pp-cpp-mesh's on top): one privileged container that builds network shapes from
# namespaces (netlab.py). The node is built on the host and mounted in, so the image is the host's distribution
# (run.sh passes it as BASE): no compiler here. The scenarios are the mounted lab.py's.
ARG BASE=debian:13
FROM ${BASE}
RUN apt-get update \
 && apt-get install -y --no-install-recommends iproute2 nftables conntrack python3 procps iputils-ping \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /lab
ENTRYPOINT ["python3", "/lab/tools/lab.py"]
