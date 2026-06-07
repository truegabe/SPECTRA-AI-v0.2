import spectra.tensor as T

func activate(signal: spect) -> spect:
    return signal.normalize().amplify(0.9)

func dot_layer(weights: SpectMatrix[4, 4], input: SpectArray[4]) -> SpectArray[4]:
    output: SpectArray[4] = zeros([4])
    for i in range(4):
        acc: spect = ~{0:0.1}~
        for j in range(4):
            w = weights[i][j]
            x = input[j]
            acc = acc.spread(w.resonate(x))
        output[i] = activate(acc)
    return output

func main() -> void:
    print("=== Spectral Neural Layer ===")

    input: SpectArray[4] = random_wave([4])
    print("Input layer (wave Spectons):")

    weights: SpectMatrix[4, 4] = random_wave([4, 4])

    output = dot_layer(weights, input)
    print("Output layer after activation:")

    for i in range(4):
        print(output[i].peak())

    print("Mean entropy of output:")
    total_e: float = 0.0
    for i in range(4):
        total_e = total_e + output[i].entropy()
    print(total_e)
