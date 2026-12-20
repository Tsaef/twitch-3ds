FROM python:3.12-slim
WORKDIR /app
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt
COPY app.py admin.html ./
COPY public/ ./public-default/
# public/ et data/ sont montés depuis l'hôte (docker-compose.yml) ; si public/
# est vide au premier lancement, on y copie les overlays fournis.
ENV LISTEN_HOST=0.0.0.0 LISTEN_PORT=8787 DATA_DIR=/data PUBLIC_DIR=/app/public PYTHONUNBUFFERED=1
CMD ["sh", "-c", "[ -n \"$(ls -A /app/public 2>/dev/null)\" ] || cp -r /app/public-default/. /app/public/; exec python app.py"]
