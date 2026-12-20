from flask import Flask

from routes.status import status_bp
from routes.water import water_bp

# public/ holds the icons and service worker. On Vercel its CDN serves them
# at the site root; locally Flask does the same.
app = Flask(__name__, static_folder="public", static_url_path="")

app.register_blueprint(water_bp, url_prefix="/api")
app.register_blueprint(status_bp)


if __name__ == "__main__":
    app.run(
        host="0.0.0.0",
        port=5000,
        debug=True,
    )