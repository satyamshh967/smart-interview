# C++ evaluator, with the compilers and interpreters that submissions need
FROM gcc:13-bookworm

RUN apt-get update && apt-get install -y --no-install-recommends \
    cmake \
    nodejs \
    python3 \
    tini \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY CMakeLists.txt ./
COPY src/ src/
COPY tests/ tests/
RUN cmake -S . -B build && cmake --build build -j2

# Submitted code runs as this user, so it must not be root
RUN useradd --system --no-create-home evaluator
USER evaluator

EXPOSE 8082

ENTRYPOINT ["tini", "--"]
CMD ["./build/evaluator_service", "8082"]
