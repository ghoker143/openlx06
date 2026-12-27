class ValidationError(Exception):
    pass


class SchemaError(Exception):
    pass


def best_match(errors, *_):
    return next(iter(errors), None)
