/* NX300M live view over the backend's multipart JPEG stream.
 *
 * The old client polled /api/v1/liveview/get and converted NV12 in JavaScript.
 * The camera backend now exposes /liveview.mjpg and keeps the OSD on its own
 * transparent canvas, so the viewfinder is an  underneath that canvas.
 */
function LiveView(controller) {
    this.controller = controller;
    this.started = false;
    this.quality = false;
    this.low = false;
    this.timeoutInterval = 100;
    this.retryDelay = 1000;
    this.retry = null;
    this.target = null;
    this.init();
}

LiveView.prototype.init = function () {
    var self = this;
    this.target = $('');
    this.controller.viewFinder.addLiveViewCanvas(this.target);

    this.target.on('load', function () {
        self.retryDelay = 1000;
        if (self.started) {
            self.target.show();
        }
    });
    this.target.on('error', function () {
        if (!self.started) {
            return;
        }
        self.target.hide();
        self.scheduleRestart();
    });
};

LiveView.prototype.streamUrl = function (low) {
    return this.controller.createUrl('/liveview.mjpg') +
        '?downsample=' + (low ? '1' : '0') +
        '&t=' + Date.now();
};

LiveView.prototype.showStream = function () {
    if (this.retry != null) {
        clearTimeout(this.retry);
        this.retry = null;
    }
    this.target.attr('src', this.streamUrl(this.low));
};

LiveView.prototype.scheduleRestart = function () {
    var self = this;
    if (!this.started) {
        return;
    }
    if (this.retry != null) {
        clearTimeout(this.retry);
    }
    this.retry = setTimeout(function () {
        self.retry = null;
        if (!self.started) {
            return;
        }
        self.showStream();
        self.retryDelay = Math.min(self.retryDelay * 2, 5000);
    }, this.retryDelay);
};

LiveView.prototype.start = function (low) {
    if (this.controller.capabilities &&
        this.controller.capabilities.liveview_mjpg !== true &&
        this.controller.capabilities.sensor_liveview === false) {
        this.target.hide();
        return;
    }
    if (this.controller.viewFinder.panel.isCollapsed()) {
        this.started = false;
        this.target.hide();
        this.controller.settings.setLiveView(low ? 'lq' : 'hq');
        return;
    }

    var changed = (this.started && this.low !== low);
    this.low = low;
    this.quality = low;
    this.started = true;
    this.target.show();
    if (!this.target.attr('src') || changed) {
        this.showStream();
    }
    this.controller.settings.setLiveView(low ? 'lq' : 'hq');
};

LiveView.prototype.stop = function () {
    this.started = false;
    this.quality = false;
    this.low = false;
    if (this.retry != null) {
        clearTimeout(this.retry);
        this.retry = null;
    }
    this.target.removeAttr('src');
    this.target.hide();
};

LiveView.prototype.setHide = function () {
    this.stop();
    this.controller.settings.setLiveView('hide');
};

LiveView.prototype.setTimeoutInterval = function (interval) {
    /* The MJPEG connection is server-paced; kept for controller compatibility. */
    this.timeoutInterval = interval;
};

LiveView.prototype.destroy = function () {
    this.stop();
    this.target.remove();
};
