FROM debian:bookworm-slim AS whisper-builder

ARG WHISPER_COMMIT=c331e9ca30b539cb5104150cabd654b6d6cd011c

RUN apt-get update && \
    apt-get install -y --no-install-recommends ca-certificates cmake g++ git make && \
    rm -rf /var/lib/apt/lists/*

RUN git init /src && \
    git -C /src remote add origin https://github.com/ggml-org/whisper.cpp.git && \
    git -C /src fetch --depth 1 origin "${WHISPER_COMMIT}" && \
    git -C /src checkout --detach FETCH_HEAD

RUN cmake -S /src -B /build \
      -DCMAKE_BUILD_TYPE=Release \
      -DBUILD_SHARED_LIBS=OFF \
      -DWHISPER_BUILD_TESTS=OFF \
      -DWHISPER_BUILD_EXAMPLES=ON \
      -DWHISPER_BUILD_SERVER=OFF \
      -DGGML_NATIVE=ON \
      -DGGML_OPENMP=ON && \
    cmake --build /build --parallel 2 --target whisper-cli

FROM python:3.12-slim AS runtime

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1

RUN apt-get update && \
    apt-get install -y --no-install-recommends libgomp1 && \
    rm -rf /var/lib/apt/lists/*

WORKDIR /app

COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt

COPY --from=whisper-builder /build/bin/whisper-cli /usr/local/bin/whisper-cli
COPY --from=whisper-builder /src/LICENSE /usr/share/licenses/whisper.cpp/LICENSE

RUN addgroup --system app && \
    adduser --system --ingroup app app && \
    mkdir -p /app/data /app/models && \
    chown -R app:app /app

COPY --chown=app:app app ./app
COPY --chown=app:app scripts ./scripts

USER app
EXPOSE 8000

CMD ["uvicorn", "app.main:app", "--host", "0.0.0.0", "--port", "8000"]

FROM runtime AS test

USER root
COPY requirements-dev.txt .
RUN pip install --no-cache-dir -r requirements-dev.txt
COPY --chown=app:app tests ./tests
USER app

CMD ["python", "-m", "pytest", "-q"]
