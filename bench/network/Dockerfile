FROM python:3.12-slim
WORKDIR /opt/bench
RUN pip install --no-cache-dir 'psycopg[binary]>=3.2,<4' 'PyMySQL>=1.1,<2'
COPY compare.py parallel.py parallel_report.py ./
COPY network/client.cnf ./
