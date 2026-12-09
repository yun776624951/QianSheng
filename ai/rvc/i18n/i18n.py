# QianSheng: identity i18n. The WebUI locale files are not vendored, so every
# message keeps its original source text (see QIANSHENG_CHANGES.txt).


class I18nAuto:
    def __init__(self, language=None):
        self.language = "identity"

    def __call__(self, key):
        return key

    def __repr__(self):
        return "Use Language: " + self.language
