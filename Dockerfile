FROM python:3.12-slim

# tzdata: schedules run on local time (set TZ). No BlueZ in the image: the
# bridge talks to the host's Bluetooth service over the system D-Bus socket.
RUN apt-get update \
    && apt-get install -y --no-install-recommends tzdata \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt
COPY s4bridge ./s4bridge

ENV PYTHONUNBUFFERED=1 \
    S4_DATA=/data/data.json
VOLUME /data
EXPOSE 8734

HEALTHCHECK --interval=60s --timeout=5s --start-period=30s \
    CMD python -c "import urllib.request,os; urllib.request.urlopen('http://127.0.0.1:%s/api/state' % os.environ.get('S4_PORT','8734'), timeout=4)"

ENTRYPOINT ["python", "-m", "s4bridge"]
