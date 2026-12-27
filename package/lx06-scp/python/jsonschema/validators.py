class Validator:
    def __init__(self, schema, *_, **__):
        self.schema = schema

    @classmethod
    def check_schema(cls, schema):
        pass

    def iter_errors(self, _instance):
        return iter(())

    def validate(self, _instance):
        pass


def validator_for(_schema, *_, **__):
    return Validator
