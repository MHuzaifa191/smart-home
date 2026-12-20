from flask import Flask

from routes.status import status_bp
from routes.water import water_bp

app = Flask(__name__)

app.register_blueprint(water_bp, url_prefix="/api")
app.register_blueprint(status_bp)


if __name__ == "__main__":
    app.run(
        host="0.0.0.0",
        port=5000,
        debug=True,
    )